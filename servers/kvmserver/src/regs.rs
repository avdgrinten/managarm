use hel_sys::{HelX86DescriptorTable, HelX86SegmentRegister, HelX86VirtualizationRegs};
use kvm_bindings::{kvm_dtable, kvm_regs, kvm_segment, kvm_sregs};

pub fn get_regs(regs: &HelX86VirtualizationRegs) -> kvm_regs {
    kvm_regs {
        rax: regs.rax,
        rbx: regs.rbx,
        rcx: regs.rcx,
        rdx: regs.rdx,
        rsi: regs.rsi,
        rdi: regs.rdi,
        rsp: regs.rsp,
        rbp: regs.rbp,
        r8: regs.r8,
        r9: regs.r9,
        r10: regs.r10,
        r11: regs.r11,
        r12: regs.r12,
        r13: regs.r13,
        r14: regs.r14,
        r15: regs.r15,
        rip: regs.rip,
        rflags: regs.rflags,
    }
}

pub fn set_regs(regs: &mut HelX86VirtualizationRegs, kvm: &kvm_regs) {
    regs.rax = kvm.rax;
    regs.rbx = kvm.rbx;
    regs.rcx = kvm.rcx;
    regs.rdx = kvm.rdx;
    regs.rsi = kvm.rsi;
    regs.rdi = kvm.rdi;
    regs.rsp = kvm.rsp;
    regs.rbp = kvm.rbp;
    regs.r8 = kvm.r8;
    regs.r9 = kvm.r9;
    regs.r10 = kvm.r10;
    regs.r11 = kvm.r11;
    regs.r12 = kvm.r12;
    regs.r13 = kvm.r13;
    regs.r14 = kvm.r14;
    regs.r15 = kvm.r15;
    regs.rip = kvm.rip;
    regs.rflags = kvm.rflags;
}

pub fn get_sregs(regs: &HelX86VirtualizationRegs) -> kvm_sregs {
    let segment = |seg: &HelX86SegmentRegister| kvm_segment {
        base: seg.base,
        limit: seg.limit,
        selector: seg.selector,
        type_: seg.type_,
        present: seg.present,
        dpl: seg.dpl,
        db: seg.db,
        s: seg.s,
        l: seg.l,
        g: seg.g,
        avl: seg.avl,
        unusable: seg.unusable,
        padding: 0,
    };

    let dtable = |table: &HelX86DescriptorTable| kvm_dtable {
        base: table.base,
        limit: table.limit,
        padding: [0; 3],
    };

    kvm_sregs {
        cs: segment(&regs.cs),
        ds: segment(&regs.ds),
        es: segment(&regs.es),
        fs: segment(&regs.fs),
        gs: segment(&regs.gs),
        ss: segment(&regs.ss),
        tr: segment(&regs.tr),
        ldt: segment(&regs.ldt),
        gdt: dtable(&regs.gdt),
        idt: dtable(&regs.idt),
        cr0: regs.cr0,
        cr2: regs.cr2,
        cr3: regs.cr3,
        cr4: regs.cr4,
        cr8: regs.cr8,
        efer: regs.efer,
        apic_base: regs.apic_base,
        // TODO: Report pending external interrupts once we can inject them.
        interrupt_bitmap: [0; 4],
    }
}

pub fn set_sregs(regs: &mut HelX86VirtualizationRegs, kvm: &kvm_sregs) {
    let segment = |seg: &kvm_segment| HelX86SegmentRegister {
        base: seg.base,
        limit: seg.limit,
        selector: seg.selector,
        type_: seg.type_,
        present: seg.present,
        dpl: seg.dpl,
        db: seg.db,
        s: seg.s,
        l: seg.l,
        g: seg.g,
        avl: seg.avl,
        unusable: seg.unusable,
    };

    let dtable = |table: &kvm_dtable| HelX86DescriptorTable {
        base: table.base,
        limit: table.limit,
    };

    regs.cs = segment(&kvm.cs);
    regs.ds = segment(&kvm.ds);
    regs.es = segment(&kvm.es);
    regs.fs = segment(&kvm.fs);
    regs.gs = segment(&kvm.gs);
    regs.ss = segment(&kvm.ss);
    regs.tr = segment(&kvm.tr);
    regs.ldt = segment(&kvm.ldt);
    regs.gdt = dtable(&kvm.gdt);
    regs.idt = dtable(&kvm.idt);
    regs.cr0 = kvm.cr0;
    regs.cr2 = kvm.cr2;
    regs.cr3 = kvm.cr3;
    regs.cr4 = kvm.cr4;
    regs.cr8 = kvm.cr8;
    regs.efer = kvm.efer;
    regs.apic_base = kvm.apic_base;

    if kvm.interrupt_bitmap != [0; 4] {
        // TODO: Queue the pending interrupt once we can inject interrupts.
        eprintln!("kvmserver: ignoring pending interrupt in KVM_SET_SREGS");
    }
}
