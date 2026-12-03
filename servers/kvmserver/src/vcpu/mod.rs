mod run;
mod thread;

use std::cell::{Cell, RefCell};

use async_lock::Mutex;
use async_trait::async_trait;
use bragi::Message;
use kvm_bindings::{kvm_regs, kvm_sregs};
use managarm::fs::{
    bindings as fs,
    server::{File, ServeError},
};
use zerocopy::{FromBytes, IntoBytes};

use crate::{
    kvm_run::{RunPage, VCPU_MAPPING_SIZE},
    regs,
};
use crate::{send_response, unsupported_ioctl};

use run::Pending;
use thread::VcpuThread;

/// IA32_APIC_BASE of the kernel's local APIC, which is fixed.
const APIC_BASE: u64 = 0xFEE0_0000 | APIC_BASE_EXTD | APIC_BASE_EN | APIC_BASE_BSP;
const APIC_BASE_BSP: u64 = 1 << 8;
const APIC_BASE_EXTD: u64 = 1 << 10;
const APIC_BASE_EN: u64 = 1 << 11;

/// The structs of KVM_{GET,SET}_* for vCPU state are at most a page large.
const MAX_STATE_SIZE: usize = 4096;

/// A vCPU created by KVM_CREATE_VCPU.
pub struct VcpuFile {
    /// Runs the vCPU, all Hel operations on it (except kicks) happen there.
    thread: VcpuThread,
    vcpu: hel::Handle,
    /// The cancellation ID of the running KVM_RUN.
    running: Cell<Option<u64>>,
    /// Serializes KVM_RUN and accesses to the vCPU registers.
    busy: Mutex<()>,
    run_memory: hel::Handle,
    run_page: RunPage,
    /// An IN that the next KVM_RUN completes with the data from kvm_run.
    pending: RefCell<Option<Pending>>,
    /// Completes the last exit on the next entry (see HelVmexitCompletion).
    completion: RefCell<Option<hel_sys::HelVmexitCompletion>>,
}

impl VcpuFile {
    /// Creates a vCPU in `space`.
    pub fn create(space: &hel::Handle) -> Result<Self, fs::Errors> {
        let vcpu = hel::create_virtualized_cpu(space).map_err(|e| {
            eprintln!("kvmserver: failed to create vCPU: {e}");
            fs::Errors::InternalError
        })?;
        let run_memory = hel::allocate_memory(
            managarm::posix::hierarchy_handle(),
            VCPU_MAPPING_SIZE,
            hel::AllocFlags::empty(),
            None,
        )
        .map_err(|e| {
            eprintln!("kvmserver: failed to allocate kvm_run page: {e}");
            fs::Errors::InternalError
        })?;
        let (thread, run_page) = VcpuThread::spawn(&vcpu)
            .and_then(|thread| Ok((thread, RunPage::new(&run_memory)?)))
            .map_err(|e| {
                eprintln!("kvmserver: failed to set up vCPU: {e:#}");
                fs::Errors::InternalError
            })?;
        // The VMM reads these after each KVM_RUN, even if it returns without entering the guest.
        run_page.set_interrupt_state(false, 0, APIC_BASE);
        Ok(Self {
            thread,
            vcpu,
            running: Cell::new(None),
            busy: Mutex::new(()),
            run_memory,
            run_page,
            pending: RefCell::new(None),
            completion: RefCell::new(None),
        })
    }

    async fn load_regs(&self) -> Result<hel_sys::HelX86VirtualizationRegs, fs::Errors> {
        self.thread
            .call(|vcpu| {
                // SAFETY: HelX86VirtualizationRegs is the image of kHelRegsVirtualization.
                unsafe { hel::load_registers(vcpu, hel_sys::kHelRegsVirtualization) }
            })
            .await
            .map_err(|err| {
                eprintln!("kvmserver: failed to load vCPU registers: {err}");
                fs::Errors::InternalError
            })
    }

    async fn store_regs(&self, regs: hel_sys::HelX86VirtualizationRegs) -> Result<(), fs::Errors> {
        self.thread
            .call(move |vcpu| {
                // SAFETY: See load_regs().
                unsafe { hel::store_registers(vcpu, hel_sys::kHelRegsVirtualization, &regs) }
            })
            .await
            .map_err(|err| {
                eprintln!("kvmserver: failed to store vCPU registers: {err}");
                fs::Errors::InternalError
            })
    }

    async fn get_state(&self, state: fs::KvmVcpuState) -> Result<Vec<u8>, fs::Errors> {
        match state {
            fs::KvmVcpuState::Regs => {
                Ok(regs::get_regs(&self.load_regs().await?).as_bytes().to_vec())
            }
            fs::KvmVcpuState::Sregs => {
                let regs = self.load_regs().await?;
                Ok(regs::get_sregs(&regs).as_bytes().to_vec())
            }
        }
    }

