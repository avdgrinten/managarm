//! PCI power management.

use std::sync::atomic::Ordering;
use std::time::Duration;

use crate::EXPECT_LOCK;
use crate::uacpi::runtime;

use super::acpi::find_node_of_entity;
use super::{
    PCI_REGULAR_BAR0, PCI_REGULAR_EXPANSION_ROM_BASE_ADDRESS, PciDevice, PciEntity, PciError,
};

const CAPABILITY_POWER_MANAGEMENT: u32 = 0x01;
const CAPABILITY_PCIE: u32 = 0x10;

/// Offset of the Device Control register in the PCIe capability.
const DEVICE_CONTROL: u16 = 8;

/// Offset of the PMCSR register in the power management capability.
const PMCSR: u16 = 4;
const PMCSR_STATE_MASK: u16 = 0x3;
/// Writing this bit back clears a pending wake-up event.
const PMCSR_PME_STATUS: u16 = 0x8000;
const STATE_D0: u16 = 0;

/// PCI requires software to wait for 10 ms after a transition from D3hot to D0.
const D3HOT_RECOVERY_TIME: Duration = Duration::from_millis(10);

const COMMAND_DECODE_MASK: u16 = 0x3;

/// The configuration that we set up during enumeration or on behalf of drivers.
/// Devices may lose it on the transition from D3hot to D0.
#[derive(PartialEq, Eq)]
struct Config {
    command: u16,
    bars: Vec<u32>,
    expansion_rom: u32,
    /// Among others, this holds the maximal payload size that the firmware set up.
    device_control: Option<u16>,
    /// Address, data and mask registers of the MSI capability.
    msi: Vec<u32>,
    msi_control: Option<u16>,
    msix_control: Option<u16>,
}

/// Offset of a capability whose index is negative if the device lacks it.
fn capability_offset(entity: &PciEntity, index: i32) -> Option<u16> {
    let index = usize::try_from(index).ok()?;
    Some(entity.caps.lock().expect(EXPECT_LOCK)[index].offset)
}

fn find_capability(entity: &PciEntity, type_: u32) -> Option<u16> {
    let caps = entity.caps.lock().expect(EXPECT_LOCK);
    caps.iter()
        .find(|cap| cap.type_ == type_)
        .map(|cap| cap.offset)
}

fn msi_offset(device: &PciDevice) -> Option<u16> {
    capability_offset(&device.entity, device.msi_index.load(Ordering::Relaxed))
}

fn msix_offset(device: &PciDevice) -> Option<u16> {
    capability_offset(&device.entity, device.msix_index.load(Ordering::Relaxed))
}

/// Number of 32-bit registers that follow the first one of the MSI capability.
fn num_msi_registers(msi_control: u16) -> u16 {
    let is_64_capable = msi_control & (1 << 7) != 0;
    let is_maskable = msi_control & (1 << 8) != 0;
    2 + u16::from(is_64_capable) + u16::from(is_maskable)
}

impl Config {
    fn read(device: &PciDevice) -> Config {
        let entity = &device.entity;
        let bus = entity.parent_bus;
        let (slot, function) = (entity.slot, entity.function);

        let n_bars = entity.bars.lock().expect(EXPECT_LOCK).len() as u16;
        let bars = (0..n_bars)
            .map(|i| unsafe { bus.bar(slot, function, PCI_REGULAR_BAR0 + i * 4) })
            .collect();

        let read_control = |offset| unsafe { bus.read_config_half(slot, function, offset + 2) };
        let msi_control = msi_offset(device).map(read_control);
        let msi = match (msi_offset(device), msi_control) {
            (Some(offset), Some(control)) => (1..=num_msi_registers(control))
                .map(|i| unsafe { bus.read_config_word(slot, function, offset + i * 4) })
                .collect(),
            _ => Vec::new(),
        };

        Config {
            command: bus.command(slot, function),
            bars,
            expansion_rom: unsafe {
                bus.expansion_rom_base(slot, function, PCI_REGULAR_EXPANSION_ROM_BASE_ADDRESS)
            },
            device_control: find_capability(entity, CAPABILITY_PCIE).map(|offset| unsafe {
                bus.read_config_half(slot, function, offset + DEVICE_CONTROL)
            }),
            msi,
            msi_control,
            msix_control: msix_offset(device).map(read_control),
        }
    }

