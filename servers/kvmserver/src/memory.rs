use std::collections::BTreeMap;

use anyhow::{Context, Result};
use managarm::fs::bindings as fs;

pub const MAX_SLOTS: u64 = i16::MAX as u64;

const PAGE_SIZE: u64 = 4096;

/// Mirrors the fields of `struct kvm_userspace_memory_region`.
#[derive(Clone, Copy, PartialEq, Eq)]
pub struct Region {
    pub flags: u32,
    pub guest_phys_addr: u64,
    pub memory_size: u64,
    pub userspace_addr: u64,
}

struct Slot {
    region: Region,
    _mappings: Vec<hel::Mapping<u8>>,
}

pub struct Memslots {
    slots: BTreeMap<u32, Slot>,
    // The guest mappings refer to this handle so it needs to be dropped last.
    space: hel::Handle,
}

/// Maps `region` into `space`, looking up the VMM's memory through POSIX.
async fn map_region(
    space: &hel::Handle,
    posix_lane: &hel::Handle,
    credentials: [u8; 16],
    region: &Region,
) -> Result<Vec<hel::Mapping<u8>>> {
    let mut mappings = Vec::new();
    let mut progress = 0;

    while progress < region.memory_size {
        let address = region.userspace_addr + progress;
        let process_memory =
            managarm::posix::access_process_memory(posix_lane, credentials, address as usize)
                .await
                .with_context(|| format!("no memory at {address:#x} in the VMM"))?;

        let base = process_memory.base as u64;
        let end = base + process_memory.size as u64;
        let length = (end - address).min(region.memory_size - progress);
        let offset = process_memory.offset as u64 + (address - base);

        let mut mapping_flags =
            hel::MappingFlags::READ | hel::MappingFlags::EXECUTE | hel::MappingFlags::FIXED;

        mapping_flags.set(
            hel::MappingFlags::WRITE,
            process_memory.flags.contains(hel::MappingFlags::WRITE),
        );

        // SAFETY: Mappings in the virtualized space are never accessed through Rust references.
        let mapping = unsafe {
            hel::Mapping::new_with_space(
                &process_memory.memory,
                space,
                std::num::NonZeroUsize::new((region.guest_phys_addr + progress) as usize),
                offset as usize,
                length as usize,
                mapping_flags,
            )?
        };

        mappings.push(mapping);
        progress += length;
    }

    Ok(mappings)
}

impl Memslots {
    pub fn new(space: &hel::Handle) -> hel::Result<Self> {
        Ok(Self {
            slots: BTreeMap::new(),
            space: space.clone_handle()?,
        })
    }

    pub async fn set(
        &mut self,
        posix_lane: &hel::Handle,
        credentials: [u8; 16],
        slot: u32,
        region: Region,
    ) -> Result<(), fs::Errors> {
        // No flags are supported (e.g., no dirty logging or read-only slots).
        if slot as u64 >= MAX_SLOTS || region.flags != 0 {
            return Err(fs::Errors::IllegalArgument);
        }
        if region.guest_phys_addr % PAGE_SIZE != 0
            || region.memory_size % PAGE_SIZE != 0
            || region.userspace_addr % PAGE_SIZE != 0
        {
            return Err(fs::Errors::IllegalArgument);
        }

        // Reject regions that wrap around.
        let (Some(end), Some(_)) = (
            region.guest_phys_addr.checked_add(region.memory_size),
            region.userspace_addr.checked_add(region.memory_size),
        ) else {
            return Err(fs::Errors::IllegalArgument);
        };

        if region.memory_size == 0 {
            self.slots.remove(&slot);
            return Ok(());
        }

        if let Some(existing) = self.slots.get(&slot) {
            // Like KVM, existing slots cannot be moved or resized.
            if existing.region == region {
                return Ok(());
            } else {
                return Err(fs::Errors::IllegalArgument);
            };
        }

        let overlaps = self.slots.values().any(|other| {
            let other_end = other.region.guest_phys_addr + other.region.memory_size;
            region.guest_phys_addr < other_end && other.region.guest_phys_addr < end
        });
        if overlaps {
            return Err(fs::Errors::AlreadyExists);
        }

        let mappings = map_region(&self.space, posix_lane, credentials, &region)
            .await
            .map_err(|e| {
                eprintln!("kvmserver: failed to map memory slot {slot}: {e:#}");
                fs::Errors::IllegalArgument
            })?;

        self.slots.insert(
            slot,
            Slot {
                region,
                _mappings: mappings,
            },
        );

        Ok(())
    }
}
