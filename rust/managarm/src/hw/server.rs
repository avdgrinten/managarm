use std::sync::Arc;

use async_trait::async_trait;
use bragi::Message;
use hel::{Accept, Handle, PushDescriptor, ReceiveInline, SendBuffer, submit_async};

use crate::hw::bindings::Errors;

use super::bindings;
use super::pci::{IoType, PowerState};

fn encode_hw_error(err: &super::Error) -> Errors {
    match err {
        super::Error::OutOfBounds => Errors::OutOfBounds,
        super::Error::IllegalArguments => Errors::IllegalArguments,
        super::Error::ResourceExhaustion => Errors::ResourceExhaustion,
        super::Error::PropertyNotFound => Errors::PropertyNotFound,
        super::Error::HelError(hel::Error::NoMemory) => Errors::ResourceExhaustion,
        _ => Errors::DeviceError,
    }
}

#[derive(Debug, Clone, Copy, Default)]
pub struct BarDescriptor {
    pub io_type: IoType,
    pub host_type: IoType,
    pub address: u64,
    pub length: u64,
    pub offset: u32,
}

#[derive(Debug, Clone, Copy, Default)]
pub struct CapDescriptor {
    pub type_: u32,
    pub offset: u64,
    pub length: u64,
}

/// Geometry of a framebuffer, as reported by GetFbInfo.
#[derive(Debug, Clone, Copy, Default)]
pub struct FbInfo {
    pub pitch: u32,
    pub width: u32,
    pub height: u32,
    pub bpp: u32,
    pub fb_type: u32,
}

#[async_trait(?Send)]
pub trait PciDevice {
    fn bars(&self) -> [BarDescriptor; 6];
    fn capabilities(&self) -> Vec<CapDescriptor>;
    fn expansion_rom(&self) -> (u64, u64) {
        (0, 0)
    }
    fn num_msis(&self) -> u32 {
        0
    }
    fn msi_x(&self) -> bool {
        false
    }

    fn config_read(&self, offset: u32, size: u32) -> super::Result<u32>;
    fn config_write(&self, offset: u32, size: u32, word: u32) -> super::Result<()>;
    fn capability_read(&self, index: i32, offset: u32, size: u32) -> super::Result<u32>;

    fn access_bar(&self, index: usize) -> super::Result<Handle>;
    fn access_irq(&self, index: u64) -> super::Result<Handle>;
    fn access_expansion_rom(&self) -> super::Result<Handle> {
        Err(super::Error::DeviceError)
    }
    fn access_vbt(&self) -> super::Result<(u32, Handle)> {
        Err(super::Error::IllegalArguments)
    }
    fn install_msi(&self, index: u32) -> super::Result<Handle> {
        let _ = index;
        Err(super::Error::IllegalArguments)
    }

    fn enable_busmaster(&self) -> super::Result<()>;
    fn enable_irq(&self) -> super::Result<()>;
    fn enable_msi(&self) -> super::Result<()> {
        Err(super::Error::IllegalArguments)
    }
    async fn set_power_state(&self, _state: PowerState) -> super::Result<()> {
        Err(super::Error::IllegalArguments)
    }
    /// Attaches the device to its IOMMU domain, or to the passthrough domain.
    async fn enable_dma(&self, _passthrough: bool) -> super::Result<()> {
        Err(super::Error::DeviceError)
    }
    fn get_dma_space(&self) -> super::Result<(bool, Handle)> {
        Ok((false, hel::create_dma_space(None, &[])?))
    }
    /// Whether DMA by the device snoops the CPU caches.
    fn dma_coherent(&self) -> super::Result<bool>;
    /// `usable_on_panic` is the driver's promise to leave the device as the kernel set it up.
    async fn claim_device(&self, _usable_on_panic: bool) -> super::Result<()> {
        Ok(())
    }

