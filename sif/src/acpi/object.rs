use std::collections::BTreeMap;
use std::ffi::CStr;
use std::sync::{Arc, Mutex};

use anyhow::Result;
use managarm::hw::Error as HwError;
use managarm::hw::server::{AcpiObject, AcpiResources, serve_acpi_object};
use managarm::mbus::{EntityManager, Properties, create_entity};
use managarm::svrctl::hardware_access_handle;

use crate::entity::{serve_entity_lanes, string};
use crate::uacpi::namespace::{self, IterationDecision, NamespaceNode};
use crate::uacpi::resources::Resource;
use crate::uacpi::runtime::{self, Aml};
use crate::{EXPECT_LOCK, leak};

pub struct NodeObject {
    node: NamespaceNode,
    irq_objects: Mutex<BTreeMap<usize, &'static hel::Handle>>,
}

impl NodeObject {
    pub fn new(node: NamespaceNode) -> NodeObject {
        NodeObject {
            node,
            irq_objects: Mutex::new(BTreeMap::new()),
        }
    }
}

fn port_list(resource: &Resource) -> Option<Vec<u16>> {
    match resource {
        Resource::Io(io) => Some(
            (0..u16::from(io.length()))
                .map(|i| io.minimum() + i)
                .collect(),
        ),
        Resource::FixedIo(io) => Some(
            (0..u16::from(io.length()))
                .map(|i| io.address() + i)
                .collect(),
        ),
        _ => None,
    }
}

fn irq_list(resource: &Resource) -> Option<Vec<u32>> {
    match resource {
        Resource::Irq(irq) => Some(irq.irqs().iter().map(|&i| u32::from(i)).collect()),
        Resource::ExtendedIrq(irq) => Some(irq.irqs().to_vec()),
        _ => None,
    }
}

fn resolve_irq_to_gsi(irq: u32) -> u32 {
    #[cfg(target_arch = "x86_64")]
    {
        crate::isa::resolve_isa_irq(irq).gsi
    }
    #[cfg(not(target_arch = "x86_64"))]
    {
        irq
    }
}

fn collect_resources(aml: Aml, node: NamespaceNode) -> Option<AcpiResources> {
    let resources = node.current_resources(aml).ok()?;

    let mut out = AcpiResources::default();
    for resource in resources.iter() {
        match &resource {
            Resource::Io(io) => out
                .io_ports
                .extend((0..u16::from(io.length())).map(|i| io.minimum() + i)),
            Resource::FixedIo(io) => out
                .fixed_io_ports
                .extend((0..u16::from(io.length())).map(|i| io.address() + i)),
            // TODO: Let clients access memory resources.
            Resource::Memory(_) => (),
            Resource::Other(type_) => {
                println!("sif: acpi: ignoring _CRS resource of type {type_}")
            }
            // IRQ resources are collected below.
            Resource::Irq(_) | Resource::ExtendedIrq(_) => (),
        }
        if let Some(irqs) = irq_list(&resource) {
            out.irqs.extend(irqs);
        }
    }
    Some(out)
}

/// Returns the ports of the index-th port resource of _CRS.
fn find_ports(aml: Aml, node: NamespaceNode, index: usize) -> managarm::hw::Result<Vec<usize>> {
    let resources = node
        .current_resources(aml)
        .map_err(|_| HwError::DeviceError)?;

    let mut i = 0;
    for resource in resources.iter() {
        let Some(ports) = port_list(&resource) else {
            continue;
        };
        if i == index {
            return Ok(ports.iter().map(|&port| usize::from(port)).collect());
        }
        i += 1;
    }
    Err(HwError::OutOfBounds)
}

