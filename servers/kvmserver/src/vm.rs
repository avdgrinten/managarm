use std::sync::{
    Arc,
    atomic::{AtomicBool, AtomicU64, Ordering},
};

use async_lock::Mutex;
use async_trait::async_trait;
use bragi::Message;
use kvm_bindings::{
    KVM_CAP_DESTROY_MEMORY_REGION_WORKS, KVM_CAP_IMMEDIATE_EXIT, KVM_CAP_JOIN_MEMORY_REGIONS_WORKS,
    KVM_CAP_NR_MEMSLOTS, KVM_CAP_SPLIT_IRQCHIP, KVM_CAP_USER_MEMORY,
};
#[cfg(target_arch = "x86_64")]
use kvm_bindings::{
    KVM_CAP_INTERNAL_ERROR_DATA, KVM_CAP_MAX_VCPUS, KVM_CAP_NR_VCPUS, KVM_CAP_TSC_DEADLINE_TIMER,
};
use managarm::fs::{
    bindings as fs,
    server::{File, ServeError},
};

use crate::memory::{MAX_SLOTS, Memslots, Region};
#[cfg(target_arch = "x86_64")]
use crate::vcpu::VcpuFile;
use crate::{install_file, send_response, unsupported_ioctl};

#[cfg(target_arch = "x86_64")]
pub const MAX_VCPUS: u64 = 1;

/// The x2APIC ID of the only vCPU (the kernel's local APIC has a fixed ID).
#[cfg(target_arch = "x86_64")]
const VCPU_APIC_ID: u32 = 0;

#[cfg(target_arch = "x86_64")]
fn check_extension_arch(cap: u64) -> u64 {
    match cap as u32 {
        KVM_CAP_INTERNAL_ERROR_DATA => 1,
        KVM_CAP_MAX_VCPUS | KVM_CAP_NR_VCPUS => MAX_VCPUS,
        // The kernel provides the local APIC with the TSC-deadline timer.
        // VMMs that emulate the local APIC themselves are not supported.
        KVM_CAP_TSC_DEADLINE_TIMER | KVM_CAP_SPLIT_IRQCHIP => 1,
        _ => 0,
    }
}

#[cfg(not(target_arch = "x86_64"))]
fn check_extension_arch(_cap: u64) -> u64 {
    0
}

pub fn check_extension(cap: u64) -> u64 {
    match cap as u32 {
        KVM_CAP_USER_MEMORY
        | KVM_CAP_DESTROY_MEMORY_REGION_WORKS
        | KVM_CAP_JOIN_MEMORY_REGIONS_WORKS => 1,
        KVM_CAP_NR_MEMSLOTS => MAX_SLOTS,
        // VMMs kick vCPUs by setting kvm_run.immediate_exit from a signal handler.
        KVM_CAP_IMMEDIATE_EXIT => 1,
        _ => check_extension_arch(cap),
    }
}

/// A VM created by KVM_CREATE_VM.
pub struct VmFile {
    posix_lane: hel::Handle,
    /// Shared with the vCPUs, which access guest memory to emulate instructions.
    memslots: Arc<Mutex<Memslots>>,
    /// The guest physical address space.
    space: hel::Handle,
    num_vcpus: AtomicU64,
    /// Whether KVM_CAP_SPLIT_IRQCHIP was enabled: this is required since
    /// the local APIC is always in the kernel.
    split_irqchip: AtomicBool,
}

impl VmFile {
    pub fn create(posix_lane: &hel::Handle) -> Result<Self, fs::Errors> {
        let posix_lane = posix_lane.clone_handle().map_err(|e| {
            eprintln!("kvmserver: failed to duplicate POSIX lane: {e}");
            fs::Errors::InternalError
        })?;
        let space = hel::create_virtualized_space().map_err(|e| {
            eprintln!("kvmserver: failed to create virtualized space: {e}");
            fs::Errors::InternalError
        })?;
        let memslots = Memslots::new(&space).map_err(|e| {
            eprintln!("kvmserver: failed to set up memory slots: {e}");
            fs::Errors::InternalError
        })?;
        Ok(Self {
            posix_lane,
            memslots: Arc::new(Mutex::new(memslots)),
            space,
            num_vcpus: AtomicU64::new(0),
            split_irqchip: AtomicBool::new(false),
        })
    }

