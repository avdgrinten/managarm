use arch::{BitConvertible, IoMemSpace, PioSpace, Register, bit_register, scalar_register};

scalar_register!(pub Data @ 0: u8);
scalar_register!(pub BaudLow @ 0: u8);
scalar_register!(pub BaudHigh @ 1: u8);

bit_register! {
    pub IrqEnable @ 1: u8 {
        DATA_AVAILABLE @ 0, 1: bool;
        TX_EMPTY @ 1, 1: bool;
        LINE_STATUS @ 2, 1: bool;
        MODEM @ 3, 1: bool;
    }
}

bit_register! {
    pub IrqIdent @ 2: u8 {
        NOT_PENDING @ 0, 1: bool;
        ID @ 1, 3: IrqId;
    }
}

bit_register! {
    pub FifoControl @ 2: u8 {
        ENABLE @ 0, 1: bool;
        TRIGGER_LEVEL @ 6, 2: TriggerLevel;
    }
}

bit_register! {
    pub LineControl @ 3: u8 {
        DATA_BITS @ 0, 2: DataBits;
        STOP_BITS @ 2, 1: StopBits;
        PARITY @ 3, 3: Parity;
        DLAB @ 7, 1: bool;
    }
}

bit_register! {
    pub LineStatus @ 5: u8 {
        DATA_READY @ 0, 1: bool;
        TX_READY @ 5, 1: bool;
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DataBits {
    Five = 0,
    Six = 1,
    Seven = 2,
    Eight = 3,
}

impl BitConvertible<u8> for DataBits {
    fn from_bits(bits: u8) -> Self {
        match bits {
            0 => DataBits::Five,
            1 => DataBits::Six,
            2 => DataBits::Seven,
            _ => DataBits::Eight,
        }
    }

    fn to_bits(self) -> u8 {
        self as u8
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum StopBits {
    One = 0,
    Two = 1,
}

impl BitConvertible<u8> for StopBits {
    fn from_bits(bits: u8) -> Self {
        match bits {
            0 => StopBits::One,
            _ => StopBits::Two,
        }
    }

    fn to_bits(self) -> u8 {
        self as u8
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Parity {
    None = 0,
    Odd = 1,
    Even = 3,
    Mark = 5,
    Space = 7,
}

impl BitConvertible<u8> for Parity {
    fn from_bits(bits: u8) -> Self {
        match bits {
            1 => Parity::Odd,
            3 => Parity::Even,
            5 => Parity::Mark,
            7 => Parity::Space,
            _ => Parity::None,
        }
    }

    fn to_bits(self) -> u8 {
        self as u8
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum TriggerLevel {
    One = 0,
    Four = 1,
    Eight = 2,
    Fourteen = 3,
}

impl BitConvertible<u8> for TriggerLevel {
    fn from_bits(bits: u8) -> Self {
        match bits {
            0 => TriggerLevel::One,
            1 => TriggerLevel::Four,
            2 => TriggerLevel::Eight,
            _ => TriggerLevel::Fourteen,
        }
    }

    fn to_bits(self) -> u8 {
        self as u8
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum IrqId {
    Modem,
    TxEmpty,
    DataAvailable,
    LineStatus,
    CharTimeout,
    Unknown(u8),
}

impl BitConvertible<u8> for IrqId {
    fn from_bits(bits: u8) -> Self {
        match bits {
            0 => IrqId::Modem,
            1 => IrqId::TxEmpty,
            2 => IrqId::DataAvailable,
            3 => IrqId::LineStatus,
            6 => IrqId::CharTimeout,
            other => IrqId::Unknown(other),
        }
    }

    fn to_bits(self) -> u8 {
        match self {
            IrqId::Modem => 0,
            IrqId::TxEmpty => 1,
            IrqId::DataAvailable => 2,
            IrqId::LineStatus => 3,
            IrqId::CharTimeout => 6,
            IrqId::Unknown(bits) => bits,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum IoWidth {
    Byte,
    Dword,
}

pub enum Regs {
    Pio(PioSpace),
    Mmio {
        space: IoMemSpace,
        reg_shift: u32,
        io_width: IoWidth,
    },
}

impl Regs {
    pub unsafe fn pio(space: PioSpace) -> Regs {
        Regs::Pio(space)
    }

    pub unsafe fn mmio(space: IoMemSpace, reg_shift: u32, io_width: IoWidth) -> Regs {
        Regs::Mmio {
            space,
            reg_shift,
            io_width,
        }
    }

    pub fn load<R: Register<Bits = u8>>(&self, reg: R) -> R::Repr {
        let bits = match self {
            Regs::Pio(space) => unsafe { space.scalar_load::<u8>(reg.offset()) },
            Regs::Mmio {
                space,
                reg_shift,
                io_width,
            } => {
                let offset = reg.offset() << reg_shift;
                match io_width {
                    IoWidth::Byte => unsafe { space.scalar_load::<u8>(offset) },
                    IoWidth::Dword => unsafe { space.scalar_load::<u32>(offset) as u8 },
                }
            }
        };

        R::Repr::from_bits(bits)
    }

    pub fn store<R: Register<Bits = u8>>(&self, reg: R, value: R::Repr) {
        let bits = value.to_bits();
        match self {
            Regs::Pio(space) => unsafe { space.scalar_store::<u8>(reg.offset(), bits) },
            Regs::Mmio {
                space,
                reg_shift,
                io_width,
            } => {
                let offset = reg.offset() << reg_shift;
                match io_width {
                    IoWidth::Byte => unsafe { space.scalar_store::<u8>(offset, bits) },
                    IoWidth::Dword => unsafe { space.scalar_store::<u32>(offset, u32::from(bits)) },
                }
            }
        }
    }
}
