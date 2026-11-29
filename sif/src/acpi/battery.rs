use std::{
    collections::HashMap,
    ffi::CStr,
    sync::{Arc, Mutex},
};

use anyhow::Result;
use event_listener::Event;
use managarm::hw::server::{Battery, BatteryState as HwBatteryState, serve_battery};
use managarm::mbus::create_entity;

use crate::acpi::object;
use crate::entity::{decimal, serve_entity_lanes, string};
use crate::uacpi::handlers;
use crate::uacpi::namespace::{self, IterationDecision, NamespaceNode};
use crate::uacpi::runtime::{self, Aml};
use crate::{EXPECT_LOCK, leak};

const HID_BATTERY: &CStr = c"PNP0C0A";
const UNKNOWN: u64 = 0xFFFFFFFF;

mod bif {
    pub mod power_unit {
        pub const MILLIWATT: u64 = 0;
        pub const MILLIAMPERE: u64 = 1;
    }
}

mod bst {
    pub mod state {
        pub const DISCHARGING: u64 = 1 << 0;
        pub const CHARGING: u64 = 1 << 1;
        pub const CRITICAL_ENERGY_STATE: u64 = 1 << 2;
        pub const CHARGE_LIMITING: u64 = 1 << 3;
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum PowerUnit {
    Milliwatt,
    Milliampere,
}

impl PowerUnit {
    fn from_acpi(units: u64) -> Option<PowerUnit> {
        match units {
            bif::power_unit::MILLIWATT => Some(PowerUnit::Milliwatt),
            bif::power_unit::MILLIAMPERE => Some(PowerUnit::Milliampere),
            _ => None,
        }
    }
}

fn milliwatthours(units: PowerUnit, capacity: u32, voltage: Option<u32>) -> Option<u32> {
    match units {
        PowerUnit::Milliwatt => Some(capacity),
        PowerUnit::Milliampere => voltage.map(|voltage| capacity * voltage),
    }
}

#[derive(Clone, Default)]
struct BatteryState {
    units: Option<PowerUnit>,

    charging: bool,
    rate_milliwatt: Option<u32>,
    rate_milliampere: Option<u32>,
    voltage: Option<u32>,
    design_voltage: Option<u32>,

    remaining_capacity_milliwatthours: Option<u32>,
    design_capacity_milliwatthours: Option<u32>,
    last_full_charge_capacity_milliwatthours: Option<u32>,
}

impl BatteryState {
    fn update_bif(&mut self, aml: Aml, node: NamespaceNode) {
        let bif = match node.eval_package(aml, c"_BIF") {
            Ok(bif) => bif,
            Err(err) => {
                println!("sif: acpi: battery _BIF error: {err}");
                return;
            }
        };
        let bif = match bif.package() {
            Ok(bif) => bif,
            Err(err) => {
                println!("sif: acpi: battery _BIF error: {err}");
                return;
            }
        };

        self.units = bif.integer(0).and_then(PowerUnit::from_acpi);

        self.design_voltage = bif
            .integer(4)
            .filter(|&voltage| voltage != UNKNOWN)
            .map(|voltage| voltage as u32);

        let design_capacity = bif.integer(1).filter(|&capacity| capacity != UNKNOWN);
        self.design_capacity_milliwatthours = match (self.units, design_capacity) {
            (Some(units), Some(capacity)) => milliwatthours(units, capacity as u32, self.voltage),
            _ => None,
        };

        let last_full_charge_capacity = bif.integer(2).filter(|&capacity| capacity != UNKNOWN);
        self.last_full_charge_capacity_milliwatthours =
            match (self.units, last_full_charge_capacity) {
                (Some(units), Some(capacity)) => {
                    milliwatthours(units, capacity as u32, self.voltage)
                }
                _ => None,
            };
    }

    fn update_bst(&mut self, aml: Aml, node: NamespaceNode) {
        let bst = match node.eval_package(aml, c"_BST") {
            Ok(bst) => bst,
            Err(err) => {
                println!("sif: acpi: battery _BST error: {err}");
                return;
            }
        };
        let bst = match bst.package() {
            Ok(bst) => bst,
            Err(err) => {
                println!("sif: acpi: battery _BST error: {err}");
                return;
            }
        };

        if let Some(state) = bst.integer(0) {
            if state & bst::state::DISCHARGING != 0 {
                self.charging = false;
            }
            if state & bst::state::CHARGING != 0 {
                self.charging = true;
            }
            if state & bst::state::CRITICAL_ENERGY_STATE != 0 {
                println!("sif: acpi: battery state: critical energy");
            }
            if state & bst::state::CHARGE_LIMITING != 0 {
                println!("sif: acpi: battery state: charge limiting");
            }
        }

        self.voltage = bst
            .integer(3)
            .filter(|&voltage| voltage != UNKNOWN)
            .map(|voltage| voltage as u32);

        let rate = bst.integer(1).filter(|&rate| rate != UNKNOWN);
        match (self.units, rate) {
            (Some(PowerUnit::Milliampere), Some(rate)) => {
                let rate = (rate as i32).unsigned_abs();
                self.rate_milliampere = Some(rate);
                self.rate_milliwatt = self.voltage.map(|voltage| rate * voltage);
            }
            (Some(PowerUnit::Milliwatt), Some(rate)) => {
                let rate = rate as u32;
                self.rate_milliwatt = Some(rate);
                // Firmware may report a voltage of zero; treat the current as unknown then.
                self.rate_milliampere = self.voltage.and_then(|voltage| rate.checked_div(voltage));
            }
            _ => {
                self.rate_milliwatt = None;
                self.rate_milliampere = None;
            }
        }

        let remaining_capacity = bst.integer(2).filter(|&capacity| capacity != UNKNOWN);
        self.remaining_capacity_milliwatthours = match (self.units, remaining_capacity) {
            (Some(units), Some(capacity)) => milliwatthours(units, capacity as u32, self.voltage),
            _ => None,
        };
    }

