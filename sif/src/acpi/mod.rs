pub mod battery;
pub mod dmar;
pub mod ec;
pub mod glue;
pub mod object;
pub mod pm;
pub mod ps2;
pub mod serial;
pub mod tables;

use std::sync::atomic::{AtomicU64, Ordering};

use anyhow::Result;

use crate::uacpi::init;
use crate::uacpi::runtime::Aml;

pub(crate) const PAGE_SIZE: usize = hel::PAGE_SIZE;
pub(crate) const PAGE_MASK: usize = PAGE_SIZE - 1;

pub(crate) static RSDP: AtomicU64 = AtomicU64::new(0);

#[cfg(target_arch = "x86_64")]
const INTERRUPT_MODEL: uacpi_sys::uacpi_interrupt_model = uacpi_sys::UACPI_INTERRUPT_MODEL_IOAPIC;
#[cfg(target_arch = "aarch64")]
const INTERRUPT_MODEL: uacpi_sys::uacpi_interrupt_model = uacpi_sys::UACPI_INTERRUPT_MODEL_GIC;
#[cfg(target_arch = "riscv64")]
const INTERRUPT_MODEL: uacpi_sys::uacpi_interrupt_model = uacpi_sys::UACPI_INTERRUPT_MODEL_RINTC;

pub fn set_rsdp(addr: u64) {
    RSDP.store(addr, Ordering::Relaxed);
}

pub fn has_rsdp() -> bool {
    RSDP.load(Ordering::Relaxed) != 0
}

const LOG_LEVELS: &[(&str, uacpi_sys::uacpi_log_level)] = &[
    ("error", uacpi_sys::UACPI_LOG_ERROR),
    ("warn", uacpi_sys::UACPI_LOG_WARN),
    ("info", uacpi_sys::UACPI_LOG_INFO),
    ("trace", uacpi_sys::UACPI_LOG_TRACE),
    ("debug", uacpi_sys::UACPI_LOG_DEBUG),
];

/// Applies the `uacpi.log` kernel command line option.
pub fn configure_log_level(cmdline: &str) {
    let Some(name) = cmdline
        .split_ascii_whitespace()
        .find_map(|opt| opt.strip_prefix("uacpi.log="))
    else {
        return;
    };

    let Some(&(_, level)) = LOG_LEVELS.iter().find(|(candidate, _)| *candidate == name) else {
        println!("sif: ignoring unknown uacpi.log level \"{name}\"");
        return;
    };

    init::context_set_log_level(level);
}

/// The _OSI feature strings that we answer to, which are the ones that Linux advertises.
///
/// Platform AML picks its code path based on these and firmware is only ever tested against
/// the set that Linux answers to.
const HOST_INTERFACES: &[uacpi_sys::uacpi_host_interface] = &[
    // The OS understands ACPI0004 module devices, i.e., containers of other devices.
    uacpi_sys::UACPI_HOST_INTERFACE_MODULE_DEVICE,
    // Processors may be described as ACPI0007 devices instead of Processor() objects.
    uacpi_sys::UACPI_HOST_INTERFACE_PROCESSOR_DEVICE,
    // The platform may ask for idle CPUs through an ACPI000C processor aggregator.
    uacpi_sys::UACPI_HOST_INTERFACE_PROCESSOR_AGGREGATOR_DEVICE,
];

pub fn uacpi_init(aml: Aml) -> Result<()> {
    init::initialize()?;
    for &interface in HOST_INTERFACES {
        init::enable_host_interface(interface)?;
    }
    crate::pci::config::discover_config_spaces()?;
    init::namespace_load(aml)?;
    init::set_interrupt_model(aml, INTERRUPT_MODEL)?;
    if let Err(err) = ec::init(aml) {
        println!("sif: acpi: failed to initialize the EC: {err}");
    }
    init::namespace_initialize(aml)?;

    Ok(())
}