    /// The framebuffer that the device scans out, if the kernel handed one over.
    fn fb_info(&self) -> super::Result<FbInfo> {
        Err(super::Error::IllegalArguments)
    }
    fn access_fb_memory(&self) -> super::Result<Handle> {
        Err(super::Error::IllegalArguments)
    }
}

/// A framebuffer that is not attributed to a PCI device (or any other bus device).
#[async_trait(?Send)]
pub trait Framebuffer {
    fn fb_info(&self) -> FbInfo;
    fn access_fb_memory(&self) -> super::Result<Handle>;
    async fn claim_device(&self, usable_on_panic: bool) -> super::Result<()>;
}

fn encode_io_type(t: IoType) -> bindings::IoType {
    match t {
        IoType::None => bindings::IoType::NoBar,
        IoType::Port => bindings::IoType::Port,
        IoType::Memory => bindings::IoType::Memory,
    }
}

fn build_pci_info<D: PciDevice>(device: &D) -> bindings::SvrResponse {
    let mut resp = bindings::SvrResponse::default();
    resp.set_error(Errors::Success);

    if device.num_msis() > 0 {
        resp.set_num_msis(device.num_msis());
        resp.set_msi_x(device.msi_x() as u8);
    }

    let caps = device
        .capabilities()
        .into_iter()
        .map(|cap| {
            let mut msg = bindings::PciCapability::default();
            msg.set_type(cap.type_);
            msg.set_offset(cap.offset);
            msg.set_length(cap.length);
            msg
        })
        .collect();
    resp.set_capabilities(caps);

    let bars = device
        .bars()
        .iter()
        .map(|bar| {
            let mut msg = bindings::PciBar::default();
            msg.set_io_type(encode_io_type(bar.io_type));
            msg.set_host_type(encode_io_type(bar.host_type));
            if bar.host_type != IoType::None {
                msg.set_address(bar.address);
                msg.set_length(bar.length);
                msg.set_offset(bar.offset);
            }
            msg
        })
        .collect();
    resp.set_bars(bars);

    let (rom_addr, rom_len) = device.expansion_rom();
    let mut rom = bindings::PciExpansionRom::default();
    rom.set_address(rom_addr);
    rom.set_length(rom_len);
    resp.set_expansion_rom(rom);

    resp
}

async fn send_response<M: Message>(lane: &Handle, resp: &M) -> hel::Result<()> {
    let (head, tail) = bragi::head_tail_to_bytes(resp).expect("failed to encode hw response");
    let (head, tail) = submit_async(lane, (SendBuffer::new(&head), SendBuffer::new(&tail))).await?;
    head?;
    tail?;
    Ok(())
}

async fn send_response_with_push<M: Message>(
    lane: &Handle,
    resp: &M,
    push: &Handle,
    rights: u32,
) -> hel::Result<()> {
    let (head, tail) = bragi::head_tail_to_bytes(resp).expect("failed to encode hw response");
    let (head, tail, push) = submit_async(
        lane,
        (
            SendBuffer::new(&head),
            SendBuffer::new(&tail),
            PushDescriptor::new(push, rights),
        ),
    )
    .await?;
    (head?, tail?, push?);
    Ok(())
}

fn result_code(result: super::Result<()>) -> Errors {
    match result {
        Ok(()) => Errors::Success,
        Err(err) => encode_hw_error(&err),
    }
}

fn error_response(error: Errors) -> bindings::SvrResponse {
    let mut resp = bindings::SvrResponse::default();
    resp.set_error(error);
    resp
}

async fn send_fb_info(lane: &Handle, info: super::Result<FbInfo>) -> hel::Result<()> {
    let info = match info {
        Ok(info) => info,
        Err(err) => return send_response(lane, &error_response(encode_hw_error(&err))).await,
    };
    let mut resp = bindings::SvrResponse::default();
    resp.set_error(Errors::Success);
    resp.set_fb_pitch(info.pitch);
    resp.set_fb_width(info.width);
    resp.set_fb_height(info.height);
    resp.set_fb_bpp(info.bpp);
    resp.set_fb_type(info.fb_type);
    send_response(lane, &resp).await
}

