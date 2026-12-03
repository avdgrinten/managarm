use std::{
    marker::PhantomData,
    ptr::NonNull,
    sync::atomic::{AtomicI8, AtomicU8, AtomicU16, AtomicU32, AtomicU64, Ordering::Relaxed},
};

use anyhow::Result;
use kvm_bindings::{
    KVM_EXIT_FAIL_ENTRY, KVM_EXIT_HLT, KVM_EXIT_INTERNAL_ERROR, KVM_EXIT_INTR, KVM_EXIT_IO,
    KVM_EXIT_IO_IN, KVM_EXIT_IO_OUT, KVM_EXIT_SHUTDOWN, KVM_EXIT_UNKNOWN,
    KVM_INTERNAL_ERROR_EMULATION, kvm_run,
};

/// Size of the vCPU mapping (struct kvm_run and the data of KVM_EXIT_IO).
pub const VCPU_MAPPING_SIZE: usize = 4096;

const IO_DATA_SIZE: usize = 1024;
const IO_DATA_OFFSET: usize = VCPU_MAPPING_SIZE - IO_DATA_SIZE;
const _: () = assert!(size_of::<kvm_run>() <= IO_DATA_OFFSET);

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum IoDirection {
    In,
    Out,
}

pub enum Exit {
    Hlt,
    /// The guest caused a triple fault.
    Shutdown,
    /// Port I/O of `count` elements of `size` bytes.
    /// For OUT, `data` holds the elements.
    /// IN is completed by the next KVM_RUN.
    Io {
        direction: IoDirection,
        port: u16,
        size: u8,
        count: u32,
        data: Vec<u8>,
    },
    /// KVM_RUN was interrupted (e.g., by kvm_run.immediate_exit).
    Intr,
    EntryFailure {
        reason: u64,
    },
    Unknown {
        hardware_exit_reason: u64,
    },
    /// An instruction that we would have to emulate.
    /// TODO: Decode MMIO accesses and report KVM_EXIT_MMIO instead.
    EmulationFailure {
        data: Vec<u64>,
    },
}

/// Pointers to the elements of an array.
fn array_elements<T, const N: usize>(array: *mut [T; N]) -> impl ExactSizeIterator<Item = *mut T> {
    (0..N).map(move |i| array.cast::<T>().wrapping_add(i))
}

/// Atomic access to a struct kvm_run in shared memory.
#[derive(Clone, Copy)]
struct KvmRun<'a> {
    ptr: NonNull<kvm_run>,
    /// The memory that `ptr` points to lives for `'a`.
    _marker: PhantomData<&'a ()>,
}

macro_rules! kvm_run_fields {
    ($($name:ident: $atomic:ident = $($path:ident).+;)*) => {
        $(
            fn $name(self) -> &'a $atomic {
                // SAFETY: self.ptr points to a kvm_run (see new()).
                let field = unsafe { &raw mut (*self.ptr.as_ptr()).$($path).+ };
                // SAFETY: The field is aligned, valid for `'a` and only
                // accessed atomically (see new()).
                unsafe { $atomic::from_ptr(field) }
            }
        )*
    };
}

macro_rules! kvm_run_array_fields {
    ($($name:ident: [$atomic:ident] = $($path:ident).+;)*) => {
        $(
            fn $name(self) -> impl ExactSizeIterator<Item = &'a $atomic> {
                // SAFETY: self.ptr points to a kvm_run (see new()).
                let field = unsafe { &raw mut (*self.ptr.as_ptr()).$($path).+ };
                array_elements(field).map(|element| {
                    // SAFETY: The elements are aligned, valid for `'a` and
                    // only accessed atomically (see new()).
                    unsafe { $atomic::from_ptr(element) }
                })
            }
        )*
    };
}

impl<'a> KvmRun<'a> {
    /// # Safety
    ///
    /// `ptr` must be aligned and valid for reads and writes of struct kvm_run for `'a`, and
    /// in our address space, the memory must only be accessed atomically for `'a`.
    unsafe fn new(ptr: *mut kvm_run) -> Self {
        Self {
            ptr: NonNull::new(ptr).expect("kvm_run must not be null"),
            _marker: PhantomData,
        }
    }

    kvm_run_fields! {
        immediate_exit: AtomicU8 = immediate_exit;
        exit_reason: AtomicU32 = exit_reason;
        ready_for_interrupt_injection: AtomicU8 = ready_for_interrupt_injection;
        if_flag: AtomicU8 = if_flag;
        cr8: AtomicU64 = cr8;
        apic_base: AtomicU64 = apic_base;
        hw_exit_reason: AtomicU64 = __bindgen_anon_1.hw.hardware_exit_reason;
        fail_entry_reason: AtomicU64 = __bindgen_anon_1.fail_entry.hardware_entry_failure_reason;
        io_direction: AtomicU8 = __bindgen_anon_1.io.direction;
        io_size: AtomicU8 = __bindgen_anon_1.io.size;
        io_port: AtomicU16 = __bindgen_anon_1.io.port;
        io_count: AtomicU32 = __bindgen_anon_1.io.count;
        io_data_offset: AtomicU64 = __bindgen_anon_1.io.data_offset;
        internal_suberror: AtomicU32 = __bindgen_anon_1.internal.suberror;
        internal_ndata: AtomicU32 = __bindgen_anon_1.internal.ndata;
    }

