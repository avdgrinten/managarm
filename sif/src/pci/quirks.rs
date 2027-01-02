use arch::IoMemSpace;
use managarm::svrctl::hardware_access_handle;
use std::ptr::addr_of;

use super::PciDevice;
use super::quirks_rpi4::upload_raspberry_pi4_vl805_firmware;

use crate::acpi::{PAGE_MASK, PAGE_SIZE};

// USBLEGSUP is defined by the UHCI spec, revision 1.1, pp. 39
const UHCI_USBLEGSUP: u16 = 0xC0;
// The R/WC status bits of USBLEGSUP. Writing them with all other bits clear also disables SMI
// generation, the port 60/64 traps and the routing of the controller's IRQ to its INTx line.
const UHCI_USBLEGSUP_RWC: u16 = 0x8F00;

// The registers in UHCI's I/O space, which BAR 4 maps.
#[cfg(target_arch = "x86_64")]
const UHCI_IO_BAR: usize = 4;
#[cfg(target_arch = "x86_64")]
const UHCI_IO_SIZE: usize = 0x20;
#[cfg(target_arch = "x86_64")]
const UHCI_USBCMD: usize = 0x00;
#[cfg(target_arch = "x86_64")]
const UHCI_USBINTR: usize = 0x04;
#[cfg(target_arch = "x86_64")]
const UHCI_USBCMD_HCRESET: u16 = 1 << 1;

// Takes the controller away from the BIOS before any driver binds to it, such that SMM USB legacy
// emulation neither traps port 60/64 accesses nor keeps driving the controller.
fn uhci_bios_takeover(dev: &'static PciDevice) {
    let bus = dev.entity.parent_bus;
    let legsup =
        unsafe { bus.read_config_half(dev.entity.slot, dev.entity.function, UHCI_USBLEGSUP) };
    println!("sif:     Taking UHCI controller over from the BIOS (USBLEGSUP {legsup:#06x})");
    unsafe {
        bus.write_config_half(
            dev.entity.slot,
            dev.entity.function,
            UHCI_USBLEGSUP,
            UHCI_USBLEGSUP_RWC,
        )
    };

    #[cfg(target_arch = "x86_64")]
    if let Err(err) = uhci_reset(dev) {
        println!("sif:     Cannot access the UHCI registers: {err}");
    }
}

// Stops the schedule that the BIOS left running, such that the controller neither performs DMA nor
// raises IRQs until a driver binds to it. This has to come after disabling SMIs, as the BIOS might
// set the controller up again otherwise.
#[cfg(target_arch = "x86_64")]
fn uhci_reset(dev: &'static PciDevice) -> hel::Result<()> {
    use super::BarType;
    use crate::EXPECT_LOCK;
    use crate::pio::PioWindow;
    use std::time::Duration;

    let bar = dev
        .entity
        .bars
        .lock()
        .expect(EXPECT_LOCK)
        .get(UHCI_IO_BAR)
        .copied();
    let Some(bar) = bar.filter(|bar| {
        bar.allocated && bar.host_type == BarType::Io && bar.length >= UHCI_IO_SIZE as u64
    }) else {
        println!("sif:     UHCI I/O BAR is not usable, not resetting the controller");
        return Ok(());
    };

    let base = bar.host_address as usize;
    let window = PioWindow::new(base..base + UHCI_IO_SIZE)?;
    let space = window.enable()?;

    // SAFETY: the window covers the registers of the controller, which no driver accesses yet.
    unsafe { space.scalar_store::<u16>(UHCI_USBCMD, UHCI_USBCMD_HCRESET) };
    let mut reset_done = false;
    for _ in 0..100 {
        std::thread::sleep(Duration::from_micros(100));
        // SAFETY: as above.
        if unsafe { space.scalar_load::<u16>(UHCI_USBCMD) } & UHCI_USBCMD_HCRESET == 0 {
            reset_done = true;
            break;
        }
    }
    if !reset_done {
        println!("sif:     UHCI controller reset timed out");
    }

    // SAFETY: as above.
    unsafe {
        space.scalar_store::<u16>(UHCI_USBINTR, 0);
        space.scalar_store::<u16>(UHCI_USBCMD, 0);
    }
    Ok(())
}

