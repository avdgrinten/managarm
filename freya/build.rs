const KLIBC_SOURCE: &str = "../kernel/common/libc.cpp";

fn main() {
    cc::Build::new()
        .cpp(true)
        // The file is C++ only in syntax and uses nothing out of the standard
        // library, so suppress the -lstdc++ that cc would otherwise add.
        .cpp_link_stdlib(None)
        .file(KLIBC_SOURCE)
        .flag("-ffreestanding")
        .flag("-fno-exceptions")
        .flag("-fno-rtti")
        .flag("-fno-tree-loop-distribute-patterns")
        .compile("freestanding-libc");

    println!("cargo::rustc-link-arg-bins=-nostdlib");
    println!("cargo::rustc-link-arg-bins=-static");

    println!("cargo::rerun-if-changed={KLIBC_SOURCE}");
    println!("cargo::rerun-if-changed=build.rs");
}