async fn send_fb_memory(lane: &Handle, memory: super::Result<Handle>) -> hel::Result<()> {
    match memory {
        Ok(handle) => {
            send_response_with_push(
                lane,
                &error_response(Errors::Success),
                &handle,
                hel_sys::kHelRightRead
                    | hel_sys::kHelRightWrite
                    | hel_sys::kHelRightAssign
                    | hel_sys::kHelRightProvision
                    | hel_sys::kHelRightPin,
            )
            .await
        }
        Err(err) => send_response(lane, &error_response(encode_hw_error(&err))).await,
    }
}

async fn handle_one<D: PciDevice>(lane: &Handle, request: &[u8], device: &D) -> hel::Result<()> {
    let preamble = match bragi::preamble_from_bytes(request) {
        Ok(p) => p,
        Err(_) => return Ok(()),
    };
    let id = preamble.id();

    match id {
        bindings::GetPciInfoRequest::MESSAGE_ID => {
            let resp = build_pci_info(device);
            send_response(lane, &resp).await?;
        }
        bindings::AccessBarRequest::MESSAGE_ID => {
            let req: bindings::AccessBarRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            match device.access_bar(req.index() as usize) {
                Ok(handle) => {
                    send_response_with_push(
                        lane,
                        &error_response(Errors::Success),
                        &handle,
                        hel_sys::kHelRightRead
                            | hel_sys::kHelRightWrite
                            | hel_sys::kHelRightAssign
                            | hel_sys::kHelRightProvision
                            | hel_sys::kHelRightPin,
                    )
                    .await?
                }
                Err(err) => send_response(lane, &error_response(encode_hw_error(&err))).await?,
            }
        }
        bindings::AccessIrqRequest::MESSAGE_ID => {
            let req: bindings::AccessIrqRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            match device.access_irq(req.index()) {
                Ok(handle) => {
                    send_response_with_push(
                        lane,
                        &error_response(Errors::Success),
                        &handle,
                        hel_sys::kHelRightWait | hel_sys::kHelRightSignal,
                    )
                    .await?
                }
                Err(err) => send_response(lane, &error_response(encode_hw_error(&err))).await?,
            }
        }
        bindings::AccessExpansionRomRequest::MESSAGE_ID => match device.access_expansion_rom() {
            Ok(handle) => {
                send_response_with_push(
                    lane,
                    &error_response(Errors::Success),
                    &handle,
                    hel_sys::kHelRightRead
                        | hel_sys::kHelRightAssign
                        | hel_sys::kHelRightProvision
                        | hel_sys::kHelRightPin,
                )
                .await?
            }
            Err(err) => send_response(lane, &error_response(encode_hw_error(&err))).await?,
        },
        bindings::GetVbtRequest::MESSAGE_ID => match device.access_vbt() {
            Ok((size, handle)) => {
                let mut resp = bindings::SvrResponse::default();
                resp.set_error(Errors::Success);
                resp.set_vbt_size(size);
                send_response_with_push(
                    lane,
                    &resp,
                    &handle,
                    hel_sys::kHelRightRead
                        | hel_sys::kHelRightAssign
                        | hel_sys::kHelRightProvision
                        | hel_sys::kHelRightPin,
                )
                .await?
            }
            Err(err) => send_response(lane, &error_response(encode_hw_error(&err))).await?,
        },
        bindings::LoadPciSpaceRequest::MESSAGE_ID => {
            let req: bindings::LoadPciSpaceRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            let mut resp = bindings::SvrResponse::default();
            match device.config_read(req.offset(), req.size()) {
                Ok(word) => {
                    resp.set_error(Errors::Success);
                    resp.set_word(word);
                }
                Err(err) => resp.set_error(encode_hw_error(&err)),
            }
            send_response(lane, &resp).await?;
        }
        bindings::StorePciSpaceRequest::MESSAGE_ID => {
            let req: bindings::StorePciSpaceRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            let result = device.config_write(req.offset(), req.size(), req.word());
            send_response(lane, &error_response(result_code(result))).await?;
        }
        bindings::LoadPciCapabilityRequest::MESSAGE_ID => {
            let req: bindings::LoadPciCapabilityRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            let mut resp = bindings::SvrResponse::default();
            match device.capability_read(req.index(), req.offset(), req.size()) {
                Ok(word) => {
                    resp.set_error(Errors::Success);
                    resp.set_word(word);
                }
                Err(err) => resp.set_error(encode_hw_error(&err)),
            }
            send_response(lane, &resp).await?;
        }
        bindings::EnableBusmasterRequest::MESSAGE_ID => {
            let result = device.enable_busmaster();
            send_response(lane, &error_response(result_code(result))).await?;
        }
        bindings::EnableBusIrqRequest::MESSAGE_ID => {
            send_response(lane, &error_response(result_code(device.enable_irq()))).await?;
        }
        bindings::InstallMsiRequest::MESSAGE_ID => {
            let req: bindings::InstallMsiRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            match device.install_msi(req.index()) {
                Ok(handle) => {
                    send_response_with_push(
                        lane,
                        &error_response(Errors::Success),
                        &handle,
                        hel_sys::kHelRightWait | hel_sys::kHelRightSignal,
                    )
                    .await?
                }
                Err(err) => send_response(lane, &error_response(encode_hw_error(&err))).await?,
            }
        }
        bindings::EnableMsiRequest::MESSAGE_ID => {
            send_response(lane, &error_response(result_code(device.enable_msi()))).await?;
        }
        bindings::SetPowerStateRequest::MESSAGE_ID => {
            let req: bindings::SetPowerStateRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            let result = device.set_power_state(req.state().into()).await;
            send_response(lane, &error_response(result_code(result))).await?;
        }
        bindings::EnableDmaRequest::MESSAGE_ID => {
            let req: bindings::EnableDmaRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            let result = device.enable_dma(req.passthrough() != 0).await;
            send_response(lane, &error_response(result_code(result))).await?;
        }
        bindings::GetDmaSpaceRequest::MESSAGE_ID => {
            let mut resp = bindings::GetDmaSpaceResponse::default();
            let result = device.dma_coherent().and_then(|dma_coherent| {
                let (iommu_active, space) = device.get_dma_space()?;
                Ok((iommu_active, space, dma_coherent))
            });
            match result {
                Ok((iommu_active, space, dma_coherent)) => {
                    resp.set_error(Errors::Success);
                    resp.set_iommu_active(iommu_active as i8);
                    resp.set_dma_coherent(dma_coherent as i8);
                    let head = bragi::head_to_bytes(&resp).expect("failed to encode hw response");
                    let (head, push) = submit_async(
                        lane,
                        (
                            SendBuffer::new(&head),
                            PushDescriptor::new(
                                &space,
                                hel_sys::kHelRightGrant | hel_sys::kHelRightProvision,
                            ),
                        ),
                    )
                    .await?;
                    (head?, push?);
                }
                Err(err) => {
                    resp.set_error(encode_hw_error(&err));
                    let head = bragi::head_to_bytes(&resp).expect("failed to encode hw response");
                    submit_async(lane, SendBuffer::new(&head)).await??;
                }
            }
        }
        bindings::ClaimDeviceRequest::MESSAGE_ID => {
            let req: bindings::ClaimDeviceRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            let result = device.claim_device(req.usable_on_panic() != 0).await;
            send_response(lane, &error_response(result_code(result))).await?;
        }
        bindings::GetFbInfoRequest::MESSAGE_ID => {
            send_fb_info(lane, device.fb_info()).await?;
        }
        bindings::AccessFbMemoryRequest::MESSAGE_ID => {
            send_fb_memory(lane, device.access_fb_memory()).await?;
        }
        _ => send_response(lane, &error_response(Errors::DeviceError)).await?,
    }

    Ok(())
}