const EHCI_MMIO_BAR: usize = 0;
const EHCI_MMIO_SIZE: usize = 0x100;
const EHCI_CAPLENGTH: usize = 0x00;
const EHCI_HCCPARAMS: usize = 0x08;

const EHCI_USBCMD: usize = 0x00;
const EHCI_USBSTS: usize = 0x04;
const EHCI_USBINTR: usize = 0x08;
const EHCI_USBCMD_RUN: u32 = 1 << 0;
const EHCI_USBCMD_PERIODIC_ENABLE: u32 = 1 << 4;
const EHCI_USBCMD_ASYNC_ENABLE: u32 = 1 << 5;
const EHCI_USBSTS_HCHALTED: u32 = 1 << 12;
const EHCI_USBSTS_RWC: u32 = 0x3F;

const EHCI_EECP_SHIFT: u32 = 8;
const EHCI_EECP_MIN: u16 = 0x40;

const EHCI_EXT_CAP_LEGACY_SUPPORT: u32 = 1;
const EHCI_USBLEGSUP_BIOS_OWNED: u32 = 1 << 16;
// Byte offsets of the semaphores in USBLEGSUP.
const EHCI_USBLEGSUP_BIOS_SEMAPHORE: u16 = 2;
const EHCI_USBLEGSUP_OS_SEMAPHORE: u16 = 3;

const EHCI_USBLEGCTLSTS: u16 = 4;

fn ehci_bios_handoff(dev: &'static PciDevice) {
    if let Err(err) = ehci_take_over(dev) {
        println!("sif:     Cannot access the EHCI registers: {err}");
    }
}

fn ehci_take_over(dev: &'static PciDevice) -> hel::Result<()> {
    use super::BarType;
    use crate::EXPECT_LOCK;
    use std::time::Duration;

    // map the registers from BAR0
    let bar = dev
        .entity
        .bars
        .lock()
        .expect(EXPECT_LOCK)
        .get(EHCI_MMIO_BAR)
        .copied();
    let Some(bar) = bar.filter(|bar| {
        bar.allocated && bar.host_type == BarType::Memory && bar.length >= EHCI_MMIO_SIZE as u64
    }) else {
        println!("sif:     EHCI memory BAR is not usable, not taking the controller over");
        return Ok(());
    };
    let handle = hel::access_physical(
        hardware_access_handle(),
        bar.host_address as usize & !PAGE_MASK,
        PAGE_SIZE,
        hel::CachingMode::Mmio,
    )?;
    let mapping = unsafe {
        hel::Mapping::<u8>::new(
            &handle,
            None,
            0,
            PAGE_SIZE,
            hel::MappingFlags::READ | hel::MappingFlags::WRITE,
        )
    }?;
    let space = unsafe { IoMemSpace::new(mapping.as_ptr().unwrap().as_ptr(), PAGE_SIZE) }
        .subspace(bar.offset as usize);

    let bus = dev.entity.parent_bus;
    let (slot, function) = (dev.entity.slot, dev.entity.function);

    // HCCPARAMS.EECP holds the offset of the first EHCI extended capability
    let hccparams = unsafe { space.scalar_load::<u32>(EHCI_HCCPARAMS) };
    let mut offset = ((hccparams >> EHCI_EECP_SHIFT) & 0xFC) as u16;
    let mut remaining = crate::pci::discover::MAX_CAPABILITIES;
    while offset != 0 {
        if offset < EHCI_EECP_MIN {
            println!("sif:     Invalid EHCI extended capability offset {offset:#x}, skipping");
            break;
        }
        if remaining == 0 {
            println!("sif:     The EHCI extended capability list does not terminate");
            break;
        }
        remaining -= 1;

        let header = unsafe { bus.read_config_word(slot, function, offset) };
        if header & 0xFF == EHCI_EXT_CAP_LEGACY_SUPPORT {
            ehci_legacy_handoff(dev, offset, header);
        }
        offset = ((header >> 8) & 0xFC) as u16;
    }

    // Stop the schedules that the BIOS left running, such that the controller neither performs
    // DMA nor raises IRQs.
    let caplength = usize::from(unsafe { space.scalar_load::<u8>(EHCI_CAPLENGTH) });
    let operational = space.subspace(caplength.min(EHCI_MMIO_SIZE));
    if !operational.access_ok::<u32>(EHCI_USBINTR) {
        println!("sif:     EHCI CAPLENGTH {caplength:#x} is invalid, not halting the controller");
        return Ok(());
    }

    let command = unsafe { operational.scalar_load::<u32>(EHCI_USBCMD) };
    let schedule_bits = EHCI_USBCMD_RUN | EHCI_USBCMD_PERIODIC_ENABLE | EHCI_USBCMD_ASYNC_ENABLE;
    if command & schedule_bits != 0 {
        println!("sif:     Halting EHCI controller that the BIOS left running");
        unsafe { operational.scalar_store::<u32>(EHCI_USBCMD, command & !schedule_bits) };

        // The controller halts within 16 microframes (2.3.1).
        let mut halted = false;
        for _ in 0..100 {
            std::thread::sleep(Duration::from_micros(100));
            if unsafe { operational.scalar_load::<u32>(EHCI_USBSTS) } & EHCI_USBSTS_HCHALTED != 0 {
                halted = true;
                break;
            }
        }
        if !halted {
            println!("sif:     EHCI controller did not halt");
        }
    }

    unsafe {
        operational.scalar_store::<u32>(EHCI_USBINTR, 0);
        operational.scalar_store::<u32>(EHCI_USBSTS, EHCI_USBSTS_RWC);
    }
    Ok(())
}

