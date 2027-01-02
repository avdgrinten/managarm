mod regs;

use std::cell::RefCell;
use std::collections::VecDeque;
use std::sync::Arc;
use std::sync::atomic::{AtomicUsize, Ordering};

use anyhow::{Context, Result, bail};
use arch::{BitValue, IoMemSpace, PioSpace};
use async_trait::async_trait;
use event_listener::Event;
use hel::{Handle, Mapping, MappingFlags};
use managarm::fs::bindings as fs;
use managarm::fs::server::{Credentials, Error as FsError, File, serve_passthrough};
use managarm::hw;
use managarm::mbus::{self, EventType, Item};

use regs::{
    BaudHigh, BaudLow, Data, DataBits, FifoControl, IoWidth, IrqEnable, IrqId, IrqIdent,
    LineControl, LineStatus, Parity, Regs, StopBits, TriggerLevel,
};

// Size of the device's TX FIFO in bytes.
const TX_FIFO_SIZE: usize = 16;
const DEFAULT_CLOCK_HZ: u32 = 1_843_200;
const BAUD_RATE: u32 = 9600;
const BAUD_CLOCK_DIVIDER: u32 = 16;

static NEXT_INDEX: AtomicUsize = AtomicUsize::new(0);

enum Bus {
    Acpi,
    Dt,
}

#[derive(Default)]
struct State {
    rx: VecDeque<u8>,
    tx: VecDeque<u8>,
    tx_in_flight: bool,
    tx_queued: u64,
    tx_sent: u64,
}

struct Uart {
    regs: Regs,
    _io: Option<Handle>,
    _mapping: Option<Mapping<u8>>,
    state: RefCell<State>,
    rx_event: Event,
    tx_event: Event,
}

impl Uart {
    fn new(regs: Regs, io: Option<Handle>, mapping: Option<Mapping<u8>>, clock_hz: u32) -> Uart {
        let uart = Uart {
            regs,
            _io: io,
            _mapping: mapping,
            state: RefCell::new(State::default()),
            rx_event: Event::new(),
            tx_event: Event::new(),
        };
        uart.init(clock_hz);

        uart
    }

    fn init(&self, clock_hz: u32) {
        // Perform general initialization.
        self.regs.store(
            FifoControl,
            BitValue::zero()
                .with(FifoControl::ENABLE, true)
                .with(FifoControl::TRIGGER_LEVEL, TriggerLevel::Fourteen),
        );

        // Wait for the FIFO to become empty.
        while !self.regs.load(LineStatus).get(LineStatus::TX_READY) {
            // Busy spin for now.
            std::hint::spin_loop();
        }

        // Enable IRQs.
        self.regs.store(
            IrqEnable,
            BitValue::zero()
                .with(IrqEnable::DATA_AVAILABLE, true)
                .with(IrqEnable::TX_EMPTY, true)
                .with(IrqEnable::LINE_STATUS, true),
        );

        // Set the baud rate.
        let divisor = (clock_hz / (BAUD_CLOCK_DIVIDER * BAUD_RATE)).max(1);
        self.regs
            .store(LineControl, BitValue::zero().with(LineControl::DLAB, true));
        self.regs.store(BaudLow, divisor as u8);
        self.regs.store(BaudHigh, (divisor >> 8) as u8);
        self.regs.store(
            LineControl,
            BitValue::zero()
                .with(LineControl::DATA_BITS, DataBits::Eight)
                .with(LineControl::STOP_BITS, StopBits::One)
                .with(LineControl::PARITY, Parity::None)
                .with(LineControl::DLAB, false),
        );
    }

    fn flush_tx(&self, state: &mut State) {
        let chunk = state.tx.len().min(TX_FIFO_SIZE);
        for byte in state.tx.drain(..chunk) {
            self.regs.store(Data, byte);
        }
        state.tx_sent += chunk as u64;
        state.tx_in_flight = true;

        self.tx_event.notify(usize::MAX);
    }

    fn drain_irqs(&self) {
        // The 8250's status register always reports the reason for one IRQ at a time.
        // Drain IRQs until the IRQ status register does not report any IRQs anymore.
        loop {
            let ident = self.regs.load(IrqIdent);
            // Strangely, there is *no* pending IRQ from this device if the bit is *set*.
            if ident.get(IrqIdent::NOT_PENDING) {
                break;
            }

            match ident.get(IrqIdent::ID) {
                IrqId::LineStatus => println!("uart: Overrun, Parity, Framing or Break Error!"),
                IrqId::DataAvailable | IrqId::CharTimeout => {
                    let mut state = self.state.borrow_mut();
                    while self.regs.load(LineStatus).get(LineStatus::DATA_READY) {
                        state.rx.push_back(self.regs.load(Data));
                    }
                    self.rx_event.notify(usize::MAX);
                }
                IrqId::TxEmpty => {
                    let mut state = self.state.borrow_mut();
                    if state.tx_in_flight {
                        state.tx_in_flight = false;
                        if !state.tx.is_empty() {
                            self.flush_tx(&mut state);
                        }
                    }
                }
                IrqId::Modem => println!("uart: Modem detected!"),
                IrqId::Unknown(_) => {}
            }
        }
    }
}