async fn handle_one_fb<D: Framebuffer>(lane: &Handle, request: &[u8], fb: &D) -> hel::Result<()> {
    let preamble = match bragi::preamble_from_bytes(request) {
        Ok(p) => p,
        Err(_) => return Ok(()),
    };

    match preamble.id() {
        bindings::ClaimDeviceRequest::MESSAGE_ID => {
            let req: bindings::ClaimDeviceRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            let result = fb.claim_device(req.usable_on_panic() != 0).await;
            send_response(lane, &error_response(result_code(result))).await?;
        }
        bindings::GetFbInfoRequest::MESSAGE_ID => {
            send_fb_info(lane, Ok(fb.fb_info())).await?;
        }
        bindings::AccessFbMemoryRequest::MESSAGE_ID => {
            send_fb_memory(lane, fb.access_fb_memory()).await?;
        }
        _ => send_response(lane, &error_response(Errors::DeviceError)).await?,
    }

    Ok(())
}

pub async fn serve_framebuffer<D: Framebuffer + 'static>(lane: Handle, fb: Arc<D>) {
    serve_requests(lane, async |conversation: &Handle, request: &[u8]| {
        handle_one_fb(conversation, request, fb.as_ref()).await
    })
    .await
}

async fn serve_requests(lane: Handle, handler: impl AsyncFn(&Handle, &[u8]) -> hel::Result<()>) {
    loop {
        let (conversation, request) = match submit_async(&lane, Accept::new(ReceiveInline)).await {
            Ok((conversation, request)) => (conversation, request),
            Err(_) => break,
        };

        let conversation = match conversation {
            Ok(Some(conversation)) => conversation,
            _ => break,
        };

        let request = match request {
            Ok(request) => request,
            Err(_) => continue,
        };

        if handler(&conversation, &request).await.is_err() {
            continue;
        }
    }
}