// Requests ownership through the USBLEGSUP capability at offset and disables the BIOS's SMIs.
fn ehci_legacy_handoff(dev: &'static PciDevice, offset: u16, mut legsup: u32) {
    use std::time::Duration;

    let bus = dev.entity.parent_bus;
    let (slot, function) = (dev.entity.slot, dev.entity.function);

    println!("sif:     Taking EHCI controller over from the BIOS (USBLEGSUP {legsup:#010x})");
    if legsup & EHCI_USBLEGSUP_BIOS_OWNED != 0 {
        unsafe { bus.write_config_byte(slot, function, offset + EHCI_USBLEGSUP_OS_SEMAPHORE, 1) };

        for _ in 0..100 {
            if legsup & EHCI_USBLEGSUP_BIOS_OWNED == 0 {
                break;
            }
            std::thread::sleep(Duration::from_millis(10));
            legsup = unsafe { bus.read_config_word(slot, function, offset) };
        }
        if legsup & EHCI_USBLEGSUP_BIOS_OWNED != 0 {
            println!("sif:     EHCI BIOS handoff timed out, clearing the BIOS semaphore");
            unsafe {
                bus.write_config_byte(slot, function, offset + EHCI_USBLEGSUP_BIOS_SEMAPHORE, 0)
            };
        }
    }

    // The BIOS might take the controller back through an SMI otherwise.
    unsafe { bus.write_config_word(slot, function, offset + EHCI_USBLEGCTLSTS, 0) };
}

fn switch_usb_ports_to_xhci(dev: &'static PciDevice) {
    println!("sif:     Switching USB ports to XHCI!");
    let bus = dev.entity.parent_bus;

    // The port routing registers are specific to Intel's xHCI controllers.
    let usb3_ports_avail =
        unsafe { bus.read_config_word(dev.entity.slot, dev.entity.function, 0xDC) };
    unsafe { bus.write_config_word(dev.entity.slot, dev.entity.function, 0xD8, usb3_ports_avail) };

    let usb2_ports_avail =
        unsafe { bus.read_config_word(dev.entity.slot, dev.entity.function, 0xD4) };
    unsafe { bus.write_config_word(dev.entity.slot, dev.entity.function, 0xD0, usb2_ports_avail) };
}

const IGD_OPREGION_SIGNATURE: &[u8; 16] = b"IntelGraphicsMem";
const IGD_OPREGION_SIZE: u64 = 8 * 1024;

const IGD_OPREGION_ASLE_OFFSET: usize = 0x300;
const IGD_OPREGION_VBT_OFFSET: u64 = 0x400;
const IGD_OPREGION_ASLE_EXT_OFFSET: u64 = 0x1C00;

const IGD_MBOX_ASLE: u32 = 1 << 2;
const IGD_MBOX_VBT: u32 = 1 << 3;
const IGD_MBOX_ASLE_EXT: u32 = 1 << 4;

#[repr(C, packed)]
struct IgdOpregionHeader {
    signature: [u8; 16],
    size: u32,
    over_reserved: u8,
    over_revision: u8,
    over_minor: u8,
    over_major: u8,
    sver: [u8; 32],
    vver: [u8; 16],
    gver: [u8; 16],
    mbox: u32,
    dmod: u32,
    pcon: u32,
    dver: [u8; 32],
    reserved: [u8; 124],
}