    fn write(&self, device: &PciDevice) {
        let entity = &device.entity;
        let bus = entity.parent_bus;
        let (slot, function) = (entity.slot, entity.function);

        // The device must not decode BARs that are only partially restored.
        bus.set_command(slot, function, self.command & !COMMAND_DECODE_MASK);
        for (i, &bar) in self.bars.iter().enumerate() {
            unsafe { bus.set_bar(slot, function, PCI_REGULAR_BAR0 + i as u16 * 4, bar) };
        }

        unsafe {
            bus.set_expansion_rom_base(
                slot,
                function,
                PCI_REGULAR_EXPANSION_ROM_BASE_ADDRESS,
                self.expansion_rom,
            )
        };
        if let (Some(offset), Some(control)) = (
            find_capability(entity, CAPABILITY_PCIE),
            self.device_control,
        ) {
            unsafe { bus.write_config_half(slot, function, offset + DEVICE_CONTROL, control) };
        }

        let write_control =
            |offset, value| unsafe { bus.write_config_half(slot, function, offset + 2, value) };
        if let (Some(offset), Some(control)) = (msi_offset(device), self.msi_control) {
            for (i, &word) in self.msi.iter().enumerate() {
                let offset = offset + (i as u16 + 1) * 4;
                unsafe { bus.write_config_word(slot, function, offset, word) };
            }
            write_control(offset, control);
        }
        if let (Some(offset), Some(control)) = (msix_offset(device), self.msix_control) {
            write_control(offset, control);
        }

        bus.set_command(slot, function, self.command);
    }
}

/// Transitions a device to D0. Does nothing if the device is already in D0.
pub async fn enter_d0(device: &'static PciDevice) -> Result<(), PciError> {
    let entity = &device.entity;
    let bus = entity.parent_bus;
    let (slot, function) = (entity.slot, entity.function);
    let name = format!(
        "{:04x}:{:02x}:{:02x}.{:x}",
        entity.seg, entity.bus, slot, function
    );

    let Some(offset) = find_capability(entity, CAPABILITY_POWER_MANAGEMENT) else {
        return Ok(());
    };
    let pmcsr = offset + PMCSR;
    let read_pmcsr = || unsafe { bus.read_config_half(slot, function, pmcsr) };

    // The device reports D0 before its configuration is restored, hence check under the lock.
    let _transition = device.power_transition.lock().await;

    let state = read_pmcsr() & PMCSR_STATE_MASK;
    if state == STATE_D0 {
        return Ok(());
    }

    let config = Config::read(device);

    runtime::run(move |aml| {
        if let Some(node) = find_node_of_entity(aml, entity) {
            if let Err(err) = node.execute(aml, c"_PS0") {
                println!("sif: _PS0 of {} failed: {err}", node.absolute_path());
            }
        }
    })
    .await;

    let value = read_pmcsr() & !(PMCSR_STATE_MASK | PMCSR_PME_STATUS);
    unsafe { bus.write_config_half(slot, function, pmcsr, value | STATE_D0) };
    hel::sleep_for(D3HOT_RECOVERY_TIME).await?;

    let new_state = read_pmcsr() & PMCSR_STATE_MASK;
    if new_state != STATE_D0 {
        return Err(PciError::PowerTransition { state: new_state });
    }
    println!("sif: Transitioned PCI device {name} from D{state} to D0");

    if Config::read(device) != config {
        config.write(device);
    }
    Ok(())
}