pub async fn serve_pci_device<D: PciDevice + 'static>(lane: Handle, device: Arc<D>) {
    serve_requests(lane, async |conversation: &Handle, request: &[u8]| {
        handle_one(conversation, request, device.as_ref()).await
    })
    .await
}

/// The IO ports and IRQs that an ACPI object's _CRS describes.
#[derive(Debug, Default)]
pub struct AcpiResources {
    pub io_ports: Vec<u16>,
    pub fixed_io_ports: Vec<u16>,
    pub irqs: Vec<u32>,
}

pub trait AcpiObject {
    /// Returns the resources of the object's _CRS, or None if evaluation fails.
    fn resources(&self) -> impl Future<Output = Option<AcpiResources>>;
    /// Returns an IO-space handle covering the ports of the index-th port resource of _CRS.
    fn access_ports(&self, index: usize) -> impl Future<Output = super::Result<Handle>>;
    /// Returns the IRQ object for the index-th interrupt of _CRS.
    fn access_irq(&self, index: usize) -> impl Future<Output = super::Result<&Handle>>;
}

async fn handle_one_acpi<D: AcpiObject>(
    lane: &Handle,
    request: &[u8],
    object: &D,
) -> hel::Result<()> {
    let preamble = match bragi::preamble_from_bytes(request) {
        Ok(p) => p,
        Err(_) => return Ok(()),
    };

    match preamble.id() {
        bindings::AcpiGetResourcesRequest::MESSAGE_ID => {
            let mut resp = bindings::AcpiGetResourcesReply::default();
            match object.resources().await {
                Some(resources) => {
                    resp.set_error(Errors::Success);
                    resp.set_io_ports(resources.io_ports);
                    resp.set_fixed_io_ports(resources.fixed_io_ports);
                    resp.set_irqs(resources.irqs);
                }
                None => resp.set_error(Errors::DeviceError),
            }
            send_response(lane, &resp).await?;
        }
        bindings::AccessBarRequest::MESSAGE_ID => {
            let req: bindings::AccessBarRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            let index = usize::try_from(req.index()).map_err(|_| hel::Error::IllegalArgs)?;
            match object.access_ports(index).await {
                Ok(handle) => {
                    send_response_with_push(
                        lane,
                        &error_response(Errors::Success),
                        &handle,
                        hel_sys::kHelRightRead
                            | hel_sys::kHelRightWrite
                            | hel_sys::kHelRightAssign
                            | hel_sys::kHelRightProvision
                            | hel_sys::kHelRightPin,
                    )
                    .await?
                }
                Err(err) => send_response(lane, &error_response(encode_hw_error(&err))).await?,
            }
        }
        bindings::AccessIrqRequest::MESSAGE_ID => {
            let req: bindings::AccessIrqRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            let index = usize::try_from(req.index()).map_err(|_| hel::Error::IllegalArgs)?;
            match object.access_irq(index).await {
                Ok(handle) => {
                    send_response_with_push(
                        lane,
                        &error_response(Errors::Success),
                        handle,
                        hel_sys::kHelRightWait | hel_sys::kHelRightSignal,
                    )
                    .await?
                }
                Err(err) => send_response(lane, &error_response(encode_hw_error(&err))).await?,
            }
        }
        _ => send_response(lane, &error_response(Errors::DeviceError)).await?,
    }

    Ok(())
}