const _: () = {
    assert!(size_of::<IgdOpregionHeader>() == 256);
};

#[repr(C, packed)]
struct IgdOpregionAsle {
    ardy: u32,
    aslc: u32,
    tche: u32,
    alsi: u32,
    bclp: u32,
    pfit: u32,
    cblv: u32,
    bclm: [u16; 20],
    cpfm: u32,
    epfm: u32,
    plut: [u8; 74],
    pfmb: u32,
    cddv: u32,
    pcft: u32,
    srot: u32,
    iuer: u32,
    fdss: u64,
    fdsp: u32,
    stat: u32,
    rvda: u64,
    rvds: u32,
    reserved: [u8; 58],
}

fn read_intel_integrated_graphics_vbt(dev: &'static PciDevice) {
    let bus = dev.entity.parent_bus;

    // ASLS is specific to Intel's integrated graphics.
    let asls_phys =
        (unsafe { bus.read_config_word(dev.entity.slot, dev.entity.function, 0xFC) }) as u64;
    if asls_phys == 0 {
        // ACPI OpRegion not supported.
        println!("sif:     ASLS unset, broken firmware? GPU unusable");
        return;
    }

    println!("sif:     OpRegion physical address {asls_phys:#x}");

    let page_off = (asls_phys as usize) & PAGE_MASK;
    let aligned = (asls_phys as usize) & !PAGE_MASK;
    let span = (0x2000 + page_off + PAGE_MASK) & !PAGE_MASK;

    let Ok(handle) = hel::access_physical(
        hardware_access_handle(),
        aligned,
        span,
        hel::CachingMode::Default,
    ) else {
        println!("sif:     Failed to access the OpRegion");
        return;
    };
    let Ok(mapping) =
        (unsafe { hel::Mapping::<u8>::new(&handle, None, 0, span, hel::MappingFlags::READ) })
    else {
        println!("sif:     Failed to map the OpRegion");
        return;
    };
    let base = unsafe { mapping.as_ptr() }.unwrap().as_ptr();
    let opregion = unsafe { base.add(page_off) } as *const IgdOpregionHeader;

    let signature = unsafe { addr_of!((*opregion).signature).read_unaligned() };
    if &signature != IGD_OPREGION_SIGNATURE {
        println!("sif:     OpRegion signature invalid, GPU unusable");
        return;
    }

    let major = unsafe { addr_of!((*opregion).over_major).read_unaligned() };
    let minor = unsafe { addr_of!((*opregion).over_minor).read_unaligned() };
    let revision = unsafe { addr_of!((*opregion).over_revision).read_unaligned() };

    println!("sif:     found ACPI OpRegion {major}.{minor}.{revision}");

    let mbox = unsafe { addr_of!((*opregion).mbox).read_unaligned() };

    let asle = if mbox & IGD_MBOX_ASLE != 0 {
        Some(
            unsafe { (opregion as *const u8).add(IGD_OPREGION_ASLE_OFFSET) }
                as *const IgdOpregionAsle,
        )
    } else {
        None
    };

    if major >= 2
        && let Some(asle) = asle
    {
        let mut rvda = unsafe { addr_of!((*asle).rvda).read_unaligned() };
        let rvds = unsafe { addr_of!((*asle).rvds).read_unaligned() };

        if rvda != 0 && rvds != 0 {
            // In OpRegion v2.1+, rvda was changed to a relative offset.
            if major > 2 || (major == 2 && minor >= 1) {
                if rvda < IGD_OPREGION_SIZE {
                    println!("sif:     VBT base shouldn't be within OpRegion, but it is!");
                }

                rvda += asls_phys;
            }

            // OpRegion 2.0: rvda is a physical address.
            dev.igd_vbt
                .set((rvda, rvds as u64))
                .expect("sif: Intel IGD VBT was already discovered");
            return;
        }
    }

    if mbox & IGD_MBOX_VBT == 0 {
        // The ACPI OpRegion does not support the VBT mailbox when it should.
        return;
    }

    let vbt_size = (if mbox & IGD_MBOX_ASLE_EXT != 0 {
        IGD_OPREGION_ASLE_EXT_OFFSET
    } else {
        IGD_OPREGION_SIZE
    }) - IGD_OPREGION_VBT_OFFSET;

    dev.igd_vbt
        .set((asls_phys + IGD_OPREGION_VBT_OFFSET, vbt_size))
        .expect("sif: Intel IGD VBT was already discovered");
}

