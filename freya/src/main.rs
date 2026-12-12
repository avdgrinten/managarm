#![no_main]
#![no_std]

mod entry;
mod log;

use core::{mem::MaybeUninit, panic::PanicInfo};

const SUPER_GET_INITRD_DATA: i32 = 65;

#[repr(C)]
struct InitrdData {
    memory: hel_sys::HelHandle,
    /// Offset of the initrd data inside the memory object.
    offset: usize,
    size: usize,
}

impl InitrdData {
    fn mapping_size(&self) -> usize {
        (self.offset + self.size).next_multiple_of(4096)
    }
}

/// The Freya entry point, called by the naked assembly stub in `entry.rs`.
pub fn freya_main() -> ! {
    info!("freya: Hello world!");

    // SAFETY: This supercall is handled by Thor and returns the struct
    // defined above. The memory handle will be valid for reading
    let initrd_data = unsafe {
        let mut initrd_data: MaybeUninit<InitrdData> = MaybeUninit::uninit();
        let result = hel_sys::helSyscall2(
            hel_sys::kHelCallSuper as i32 + SUPER_GET_INITRD_DATA,
            initrd_data.as_mut_ptr().addr() as u64,
            size_of::<InitrdData>() as u64,
        );
        assert_eq!(result, hel_sys::kHelErrNone as i32);
        initrd_data.assume_init()
    };

    // SAFETY: See above, we map the initrd read-only and it is not modified by Thor
    // or anyone else, so accessing the data through this mapping does not violate
    // Rust's memory model.
    let initrd_bytes = unsafe {
        let mut mapping = core::ptr::null_mut();
        let result = hel_sys::helMapMemory(
            initrd_data.memory,
            hel_sys::kHelNullHandle as hel_sys::HelHandle,
            core::ptr::null_mut(),
            0,
            initrd_data.mapping_size(),
            hel_sys::kHelMapProtRead,
            &mut mapping,
        );
        assert_eq!(result, hel_sys::kHelErrNone as i32);
        core::slice::from_raw_parts(
            mapping.add(initrd_data.offset).cast::<u8>(),
            initrd_data.size,
        )
    };

    for entry in cpio_reader::iter_files(initrd_bytes) {
        info!("freya: initrd entry {:?}", entry.name());
    }

    halt_forever()
}

#[panic_handler]
fn panic_handler(info: &PanicInfo) -> ! {
    let message = info.message();
    match info.location() {
        Some(location) => error!(
            "freya: panicked at {}:{}: {}",
            location.file(),
            location.line(),
            message
        ),
        None => error!("freya: panicked: {}", message),
    }

    halt_forever()
}

fn halt_forever() -> ! {
    loop {
        let mut value = 0;
        // SAFETY: This is safe to call with the following arguments. Thor
        // never writes to the passed pointer. It will simply wait forever
        // since `value` is never going to change from `0`. In case of
        // spurious wake-ups this is wrapped in a loop without a condition.
        unsafe { hel_sys::helFutexWait(&raw mut value, 0, -1) };
    }
}