pub async fn serve_acpi_object<D: AcpiObject + 'static>(lane: Handle, object: Arc<D>) {
    serve_requests(lane, async |conversation: &Handle, request: &[u8]| {
        handle_one_acpi(conversation, request, object.as_ref()).await
    })
    .await
}

/// The state of a battery.
/// The units are the ones of the hw protocol: µV, µA, µAh and µWh.
#[derive(Debug, Clone, Copy, Default)]
pub struct BatteryState {
    pub charging: bool,
    pub current_now: Option<u64>,
    pub power_now: Option<u64>,
    pub energy_now: Option<u64>,
    pub energy_full: Option<u64>,
    pub energy_full_design: Option<u64>,
    pub voltage_now: Option<u64>,
    pub voltage_min_design: Option<u64>,
}

pub trait Battery {
    fn state(&self, block_until_ready: bool) -> impl std::future::Future<Output = BatteryState>;
}

async fn handle_one_battery<B: Battery>(
    lane: &Handle,
    request: &[u8],
    battery: &B,
) -> hel::Result<()> {
    let preamble = match bragi::preamble_from_bytes(request) {
        Ok(p) => p,
        Err(_) => return Ok(()),
    };

    match preamble.id() {
        bindings::BatteryStateRequest::MESSAGE_ID => {
            let req: bindings::BatteryStateRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            let state = battery.state(req.block_until_ready() != 0).await;

            let mut resp = bindings::BatteryStateReply::default();
            resp.set_error(Errors::Success);
            resp.set_charging(state.charging.into());
            // Fields that the battery does not report are left out of the reply.
            if let Some(current_now) = state.current_now {
                resp.set_current_now(current_now);
            }
            if let Some(power_now) = state.power_now {
                resp.set_power_now(power_now);
            }
            if let Some(energy_now) = state.energy_now {
                resp.set_energy_now(energy_now);
            }
            if let Some(energy_full) = state.energy_full {
                resp.set_energy_full(energy_full);
            }
            if let Some(energy_full_design) = state.energy_full_design {
                resp.set_energy_full_design(energy_full_design);
            }
            if let Some(voltage_now) = state.voltage_now {
                resp.set_voltage_now(voltage_now);
            }
            if let Some(voltage_min_design) = state.voltage_min_design {
                resp.set_voltage_min_design(voltage_min_design);
            }
            send_response(lane, &resp).await?;
        }
        _ => send_response(lane, &error_response(Errors::DeviceError)).await?,
    }

    Ok(())
}

pub async fn serve_battery<B: Battery + 'static>(lane: Handle, battery: Arc<B>) {
    serve_requests(lane, async |conversation: &Handle, request: &[u8]| {
        handle_one_battery(conversation, request, battery.as_ref()).await
    })
    .await
}