fn enable_nvidia_hda(dev: &'static PciDevice) {
    if dev.entity.device_id < 0x08A0 {
        return;
    }

    let bus = dev.entity.parent_bus;
    // Register 0x488 lies in extended config space, which legacy config mechanisms cannot reach.
    if !bus.io.supports_4k_config_space() {
        return;
    }
    // This register is specific to NVIDIA GPUs.
    let v = unsafe { bus.read_config_word(dev.entity.slot, 0, 0x488) };
    if v & (1 << 25) != 0 {
        return;
    }

    println!("sif:     Enabling HDA function on NVIDIA GPU");
    unsafe { bus.write_config_word(dev.entity.slot, 0, 0x488, v | (1 << 25)) };
}

struct Quirk {
    pci_class: Option<u8>,
    pci_subclass: Option<u8>,
    pci_interface: Option<u8>,
    pci_vendor: Option<u16>,
    pci_segment: Option<u16>,
    pci_bus: Option<u8>,
    pci_slot: Option<u8>,
    pci_func: Option<u8>,
    func: fn(&'static PciDevice),
}

const DEFAULT_QUIRK: Quirk = Quirk {
    pci_class: None,
    pci_subclass: None,
    pci_interface: None,
    pci_vendor: None,
    pci_segment: None,
    pci_bus: None,
    pci_slot: None,
    pci_func: None,
    func: |_| {},
};

// The same table as thor's.
static QUIRKS: &[Quirk] = &[
    Quirk {
        pci_class: Some(0x0C),
        pci_subclass: Some(0x03),
        pci_interface: Some(0x00),
        func: uhci_bios_takeover,
        ..DEFAULT_QUIRK
    },
    Quirk {
        pci_class: Some(0x0C),
        pci_subclass: Some(0x03),
        pci_interface: Some(0x20),
        func: ehci_bios_handoff,
        ..DEFAULT_QUIRK
    },
    Quirk {
        pci_class: Some(0x0C),
        pci_subclass: Some(0x03),
        pci_interface: Some(0x30),
        pci_vendor: Some(0x8086),
        func: switch_usb_ports_to_xhci,
        ..DEFAULT_QUIRK
    },
    Quirk {
        pci_class: Some(0x0C),
        pci_subclass: Some(0x03),
        pci_interface: Some(0x30),
        pci_vendor: Some(0x1106),
        func: upload_raspberry_pi4_vl805_firmware,
        ..DEFAULT_QUIRK
    },
    Quirk {
        pci_class: Some(0x03),
        pci_subclass: Some(0x00),
        pci_vendor: Some(0x8086),
        pci_bus: Some(0),
        pci_slot: Some(2),
        pci_func: Some(0),
        func: read_intel_integrated_graphics_vbt,
        ..DEFAULT_QUIRK
    },
    Quirk {
        pci_class: Some(0x03),
        pci_vendor: Some(0x10de),
        func: enable_nvidia_hda,
        ..DEFAULT_QUIRK
    },
];

pub fn apply_pci_device_quirks(dev: &'static PciDevice) {
    for quirk in QUIRKS {
        if quirk.pci_class.is_some_and(|v| dev.entity.class_code != v) {
            continue;
        }

        if quirk
            .pci_subclass
            .is_some_and(|v| dev.entity.sub_class != v)
        {
            continue;
        }

        if quirk
            .pci_interface
            .is_some_and(|v| dev.entity.interface != v)
        {
            continue;
        }

        if quirk.pci_vendor.is_some_and(|v| dev.entity.vendor != v) {
            continue;
        }

        if quirk.pci_segment.is_some_and(|v| dev.entity.seg != v) {
            continue;
        }

        if quirk.pci_bus.is_some_and(|v| dev.entity.bus != v) {
            continue;
        }

        if quirk.pci_slot.is_some_and(|v| dev.entity.slot != v) {
            continue;
        }

        if quirk.pci_func.is_some_and(|v| dev.entity.function != v) {
            continue;
        }

        (quirk.func)(dev);
    }
}
