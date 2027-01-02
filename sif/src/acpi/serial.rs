use anyhow::Result;
use std::ffi::CStr;

const ACPI_HID_SERIAL: &[&CStr] = &[c"PNP0501"];

pub async fn publish() -> Result<()> {
    crate::acpi::object::publish_devices(ACPI_HID_SERIAL).await
}