    fn state_size(state: fs::KvmVcpuState) -> usize {
        match state {
            fs::KvmVcpuState::Regs => size_of::<kvm_regs>(),
            fs::KvmVcpuState::Sregs => size_of::<kvm_sregs>(),
        }
    }

    async fn set_state(&self, state: fs::KvmVcpuState, data: &[u8]) -> Result<(), fs::Errors> {
        let mut hel_regs = self.load_regs().await?;
        let old_rip = run::linear_rip(&hel_regs);
        match state {
            fs::KvmVcpuState::Regs => {
                let kvm =
                    kvm_regs::read_from_bytes(data).map_err(|_| fs::Errors::IllegalArgument)?;
                regs::set_regs(&mut hel_regs, &kvm);
            }
            fs::KvmVcpuState::Sregs => {
                let kvm =
                    kvm_sregs::read_from_bytes(data).map_err(|_| fs::Errors::IllegalArgument)?;
                if kvm.apic_base & !APIC_BASE_EXTD != APIC_BASE & !APIC_BASE_EXTD {
                    eprintln!("kvmserver: unsupported IA32_APIC_BASE {:#x}", kvm.apic_base);
                    return Err(fs::Errors::IllegalArgument);
                }
                regs::set_sregs(&mut hel_regs, &kvm);
            }
        }
        self.store_regs(hel_regs).await?;
        if run::linear_rip(&hel_regs) != old_rip {
            self.discard_completion();
        }
        Ok(())
    }
}

#[async_trait(?Send)]
impl File for VcpuFile {
    async fn cancel(&self, cancellation_id: u64) {
        if self.running.get() == Some(cancellation_id) {
            if let Err(e) = hel::kick_virtualized_cpu(&self.vcpu) {
                eprintln!("kvmserver: failed to kick vCPU: {e}");
            }
        }
    }

    async fn access_memory(&self) -> Result<hel::Handle, fs::Errors> {
        self.run_memory
            .clone_handle()
            .map_err(|_| fs::Errors::InternalError)
    }

    async fn ioctl(
        &self,
        id: u32,
        msg: Vec<u8>,
        conversation: hel::Handle,
    ) -> Result<(), ServeError> {
        match id {
            fs::KvmRunRequest::MESSAGE_ID => {
                let req: fs::KvmRunRequest =
                    bragi::head_from_bytes(&msg).map_err(ServeError::Malformed)?;
                let _busy = self.busy.lock().await;
                self.running.set(Some(req.cancellation_id()));
                let result = self.run().await;
                self.running.set(None);
                match result {
                    Ok(()) => send_response(&conversation, fs::Errors::Success, 0).await,
                    Err(e) => send_response(&conversation, e, 0).await,
                }
            }
            fs::KvmGetVcpuStateRequest::MESSAGE_ID => {
                let req: fs::KvmGetVcpuStateRequest =
                    bragi::head_from_bytes(&msg).map_err(ServeError::Malformed)?;
                let _busy = self.busy.lock().await;
                let data = match self.get_state(req.state()).await {
                    Ok(data) => data,
                    Err(err) => return send_response(&conversation, err, 0).await,
                };
                let head = bragi::head_to_bytes(&fs::KvmResponse::new(fs::Errors::Success, 0))?;
                let (send_head, send_data) = hel::submit_async(
                    &conversation,
                    (hel::SendBuffer::new(&head), hel::SendBuffer::new(&data)),
                )
                .await?;
                send_head.and(send_data)?;
                Ok(())
            }
            fs::KvmSetVcpuStateRequest::MESSAGE_ID => {
                let req: fs::KvmSetVcpuStateRequest =
                    bragi::head_from_bytes(&msg).map_err(ServeError::Malformed)?;
                let size = Self::state_size(req.state());
                let mut data = vec![0u8; MAX_STATE_SIZE];
                let length =
                    hel::submit_async(&conversation, hel::ReceiveBuffer::new(&mut data)).await??;
                if length != size {
                    return send_response(&conversation, fs::Errors::IllegalArgument, 0).await;
                }
                let _busy = self.busy.lock().await;
                match self.set_state(req.state(), &data[..length]).await {
                    Ok(()) => send_response(&conversation, fs::Errors::Success, 0).await,
                    Err(err) => send_response(&conversation, err, 0).await,
                }
            }
            _ => unsupported_ioctl(&conversation, "vCPU", id).await,
        }
    }
}