    fn update(&mut self, aml: Aml, node: NamespaceNode) {
        self.update_bif(aml, node);
        self.update_bst(aml, node);
    }

    fn to_protocol(&self) -> HwBatteryState {
        let scale = |value: Option<u32>| value.map(|value| u64::from(value) * 1000);

        HwBatteryState {
            charging: self.charging,
            current_now: scale(self.rate_milliampere),
            power_now: scale(self.rate_milliwatt),
            energy_now: scale(self.remaining_capacity_milliwatthours),
            energy_full: scale(self.last_full_charge_capacity_milliwatthours),
            energy_full_design: scale(self.design_capacity_milliwatthours),
            voltage_now: scale(self.voltage),
            voltage_min_design: scale(self.design_voltage),
        }
    }
}

struct BatteryObject {
    id: usize,
    node: NamespaceNode,
    state: Mutex<BatteryState>,
    // Serializes the updates of the acpi and acpi-notify threads, across their AML.
    updating: Mutex<()>,
    event: Event,
}

impl BatteryObject {
    fn new(node: NamespaceNode, id: usize) -> BatteryObject {
        BatteryObject {
            id,
            node,
            state: Mutex::new(BatteryState::default()),
            updating: Mutex::new(()),
            event: Event::new(),
        }
    }

    fn update(&self, aml: Aml) {
        let _updating = self.updating.lock().expect(EXPECT_LOCK);
        // AML can take long, hence do not hold the lock that serving the battery takes.
        let mut state = self.state.lock().expect(EXPECT_LOCK).clone();
        state.update(aml, self.node);

        println!(
            "sif: acpi: battery {}: {}, {:?} of {:?} mWh at {:?} mV, {:?} mW",
            self.id,
            if state.charging {
                "charging"
            } else {
                "discharging"
            },
            state.remaining_capacity_milliwatthours,
            state.last_full_charge_capacity_milliwatthours,
            state.voltage,
            state.rate_milliwatt,
        );
        *self.state.lock().expect(EXPECT_LOCK) = state;
    }
}

impl Battery for BatteryObject {
    async fn state(&self, block_until_ready: bool) -> HwBatteryState {
        if block_until_ready {
            self.event.listen().await;
        }
        self.state.lock().expect(EXPECT_LOCK).to_protocol()
    }
}

fn notification(aml: Aml, battery: &BatteryObject, value: u64) {
    println!(
        "sif: acpi: battery {} received AML Notify({value})",
        battery.id
    );

    battery.update(aml);
    battery.event.notify(usize::MAX);
}

async fn publish_battery(node: NamespaceNode, id: usize) -> Result<()> {
    let battery = Arc::new(BatteryObject::new(node, id));

    // Install the handler first, such that no Notify() goes unseen after the initial update.
    let notified = Arc::clone(&battery);
    handlers::install_notify_handler(node, move |aml, _node, value| {
        notification(aml, &notified, value)
    })
    .await?;

    let updated = Arc::clone(&battery);
    runtime::run(move |aml| updated.update(aml)).await;

    let parent = object::publish(node, id).await?;

    let mut props = HashMap::new();
    props.insert("class".into(), string("power_supply"));
    props.insert("power_supply.type".into(), string("battery"));
    props.insert("power_supply.id".into(), string(&id.to_string()));
    props.insert("drvcore.mbus-parent".into(), decimal(parent.id()));

    println!("sif: acpi: publishing battery {id}");
    let manager = leak(create_entity("battery", &props).await?);
    hel::spawn(serve_entity_lanes(manager, move |lane| {
        hel::spawn(serve_battery(lane, Arc::clone(&battery)));
    }));

    Ok(())
}

fn find_batteries(aml: Aml) -> Result<Vec<NamespaceNode>> {
    let mut nodes = Vec::new();
    namespace::find_devices_at(aml, NamespaceNode::root(), &[HID_BATTERY], |node| {
        if node.find(aml, c"_BIF").ok().flatten().is_some()
            && node.find(aml, c"_BST").ok().flatten().is_some()
        {
            nodes.push(node);
        }
        IterationDecision::Continue
    })?;
    Ok(nodes)
}

pub async fn publish() -> Result<()> {
    let nodes = runtime::run(find_batteries).await?;

    let count = nodes.len();
    for (id, node) in nodes.into_iter().enumerate() {
        if let Err(err) = publish_battery(node, id).await {
            println!("sif: acpi: failed to publish battery {id}: {err}");
        }
    }

    if count == 0 {
        println!("sif: acpi: no battery devices on the system");
    }

    Ok(())
}