// RebootRequest carries the command of reboot(2).
const RB_AUTOBOOT: i64 = 0x01234567;
const RB_POWER_OFF: i64 = 0x4321fedc;

/// What a RebootRequest asks the platform to do.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RebootCommand {
    PowerOff,
    Restart,
}

pub trait PmInterface {
    /// Powers off or restarts the system; only returns if that failed.
    fn reboot(&self, command: RebootCommand) -> impl Future<Output = super::Error>;
}

async fn handle_one_pm<P: PmInterface>(lane: &Handle, request: &[u8], pm: &P) -> hel::Result<()> {
    let preamble = match bragi::preamble_from_bytes(request) {
        Ok(p) => p,
        Err(_) => return Ok(()),
    };

    match preamble.id() {
        bindings::RebootRequest::MESSAGE_ID => {
            let req: bindings::RebootRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            let command = match req.cmd() {
                RB_POWER_OFF => RebootCommand::PowerOff,
                RB_AUTOBOOT => RebootCommand::Restart,
                _ => {
                    return send_response(lane, &error_response(Errors::IllegalArguments)).await;
                }
            };
            let err = pm.reboot(command).await;
            send_response(lane, &error_response(encode_hw_error(&err))).await?;
        }
        _ => send_response(lane, &error_response(Errors::DeviceError)).await?,
    }

    Ok(())
}

pub async fn serve_pm_interface<P: PmInterface + 'static>(lane: Handle, pm: Arc<P>) {
    serve_requests(lane, async |conversation: &Handle, request: &[u8]| {
        handle_one_pm(conversation, request, pm.as_ref()).await
    })
    .await
}

/// A register range of a device tree node's reg property.
#[derive(Debug, Clone, Copy, Default)]
pub struct DtRegisterDescriptor {
    pub address: u64,
    pub length: u64,
    pub offset: u32,
}

pub trait DtNode {
    fn regs(&self) -> Vec<DtRegisterDescriptor>;
    fn num_irqs(&self) -> u32;
    fn path(&self) -> String;
    fn property(&self, name: &str) -> Option<Vec<u8>>;
    fn properties(&self) -> Vec<(String, Vec<u8>)>;

    /// Returns a memory view of the index-th register range.
    fn access_register(&self, index: usize) -> super::Result<Handle>;
    /// Returns the IRQ object for the index-th interrupt of the node.
    fn install_irq(&self, index: usize) -> super::Result<&Handle>;
    /// Configures all interrupts of the node.
    fn enable_irqs(&self) -> super::Result<()>;
}