    kvm_run_array_fields! {
        exit_padding: [AtomicI8] = __bindgen_anon_1.padding;
        internal_data: [AtomicU64] = __bindgen_anon_1.internal.data;
    }
}

/// The page that holds struct kvm_run, the VMM maps it too.
pub struct RunPage {
    mapping: hel::Mapping<u8>,
}

impl RunPage {
    pub fn new(memory: &hel::Handle) -> Result<Self> {
        // SAFETY: The pages are shared with the VMM, we only access them through atomics.
        let mapping = unsafe {
            hel::Mapping::new(
                memory,
                None,
                0,
                VCPU_MAPPING_SIZE,
                hel::MappingFlags::READ | hel::MappingFlags::WRITE,
            )
        }?;
        Ok(Self { mapping })
    }

    fn base(&self) -> *mut u8 {
        // SAFETY: Mappings in our own address space are never at address zero.
        unsafe { self.mapping.as_ptr() }.unwrap().as_ptr()
    }

    fn kvm_run(&self) -> KvmRun<'_> {
        // SAFETY: The mapping is page-aligned, lives as long as self, and is large enough
        // for kvm_run (see the assertion on IO_DATA_OFFSET). We only access it atomically.
        unsafe { KvmRun::new(self.base().cast()) }
    }

    /// The data of KVM_EXIT_IO, which follows struct kvm_run in the mapping.
    fn io_data_area(&self) -> impl ExactSizeIterator<Item = &AtomicU8> {
        // SAFETY: IO_DATA_OFFSET + IO_DATA_SIZE == VCPU_MAPPING_SIZE, so the area is inside
        // the mapping.
        let area = unsafe { self.base().add(IO_DATA_OFFSET) }.cast::<[u8; IO_DATA_SIZE]>();
        array_elements(area).map(|byte| {
            // SAFETY: See above.
            unsafe { AtomicU8::from_ptr(byte) }
        })
    }

    pub fn io_data(&self, length: usize) -> Vec<u8> {
        assert!(length <= IO_DATA_SIZE);
        self.io_data_area()
            .take(length)
            .map(|byte| byte.load(Relaxed))
            .collect()
    }

    pub fn set_interrupt_state(&self, if_flag: bool, cr8: u64, apic_base: u64) {
        let run = self.kvm_run();
        run.ready_for_interrupt_injection().store(0, Relaxed);
        run.if_flag().store(if_flag as u8, Relaxed);
        run.cr8().store(cr8, Relaxed);
        run.apic_base().store(apic_base, Relaxed);
    }

    pub fn immediate_exit(&self) -> bool {
        self.kvm_run().immediate_exit().load(Relaxed) != 0
    }

    pub fn set_exit(&self, exit: &Exit) {
        let run = self.kvm_run();
        for byte in run.exit_padding() {
            byte.store(0, Relaxed);
        }
        let reason = match exit {
            Exit::Hlt => KVM_EXIT_HLT,
            Exit::Shutdown => KVM_EXIT_SHUTDOWN,
            Exit::Io {
                direction,
                port,
                size,
                count,
                data,
            } => {
                run.io_direction().store(
                    match direction {
                        IoDirection::In => KVM_EXIT_IO_IN as u8,
                        IoDirection::Out => KVM_EXIT_IO_OUT as u8,
                    },
                    Relaxed,
                );
                run.io_size().store(*size, Relaxed);
                run.io_port().store(*port, Relaxed);
                run.io_count().store(*count, Relaxed);
                run.io_data_offset().store(IO_DATA_OFFSET as u64, Relaxed);
                assert!(data.len() <= IO_DATA_SIZE);
                if matches!(direction, IoDirection::Out) {
                    for (dst, &src) in self.io_data_area().zip(data) {
                        dst.store(src, Relaxed);
                    }
                }
                KVM_EXIT_IO
            }
            Exit::Intr => KVM_EXIT_INTR,
            Exit::EntryFailure { reason } => {
                run.fail_entry_reason().store(*reason, Relaxed);
                KVM_EXIT_FAIL_ENTRY
            }
            Exit::Unknown {
                hardware_exit_reason,
            } => {
                run.hw_exit_reason().store(*hardware_exit_reason, Relaxed);
                KVM_EXIT_UNKNOWN
            }
            Exit::EmulationFailure { data } => {
                let slots = run.internal_data();
                assert!(data.len() <= slots.len());
                // The remaining slots were zeroed with the padding above.
                for (dst, &src) in slots.zip(data) {
                    dst.store(src, Relaxed);
                }
                run.internal_suberror()
                    .store(KVM_INTERNAL_ERROR_EMULATION, Relaxed);
                run.internal_ndata().store(data.len() as u32, Relaxed);
                KVM_EXIT_INTERNAL_ERROR
            }
        };
        run.exit_reason().store(reason, Relaxed);
    }
}
