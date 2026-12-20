use crate::freya_main;

#[unsafe(naked)]
#[unsafe(no_mangle)]
extern "C" fn _start() -> ! {
    #[cfg(target_arch = "x86_64")]
    core::arch::naked_asm!(
        // Thor jumps to _start with a 16 byte aligned stack pointer.
        "call {freya_main}",
        "ud2",
        freya_main = sym freya_main
    );
    #[cfg(target_arch = "aarch64")]
    core::arch::naked_asm!(
        "bl {freya_main}",
        "brk #0",
        freya_main = sym freya_main
    );
    #[cfg(target_arch = "riscv64")]
    core::arch::naked_asm!(
        "call {freya_main}",
        "unimp",
        freya_main = sym freya_main
    );
}