#[async_trait(?Send)]
impl File for Uart {
    async fn seek_abs(&self, _offset: i64) -> Result<i64, FsError> {
        Err(FsError::SeekOnPipe)
    }

    async fn seek_rel(&self, _offset: i64) -> Result<i64, FsError> {
        Err(FsError::SeekOnPipe)
    }

    async fn seek_eof(&self, _offset: i64) -> Result<i64, FsError> {
        Err(FsError::SeekOnPipe)
    }

    async fn read(&self, _credentials: Credentials, buffer: &mut [u8]) -> Result<usize, FsError> {
        if buffer.is_empty() {
            return Ok(0);
        }

        loop {
            {
                let mut state = self.state.borrow_mut();
                if !state.rx.is_empty() {
                    let chunk = buffer.len().min(state.rx.len());
                    for (dst, byte) in buffer.iter_mut().zip(state.rx.drain(..chunk)) {
                        *dst = byte;
                    }
                    // We always complete the read here,
                    // even if we did not fill the entire buffer yet.
                    return Ok(chunk);
                }
            }
            self.rx_event.listen().await;
        }
    }

    async fn write(&self, _credentials: Credentials, buffer: &[u8]) -> Result<usize, FsError> {
        if buffer.is_empty() {
            return Ok(0);
        }

        let target = {
            let mut state = self.state.borrow_mut();
            state.tx.extend(buffer);
            state.tx_queued += buffer.len() as u64;
            if !state.tx_in_flight {
                self.flush_tx(&mut state);
            }
            state.tx_queued
        };

        // We only complete writes once we have written all bytes;
        // this avoids unnecessary round trips between the UART driver and the application.
        while self.state.borrow().tx_sent < target {
            self.tx_event.listen().await;
        }

        Ok(buffer.len())
    }
}

async fn handle_irqs(uart: Arc<Uart>, irq: Handle) -> Result<()> {
    let mut sequence = 0;
    loop {
        sequence = hel::await_event(&irq, sequence).await?;
        uart.drain_irqs();
        // The 8250's interrupt model is broken, for example:
        // * RX available IRQs are cleared by reading the RX data register,
        // * TX empty IRQs are cleared by writing to the TX data register.
        // Hence, if the UART reports no pending IRQ, it might have happened that
        // we cleared the TX empty IRQ by writing additional bytes (similar for RX).
        // To be safe, we always acknowledge IRQs here.
        hel::acknowledge_irq(&irq, hel_sys::kHelAckAcknowledge, sequence)?;
    }
}

async fn handle_device_request(lane: &Handle, uart: &Arc<Uart>) -> Result<bool> {
    let (accept, (head,)) =
        hel::submit_async(lane, hel::Accept::new((hel::ReceiveInline,))).await?;
    let conversation = match accept {
        Ok(Some(conversation)) => conversation,
        Ok(None) => bail!("accept did not yield a conversation lane"),
        Err(hel::Error::EndOfLane | hel::Error::LaneShutdown) => return Ok(false),
        Err(e) => return Err(e.into()),
    };
    let req: fs::CntRequest = bragi::head_from_bytes(&head?)?;

    match req.req_type() {
        fs::CntReqType::DevOpen => {
            let (local, remote) = hel::create_stream()?;
            let resp_head = bragi::head_to_bytes(&fs::SvrResponse::new(fs::Errors::Success))?;
            let (send_resp, push_lane) = hel::submit_async(
                &conversation,
                (
                    hel::SendBuffer::new(&resp_head),
                    hel::PushDescriptor::new(
                        &remote,
                        hel_sys::kHelRightInvoke | hel_sys::kHelRightManage,
                    ),
                ),
            )
            .await?;
            send_resp.and(push_lane)?;

            let file: Arc<dyn File> = uart.clone();
            hel::spawn(serve_passthrough(local, file));
        }
        req_type => {
            eprintln!("uart: Unexpected device request {req_type:?}");
            hel::submit_async(&conversation, hel::Dismiss).await??;
        }
    }

    Ok(true)
}

async fn serve_device(lane: Handle, uart: Arc<Uart>) {
    loop {
        match handle_device_request(&lane, &uart).await {
            Ok(true) => {}
            Ok(false) => return,
            Err(e) => eprintln!("uart: Error on device lane: {e:#}"),
        }
    }
}