async fn handle_one_dt<D: DtNode>(lane: &Handle, request: &[u8], node: &D) -> hel::Result<()> {
    let preamble = match bragi::preamble_from_bytes(request) {
        Ok(p) => p,
        Err(_) => return Ok(()),
    };

    match preamble.id() {
        bindings::GetDtInfoRequest::MESSAGE_ID => {
            let mut resp = bindings::SvrResponse::default();
            resp.set_error(Errors::Success);
            resp.set_num_dt_irqs(node.num_irqs());
            let regs = node
                .regs()
                .iter()
                .map(|reg| {
                    let mut msg = bindings::DtRegister::default();
                    msg.set_address(reg.address);
                    msg.set_length(reg.length);
                    msg.set_offset(reg.offset);
                    msg
                })
                .collect();
            resp.set_dt_regs(regs);
            send_response(lane, &resp).await?;
        }
        bindings::AccessDtRegisterRequest::MESSAGE_ID => {
            let req: bindings::AccessDtRegisterRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            match node.access_register(req.index() as usize) {
                Ok(handle) => {
                    send_response_with_push(
                        lane,
                        &error_response(Errors::Success),
                        &handle,
                        hel_sys::kHelRightRead
                            | hel_sys::kHelRightWrite
                            | hel_sys::kHelRightAssign
                            | hel_sys::kHelRightProvision
                            | hel_sys::kHelRightPin,
                    )
                    .await?
                }
                Err(err) => send_response(lane, &error_response(encode_hw_error(&err))).await?,
            }
        }
        bindings::InstallDtIrqRequest::MESSAGE_ID => {
            let req: bindings::InstallDtIrqRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            match node.install_irq(req.index() as usize) {
                Ok(handle) => {
                    send_response_with_push(
                        lane,
                        &error_response(Errors::Success),
                        handle,
                        hel_sys::kHelRightWait | hel_sys::kHelRightSignal,
                    )
                    .await?
                }
                Err(err) => send_response(lane, &error_response(encode_hw_error(&err))).await?,
            }
        }
        bindings::EnableBusIrqRequest::MESSAGE_ID => {
            send_response(lane, &error_response(result_code(node.enable_irqs()))).await?;
        }
        bindings::GetDtPropertyRequest::MESSAGE_ID => {
            let req: bindings::GetDtPropertyRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            let mut resp = bindings::GetDtPropertyResponse::default();
            match node.property(req.name()) {
                Some(data) => {
                    resp.set_error(Errors::Success);
                    resp.set_data(data);
                }
                None => resp.set_error(Errors::PropertyNotFound),
            }
            send_response(lane, &resp).await?;
        }
        bindings::GetDtPropertiesRequest::MESSAGE_ID => {
            let mut resp = bindings::GetDtPropertiesResponse::default();
            resp.set_error(Errors::Success);
            let properties = node
                .properties()
                .into_iter()
                .map(|(name, data)| {
                    let mut msg = bindings::DtProperty::default();
                    msg.set_name(name);
                    msg.set_data(data);
                    msg
                })
                .collect();
            resp.set_properties(properties);
            send_response(lane, &resp).await?;
        }
        bindings::GetDtPathRequest::MESSAGE_ID => {
            let mut resp = bindings::GetDtPathResponse::default();
            resp.set_error(Errors::Success);
            resp.set_path(node.path());
            send_response(lane, &resp).await?;
        }
        _ => send_response(lane, &error_response(Errors::DeviceError)).await?,
    }

    Ok(())
}

pub async fn serve_dt_node<D: DtNode + 'static>(lane: Handle, node: Arc<D>) {
    serve_requests(lane, async |conversation: &Handle, request: &[u8]| {
        handle_one_dt(conversation, request, node.as_ref()).await
    })
    .await
}

pub trait AcpiTables {
    /// Returns the index-th installed table, or OutOfBounds past the last one.
    fn table(&self, index: usize) -> super::Result<super::AcpiTable>;
}

async fn handle_one_acpi_tables<D: AcpiTables>(
    lane: &Handle,
    request: &[u8],
    tables: &D,
) -> hel::Result<()> {
    let preamble = match bragi::preamble_from_bytes(request) {
        Ok(p) => p,
        Err(_) => return Ok(()),
    };

    match preamble.id() {
        bindings::GetAcpiTableRequest::MESSAGE_ID => {
            let req: bindings::GetAcpiTableRequest =
                bragi::head_from_bytes(request).map_err(|_| hel::Error::IllegalArgs)?;
            let mut resp = bindings::GetAcpiTableResponse::default();
            let table = usize::try_from(req.index())
                .map_err(|_| super::Error::OutOfBounds)
                .and_then(|index| tables.table(index));
            match table {
                Ok(table) => {
                    resp.set_error(Errors::Success);
                    resp.set_dynamic(table.dynamic as i8);
                    resp.set_data(table.data);
                }
                Err(err) => resp.set_error(encode_hw_error(&err)),
            }
            send_response(lane, &resp).await?;
        }
        _ => send_response(lane, &error_response(Errors::DeviceError)).await?,
    }

    Ok(())
}

pub async fn serve_acpi_tables<D: AcpiTables + 'static>(lane: Handle, tables: Arc<D>) {
    serve_requests(lane, async |conversation: &Handle, request: &[u8]| {
        handle_one_acpi_tables(conversation, request, tables.as_ref()).await
    })
    .await
}