/// Returns the index-th interrupt of _CRS.
fn find_irq(aml: Aml, node: NamespaceNode, index: usize) -> managarm::hw::Result<u32> {
    let resources = node
        .current_resources(aml)
        .map_err(|_| HwError::DeviceError)?;

    let mut irqs = Vec::new();
    for resource in resources.iter() {
        if let Some(list) = irq_list(&resource) {
            irqs.extend(list);
        }
    }

    irqs.get(index).copied().ok_or(HwError::OutOfBounds)
}

impl AcpiObject for NodeObject {
    async fn resources(&self) -> Option<AcpiResources> {
        let node = self.node;
        runtime::run(move |aml| collect_resources(aml, node)).await
    }

    async fn access_ports(&self, index: usize) -> managarm::hw::Result<hel::Handle> {
        let node = self.node;
        let ports = runtime::run(move |aml| find_ports(aml, node, index)).await?;
        Ok(hel::access_io(hardware_access_handle(), &ports)?)
    }

    async fn access_irq(&self, index: usize) -> managarm::hw::Result<&hel::Handle> {
        if let Some(&object) = self.irq_objects.lock().expect(EXPECT_LOCK).get(&index) {
            return Ok(object);
        }

        let node = self.node;
        let irq = runtime::run(move |aml| find_irq(aml, node, index)).await?;
        let gsi = resolve_irq_to_gsi(irq);

        // Another request for the same IRQ may have completed while _CRS was evaluated.
        let mut objects = self.irq_objects.lock().expect(EXPECT_LOCK);
        if let Some(&object) = objects.get(&index) {
            return Ok(object);
        }
        let pin = hel::access_irq_by_gsi(hardware_access_handle(), u64::from(gsi))?;
        let object = leak(hel::handle_irq(&pin)?);
        objects.insert(index, object);
        Ok(object)
    }
}

/// Publishes the acpi-object entity of a node and starts serving it.
pub async fn publish(node: NamespaceNode, instance: usize) -> Result<&'static EntityManager> {
    publish_with_properties(node, instance, Properties::new()).await
}

/// Like [`publish`], but adds props to the properties of the entity.
pub async fn publish_with_properties(
    node: NamespaceNode,
    instance: usize,
    mut props: Properties,
) -> Result<&'static EntityManager> {
    let path = node.absolute_path();

    props.insert("unix.subsystem".into(), string("acpi"));
    props.insert("acpi.path".into(), string(&path));
    let (hid, cid) = runtime::run(move |aml| {
        let hid = node.eval_hid(aml).ok().flatten();
        let cid = node
            .eval_cid(aml)
            .ok()
            .flatten()
            .and_then(|ids| ids.into_iter().next());
        (hid, cid)
    })
    .await;
    if let Some(hid) = hid {
        props.insert("acpi.hid".into(), string(&hid));
    }
    if let Some(cid) = cid {
        props.insert("acpi.cid".into(), string(&cid));
    }
    props.insert("acpi.instance".into(), string(&instance.to_string()));

    println!("sif: acpi: publishing object {path}");
    let manager = leak(create_entity("acpi-object", &props).await?);
    let object = Arc::new(NodeObject::new(node));
    hel::spawn(serve_entity_lanes(manager, move |lane| {
        hel::spawn(serve_acpi_object(lane, object.clone()));
    }));

    Ok(manager)
}

fn find_devices(aml: Aml, hids: &[&CStr]) -> Result<Vec<NamespaceNode>> {
    let mut nodes = Vec::new();
    namespace::find_devices_at(aml, NamespaceNode::root(), hids, |node| {
        nodes.push(node);
        IterationDecision::Continue
    })?;
    Ok(nodes)
}

pub async fn publish_devices(hids: &'static [&'static CStr]) -> Result<()> {
    let nodes = runtime::run(move |aml| find_devices(aml, hids)).await?;

    for (instance, node) in nodes.into_iter().enumerate() {
        if let Err(err) = publish(node, instance).await {
            println!(
                "sif: acpi: Not publishing {}: {err:#}",
                node.absolute_path()
            );
        }
    }
    Ok(())
}
