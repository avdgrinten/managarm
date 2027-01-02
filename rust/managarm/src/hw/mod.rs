pub mod device;
pub mod error;
pub mod pci;
pub mod result;
pub mod server;

pub use device::{AcpiTable, BatteryState, Device, DtInfo, DtProperty, DtRegister};
pub use error::Error;
pub use result::Result;

bragi::include_binding!(mod bindings = "hw.rs");
