use arch::{PioAccess, PioSpace, Register, bit_register, scalar_register};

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
        ID @ 1, 3: u8;
    }
}

bit_register! {
    pub FifoControl @ 2: u8 {
        ENABLE @ 0, 1: bool;
        TRIGGER_LEVEL @ 6, 2: u8;
    }
}

bit_register! {
    pub LineControl @ 3: u8 {
        DATA_BITS @ 0, 2: u8;
        TWO_STOP_BITS @ 2, 1: bool;
        PARITY @ 3, 3: u8;
        DLAB @ 7, 1: bool;
    }
}

bit_register! {
    pub LineStatus @ 5: u8 {
        DATA_READY @ 0, 1: bool;
        TX_READY @ 5, 1: bool;
    }
}

pub mod irq_id {
    pub const MODEM: u8 = 0;
    pub const TX_EMPTY: u8 = 1;
    pub const DATA_AVAILABLE: u8 = 2;
    pub const LINE_STATUS: u8 = 3;
    pub const CHAR_TIMEOUT: u8 = 6;
}

pub const TRIGGER_LEVEL_14: u8 = 3;
pub const DATA_BITS_8: u8 = 3;
pub const PARITY_NONE: u8 = 0;

pub struct Regs(PioSpace);

impl Regs {
    pub unsafe fn new(space: PioSpace) -> Regs {
        Regs(space)
    }

    pub fn load<R: Register<Bits: PioAccess>>(&self, reg: R) -> R::Repr {
        unsafe { self.0.load(reg) }
    }

    pub fn store<R: Register<Bits: PioAccess>>(&self, reg: R, value: R::Repr) {
        unsafe { self.0.store(reg, value) }
    }
}
