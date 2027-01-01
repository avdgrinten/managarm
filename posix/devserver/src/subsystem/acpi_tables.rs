//! /sys/firmware/acpi/tables: the installed ACPI tables as binary attributes.

use std::collections::HashMap;
use std::sync::Arc;

use anyhow::Result;
use managarm::hw;
use managarm::mbus;

use crate::device::Model;
use crate::subsystem::{Installed, observe, remote_lane};
use crate::sysfs::StaticAttribute;

async fn fetch_tables(hw: &hw::Device) -> hw::Result<Vec<hw::AcpiTable>> {
    let mut tables = Vec::new();
    for index in 0.. {
        match hw.get_acpi_table(index).await {
            Ok(table) => tables.push(table),
            Err(hw::Error::OutOfBounds) => break,
            // One unreadable table should not hide the others.
            Err(hw::Error::DeviceError) => {
                eprintln!("devserver: ACPI table {index} is not available");
            }
            Err(e) => return Err(e),
        }
    }
    Ok(tables)
}

/// Returns the signature of a table in a form that is usable as a file name.
fn signature(table: &hw::AcpiTable) -> String {
    let bytes = table.data.iter().copied().chain(std::iter::repeat(0));
    bytes
        .take(4)
        .map(|c| match c {
            c if c.is_ascii_graphic() && c != b'/' => char::from(c),
            _ => '_',
        })
        .collect()
}

/// Names the tables like Linux does: the signature, numbered from 1 if it occurs more than once.
/// Static and dynamic tables share the numbering, which acpidump relies on.
fn file_names(tables: &[hw::AcpiTable]) -> Vec<String> {
    let mut totals: HashMap<String, usize> = HashMap::new();
    for table in tables {
        *totals.entry(signature(table)).or_default() += 1;
    }

    let mut seen: HashMap<String, usize> = HashMap::new();
    tables
        .iter()
        .map(|table| {
            let signature = signature(table);
            let instance = seen.entry(signature.clone()).or_default();
            *instance += 1;
            if totals[&signature] > 1 {
                format!("{signature}{instance}")
            } else {
                signature
            }
        })
        .collect()
}

// TODO: Tables that AML loads after this point do not show up.
async fn install_tables(
    model: Arc<Model>,
    event: mbus::EnumerationEvent,
) -> Result<Vec<Box<dyn Installed>>> {
    let hw = hw::Device::new(remote_lane(&event).await?);
    let tables = fetch_tables(&hw).await?;

    let static_dir = model.firmware_dir.dir("acpi")?.dir("tables")?;
    // Like on Linux, this directory exists even if it is empty.
    let dynamic_dir = static_dir.dir("dynamic")?;
    for (name, table) in file_names(&tables).iter().zip(tables) {
        let dir = if table.dynamic {
            &dynamic_dir
        } else {
            &static_dir
        };
        dir.create_attr(name, StaticAttribute::new_root_only(table.data))?;
    }
    // The tables are not a device.
    Ok(Vec::new())
}

pub async fn run(model: Arc<Model>) -> Result<()> {
    let filters = [
        mbus::Filter::Equals("unix.subsystem", "firmware"),
        mbus::Filter::Equals("firmware.type", "acpi"),
    ];
    observe(mbus::Filter::Conjunction(&filters), |scope, event| {
        scope.install(
            "ACPI tables".to_string(),
            install_tables(model.clone(), event),
        );
    })
    .await
}