async fn publish(uart: Arc<Uart>, parent: i64) -> Result<()> {
    let index = NEXT_INDEX.fetch_add(1, Ordering::Relaxed);
    // Create an mbus object for the UART.
    let mut properties = mbus::Properties::new();
    properties.insert("generic.devtype".into(), Item::String("char".into()));
    properties.insert("generic.devname".into(), Item::String("ttyS".into()));
    properties.insert(
        "drvcore.mbus-parent".into(),
        Item::String(parent.to_string()),
    );
    let entity = mbus::create_entity(&format!("uart{index}"), &properties).await?;

    loop {
        let (local, remote) = hel::create_stream()?;
        entity.serve_remote_lane(remote).await?;
        hel::spawn(serve_device(local, uart.clone()));
    }
}

async fn bind_acpi(device: &hw::Device) -> Result<(Uart, Handle)> {
    let resources = device.get_acpi_resources().await?;
    let base = resources
        .io_ports
        .first()
        .or(resources.fixed_io_ports.first())
        .copied()
        .context("device has no I/O ports")?;

    let io = device.access_bar(0).await?;
    hel::enable_io(&io)?;
    let irq = device.access_irq(0).await?;

    let regs = unsafe { Regs::pio(PioSpace::new(base)) };
    Ok((Uart::new(regs, Some(io), None, DEFAULT_CLOCK_HZ), irq))
}

async fn get_u32_prop(device: &hw::Device, name: &str) -> Result<Option<u32>> {
    let Some(data) = device.get_dt_property(name).await? else {
        return Ok(None);
    };

    // Decode the first cell as big endian
    let cell = data
        .first_chunk()
        .with_context(|| format!("malformed {name} property"))?;

    Ok(Some(u32::from_be_bytes(*cell)))
}

async fn bind_dt(device: &hw::Device) -> Result<(Uart, Handle)> {
    let info = device.get_dt_info().await?;
    let reg = *info.regs.first().context("node has no registers")?;
    let length = reg.length as usize;

    // Map whole pages because the registers may not be page aligned.
    let page_offset = reg.address as usize & (hel::PAGE_SIZE - 1);
    let span = (page_offset + length).next_multiple_of(hel::PAGE_SIZE);

    // If there's no shift field, assume that the devices uses packed u8 regs.
    let reg_shift = get_u32_prop(device, "reg-shift").await?.unwrap_or(0);
    let io_width = match get_u32_prop(device, "reg-io-width").await?.unwrap_or(1) {
        1 => IoWidth::Byte,
        4 => IoWidth::Dword,
        width => bail!("unsupported reg-io-width {width}"),
    };

    let clock_hz = get_u32_prop(device, "clock-frequency")
        .await?
        .unwrap_or(DEFAULT_CLOCK_HZ);

    let memory = device.access_dt_register(0).await?;
    let mapping = unsafe {
        Mapping::<u8>::new(
            &memory,
            None,
            0,
            span,
            MappingFlags::READ | MappingFlags::WRITE,
        )
    }?;
    let base = unsafe { mapping.as_ptr() }.context("registers are not mapped")?;
    let space = unsafe { IoMemSpace::new(base.as_ptr().add(page_offset), length) };

    let irq = device.install_dt_irq(0).await?;
    device.enable_bus_irq().await?;

    let regs = unsafe { Regs::mmio(space, reg_shift, io_width) };
    Ok((Uart::new(regs, None, Some(mapping), clock_hz), irq))
}

async fn bind_device(entity: mbus::Entity, entity_id: i64, bus: Bus) -> Result<()> {
    let device = hw::Device::new(entity.get_remote_lane().await?);
    let (uart, irq) = match bus {
        Bus::Acpi => bind_acpi(&device).await?,
        Bus::Dt => bind_dt(&device).await?,
    };
    let uart = Arc::new(uart);

    let irq_uart = uart.clone();
    hel::spawn(async move {
        if let Err(e) = handle_irqs(irq_uart, irq).await {
            eprintln!("uart: IRQ handling failed: {e:?}");
        }
    });

    publish(uart, entity_id).await
}

async fn run() -> Result<()> {
    let filter = mbus::Filter::Disjunction(&[
        #[cfg(target_arch = "x86_64")]
        mbus::Filter::Equals("acpi.hid", "PNP0501"),
        mbus::Filter::Equals("dt.compatible=ns16550a", ""),
    ]);

    let mut enumerator = mbus::Enumerator::new(filter);
    loop {
        let (_overflow, events) = enumerator.next_events().await?;
        for event in events {
            if event.event_type() != EventType::Created {
                continue;
            }
            let bus = if event.properties().contains_key("acpi.hid") {
                Bus::Acpi
            } else {
                Bus::Dt
            };
            let entity_id = event.entity_id();
            let entity = event.entity();
            hel::spawn(async move {
                if let Err(e) = bind_device(entity, entity_id, bus).await {
                    eprintln!("uart: Failed to bind device: {e:?}");
                }
            });
        }
    }
}

fn main() -> Result<()> {
    println!("uart: Starting driver");
    hel::block_on(run())?
}
