use managarm::fs::bindings as fs;

use crate::{
    kvm_run::{Exit, IoDirection},
    vcpu::{APIC_BASE, VcpuFile},
};

/// -KVM_ENOSYS: the result of unknown hypercalls.
const KVM_ENOSYS_RESULT: u64 = (-1000i64) as u64;

/// An instruction that the next KVM_RUN continues (e.g., an IN that waits for the data
/// from the VMM).
pub(super) enum Pending {
    In { size: u8 },
}

/// The vCPU's state after an exit.
struct VcpuExit {
    reason: hel_sys::HelVmexitReason,
    regs: hel_sys::HelX86VirtualizationRegs,
}

fn completion(status: u32, data: [u64; 4]) -> hel_sys::HelVmexitCompletion {
    hel_sys::HelVmexitCompletion {
        status,
        reserved: 0,
        data,
    }
}

fn load_basic_regs(vcpu: &hel::Handle) -> hel::Result<hel_sys::HelX86VirtualizationRegs> {
    // SAFETY: HelX86VirtualizationBasicRegs is the image of kHelRegsVirtualizationBasic.
    let basic: hel_sys::HelX86VirtualizationBasicRegs =
        unsafe { hel::load_registers(vcpu, hel_sys::kHelRegsVirtualizationBasic) }?;
    Ok(hel_sys::HelX86VirtualizationRegs {
        rax: basic.rax,
        rbx: basic.rbx,
        rcx: basic.rcx,
        rdx: basic.rdx,
        rsi: basic.rsi,
        rdi: basic.rdi,
        rbp: basic.rbp,
        r8: basic.r8,
        r9: basic.r9,
        r10: basic.r10,
        r11: basic.r11,
        r12: basic.r12,
        r13: basic.r13,
        r14: basic.r14,
        r15: basic.r15,
        rsp: basic.rsp,
        rip: basic.rip,
        rflags: basic.rflags,
        // SAFETY: The registers are plain old data.
        ..unsafe { std::mem::zeroed() }
    })
}

/// The guest's RIP as a linear address.
pub(super) fn linear_rip(regs: &hel_sys::HelX86VirtualizationRegs) -> u64 {
    const EFER_LMA: u64 = 1 << 10;
    if regs.efer & EFER_LMA != 0 && regs.cs.l != 0 {
        regs.rip
    } else {
        regs.cs.base.wrapping_add(regs.rip) as u32 as u64
    }
}

fn translate(reason: &hel_sys::HelVmexitReason) -> Exit {
    match reason.exitReason as i32 {
        hel_sys::kHelVmexitHlt => Exit::Hlt,
        hel_sys::kHelVmexitShutdown => Exit::Shutdown,
        hel_sys::kHelVmexitIo if reason.flags & hel_sys::kHelVmexitIoString as usize == 0 => {
            let size = reason.code as u8;
            Exit::Io {
                direction: if reason.flags & hel_sys::kHelVmexitIoIn as usize != 0 {
                    IoDirection::In
                } else {
                    IoDirection::Out
                },
                port: reason.address as u16,
                size,
                count: 1,
                // For OUT, the exit holds the value.
                data: reason.data.to_le_bytes()[..size as usize].to_vec(),
            }
        }
        // We do not emulate instructions: string I/O and accesses to guest physical memory
        // without memory slots (e.g., MMIO) are emulation failures.
        hel_sys::kHelVmexitIo => Exit::EmulationFailure { data: Vec::new() },
        hel_sys::kHelVmexitTranslationFault => Exit::EmulationFailure {
            data: vec![reason.address as u64, reason.flags as u64],
        },
        hel_sys::kHelVmexitError => Exit::EntryFailure {
            reason: reason.code as u64,
        },
        // For kHelVmexitUnknownPlatformSpecificExitCode, this is the platform's exit reason.
        _ => Exit::Unknown {
            hardware_exit_reason: reason.code as u64,
        },
    }
}

