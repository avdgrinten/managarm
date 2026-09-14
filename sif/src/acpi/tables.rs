//! Publishes the installed ACPI tables, which devserver exposes in /sys/firmware/acpi/tables.

use std::collections::HashMap;
use std::sync::Arc;

use anyhow::Result;
use managarm::hw::server::{AcpiTables, serve_acpi_tables};
use managarm::hw::{AcpiTable, Error as HwError};
use managarm::mbus::create_entity;

use crate::entity::{serve_entity_lanes, string};
use crate::leak;
use crate::uacpi::table::{Table, table_count};

struct InstalledTables;

impl AcpiTables for InstalledTables {
    fn table(&self, index: usize) -> managarm::hw::Result<AcpiTable> {
        // Check the bound ourselves as uACPI logs an error for out-of-range indices.
        if index >= table_count() {
            return Err(HwError::OutOfBounds);
        }
        let table = Table::get_by_index(index).and_then(|table| {
            Ok(AcpiTable {
                dynamic: table.is_dynamic()?,
                data: table.bytes().to_vec(),
            })
        });
        table.map_err(|err| {
            println!("sif: acpi: cannot get table {index}: {err}");
            HwError::DeviceError
        })
    }
}

/// Publishes the acpi-tables entity.
pub async fn publish() -> Result<()> {
    let mut props = HashMap::new();
    props.insert("unix.subsystem".into(), string("firmware"));
    props.insert("firmware.type".into(), string("acpi"));

    let manager = leak(create_entity("acpi-tables", &props).await?);
    let tables = Arc::new(InstalledTables);
    hel::spawn(serve_entity_lanes(manager, move |lane| {
        hel::spawn(serve_acpi_tables(lane, tables.clone()));
    }));

    Ok(())
}
