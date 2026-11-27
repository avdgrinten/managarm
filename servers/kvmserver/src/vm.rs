use async_lock::Mutex;
use async_trait::async_trait;
use bragi::Message;
use kvm_bindings::{
    KVM_CAP_DESTROY_MEMORY_REGION_WORKS, KVM_CAP_JOIN_MEMORY_REGIONS_WORKS, KVM_CAP_NR_MEMSLOTS,
    KVM_CAP_USER_MEMORY,
};
use managarm::fs::{
    bindings as fs,
    server::{File, ServeError},
};

use crate::memory::{MAX_SLOTS, Memslots, Region};
use crate::{send_response, unsupported_ioctl};

pub fn check_extension(cap: u64) -> u64 {
    match cap as u32 {
        KVM_CAP_USER_MEMORY
        | KVM_CAP_DESTROY_MEMORY_REGION_WORKS
        | KVM_CAP_JOIN_MEMORY_REGIONS_WORKS => 1,
        KVM_CAP_NR_MEMSLOTS => MAX_SLOTS,
        _ => 0,
    }
}

/// A VM created by KVM_CREATE_VM.
pub struct VmFile {
    posix_lane: hel::Handle,
    memslots: Mutex<Memslots>,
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
            memslots: Mutex::new(memslots),
        })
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
            _ => unsupported_ioctl(&conversation, "VM", id).await,
        }
    }
}