impl VcpuFile {
    /// Runs the vCPU until an exit that the VMM handles.
    /// The pending completion (if any) completes the previous exit.
    /// Returns None if the VMM requested an immediate exit.
    async fn run_until_exit(&self) -> Result<Option<VcpuExit>, fs::Errors> {
        // The VMM sets immediate_exit (from a signal handler) to kick the vCPU.
        // A signal while the guest runs cancels KVM_RUN (see File::cancel()).
        if self.run_page.immediate_exit() {
            self.flush_completion().await?;
            return Ok(None);
        }
        let pending = self.completion.borrow_mut().take();
        self.thread
            .call(move |vcpu| -> hel::Result<Option<VcpuExit>> {
                let reason = hel::run_virtualized_cpu(vcpu, pending.as_ref())?;
                let regs = load_basic_regs(vcpu)?;
                Ok(Some(VcpuExit { reason, regs }))
            })
            .await
            .map_err(|e| {
                eprintln!("kvmserver: failed to run vCPU: {e}");
                fs::Errors::InternalError
            })
    }

    /// Applies the pending completion without entering the guest.
    async fn flush_completion(&self) -> Result<(), fs::Errors> {
        let Some(pending) = self.completion.borrow_mut().take() else {
            return Ok(());
        };
        // The completion is applied before the kick is checked, so this returns
        // kHelVmexitKicked without entering the guest.
        // TODO: Separate applying completions from the run operation at the syscall level.
        let reason = self
            .thread
            .call(move |vcpu| -> hel::Result<hel_sys::HelVmexitReason> {
                hel::kick_virtualized_cpu(vcpu)?;
                hel::run_virtualized_cpu(vcpu, Some(&pending))
            })
            .await
            .map_err(|e| {
                eprintln!("kvmserver: failed to flush vCPU completion: {e}");
                fs::Errors::InternalError
            })?;
        if reason.exitReason as i32 != hel_sys::kHelVmexitKicked {
            eprintln!(
                "kvmserver: unexpected VM exit {} while flushing completion",
                reason.exitReason
            );
            return Err(fs::Errors::InternalError);
        }
        Ok(())
    }

    fn report_interrupt_state(&self, regs: &hel_sys::HelX86VirtualizationRegs) {
        const RFLAGS_IF: u64 = 1 << 9;
        self.run_page
            .set_interrupt_state(regs.rflags & RFLAGS_IF != 0, 0, APIC_BASE);
    }

    /// Implements KVM_RUN.
    pub(super) async fn run(&self) -> Result<(), fs::Errors> {
        // Complete a pending IN with the data that the VMM provided.
        if let Some(Pending::In { size }) = self.pending.take() {
            let mut data = [0u8; 8];
            data[..size as usize].copy_from_slice(&self.run_page.io_data(size as usize));
            self.complete(u64::from_le_bytes(data));
        }

        loop {
            let Some(VcpuExit { reason, regs }) = self.run_until_exit().await? else {
                self.run_page.set_exit(&Exit::Intr);
                return Err(fs::Errors::Interrupted);
            };
            self.report_interrupt_state(&regs);

            match reason.exitReason as i32 {
                hel_sys::kHelVmexitKicked => {
                    self.run_page.set_exit(&Exit::Intr);
                    return Err(fs::Errors::Interrupted);
                }
                hel_sys::kHelVmexitHyperCall => {
                    self.complete(KVM_ENOSYS_RESULT);
                    continue;
                }
                _ => {}
            }

            let exit = translate(&reason);
            match &exit {
                Exit::Io {
                    size,
                    direction: IoDirection::In,
                    ..
                } => {
                    *self.pending.borrow_mut() = Some(Pending::In { size: *size });
                }
                // OUT is complete once the VMM handled the exit.
                Exit::Io {
                    direction: IoDirection::Out,
                    ..
                } => self.complete(0),
                Exit::Unknown {
                    hardware_exit_reason,
                } => {
                    eprintln!("kvmserver: unhandled VM exit {hardware_exit_reason:#x}");
                }
                _ => {}
            }
            self.run_page.set_exit(&exit);
            return Ok(());
        }
    }

    /// Drops the completion of the last exit, so the guest re-executes the instruction.
    /// Like KVM, we do this if the VMM moves RIP while an IN or OUT is pending.
    pub(super) fn discard_completion(&self) {
        let had_pending = self.pending.take().is_some();
        let mut slot = self.completion.borrow_mut();
        if had_pending || slot.is_some() {
            *slot = Some(completion(hel_sys::kHelVmexitCompletionDiscard, [0; 4]));
        }
    }

    /// Completes the last exit with a result (see HelVmexitCompletion).
    fn complete(&self, value: u64) {
        *self.completion.borrow_mut() = Some(completion(
            hel_sys::kHelVmexitCompletionDone,
            [value, 0, 0, 0],
        ));
    }
}