    #[cfg(target_arch = "x86_64")]
    fn create_vcpu(&self, vcpu_id: u64) -> Result<Arc<dyn File>, fs::Errors> {
        if self.num_vcpus.load(Ordering::Relaxed) >= MAX_VCPUS || vcpu_id != VCPU_APIC_ID as u64 {
            eprintln!("kvmserver: cannot create vCPU {vcpu_id}");
            return Err(fs::Errors::IllegalArgument);
        }
        if !self.split_irqchip.load(Ordering::Relaxed) {
            eprintln!("kvmserver: VMMs need to enable KVM_CAP_SPLIT_IRQCHIP");
            return Err(fs::Errors::NotSupported);
        }
        let vcpu = VcpuFile::create(&self.space)?;
        self.num_vcpus.fetch_add(1, Ordering::Relaxed);
        Ok(Arc::new(vcpu))
    }

    #[cfg(not(target_arch = "x86_64"))]
    fn create_vcpu(&self, _vcpu_id: u64) -> Result<Arc<dyn File>, fs::Errors> {
        eprintln!("kvmserver: creating vCPUs on this architecture is not supported");
        Err(fs::Errors::NotSupported)
    }

    #[cfg(target_arch = "x86_64")]
    fn enable_cap(&self, cap: u32, _flags: u32) -> Result<(), fs::Errors> {
        if cap == KVM_CAP_SPLIT_IRQCHIP && !self.split_irqchip.load(Ordering::Relaxed) {
            self.split_irqchip.store(true, Ordering::Relaxed);
            Ok(())
        } else {
            Err(fs::Errors::IllegalArgument)
        }
    }

    #[cfg(not(target_arch = "x86_64"))]
    fn enable_cap(&self, _cap: u32, _flags: u32) -> Result<(), fs::Errors> {
        Err(fs::Errors::IllegalArgument)
    }
}

#[async_trait(?Send)]
impl File for VmFile {
    async fn ioctl(
        &self,
        id: u32,
        msg: Vec<u8>,
        conversation: hel::Handle,
    ) -> Result<(), ServeError> {
        match id {
            fs::KvmCheckExtensionRequest::MESSAGE_ID => {
                let req: fs::KvmCheckExtensionRequest =
                    bragi::head_from_bytes(&msg).map_err(ServeError::Malformed)?;
                let value = check_extension(req.extension());
                send_response(&conversation, fs::Errors::Success, value).await
            }
            fs::KvmEnableCapRequest::MESSAGE_ID => {
                let req: fs::KvmEnableCapRequest =
                    bragi::head_from_bytes(&msg).map_err(ServeError::Malformed)?;
                let result = match self.enable_cap(req.cap(), req.flags()) {
                    Ok(()) => fs::Errors::Success,
                    Err(err) => err,
                };
                send_response(&conversation, result, 0).await
            }
            #[cfg(not(target_arch = "x86_64"))]
            fs::KvmEnableCapRequest::MESSAGE_ID => {
                send_response(&conversation, fs::Errors::IllegalArgument, 0).await
            }
            fs::KvmSetUserMemoryRegionRequest::MESSAGE_ID => {
                let req: fs::KvmSetUserMemoryRegionRequest =
                    bragi::head_from_bytes(&msg).map_err(ServeError::Malformed)?;
                let credentials =
                    hel::submit_async(&conversation, hel::ExtractCredentials).await??;
                let region = Region {
                    flags: req.flags(),
                    guest_phys_addr: req.guest_phys_addr(),
                    memory_size: req.memory_size(),
                    userspace_addr: req.userspace_addr(),
                };
                let result = self
                    .memslots
                    .lock()
                    .await
                    .set(&self.posix_lane, credentials, req.slot(), region)
                    .await;
                match result {
                    Ok(()) => send_response(&conversation, fs::Errors::Success, 0).await,
                    Err(err) => send_response(&conversation, err, 0).await,
                }
            }
            fs::KvmCreateVcpuRequest::MESSAGE_ID => {
                let req: fs::KvmCreateVcpuRequest =
                    bragi::head_from_bytes(&msg).map_err(ServeError::Malformed)?;
                let credentials =
                    hel::submit_async(&conversation, hel::ExtractCredentials).await??;
                let vcpu = match self.create_vcpu(req.vcpu_id()) {
                    Ok(vcpu) => vcpu,
                    Err(err) => return send_response(&conversation, err, 0).await,
                };
                match install_file(&self.posix_lane, credentials, vcpu).await {
                    Ok(fd) => send_response(&conversation, fs::Errors::Success, fd as u64).await,
                    Err(err) => {
                        eprintln!("kvmserver: failed to install vCPU fd: {err:#}");
                        send_response(&conversation, fs::Errors::InternalError, 0).await
                    }
                }
            }
            _ => unsupported_ioctl(&conversation, "VM", id).await,
        }
    }
}
