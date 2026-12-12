use core::fmt::Write;

use hel_sys::{HelLogSeverity, helLog};

const BUFFER_SIZE: usize = 256;

pub struct Logger {
    severity: HelLogSeverity,
    buffer: [u8; BUFFER_SIZE],
    length: usize,
}

impl Logger {
    pub const fn new(severity: HelLogSeverity) -> Self {
        Self {
            severity,
            buffer: [0; BUFFER_SIZE],
            length: 0,
        }
    }

    fn flush(&mut self) {
        if self.length == 0 {
            return;
        }

        // SAFETY: `self.buffer.as_ptr()` points to exactly `self.length`
        // initialized bytes that are borrowed for the duration of the call.
        // `helLog` only reads from the buffer and does not keep the pointer
        // after it returns.
        unsafe { helLog(self.severity, self.buffer.as_ptr().cast(), self.length) };

        self.length = 0;
    }
}

impl Write for Logger {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        for &b in s.as_bytes() {
            if b == b'\n' {
                self.flush();
                continue;
            }
            if self.length == BUFFER_SIZE {
                self.flush();
            }
            self.buffer[self.length] = b;
            self.length += 1;
        }
        Ok(())
    }
}

#[macro_export]
macro_rules! hel_log {
    ($severity:expr, $($arg:tt)+) => {{
        use core::fmt::Write;
        let mut logger = $crate::log::Logger::new($severity);
        // The `Logger::write_str` implementation never fails.
        _ = writeln!(&mut logger, $($arg)+);
    }};
}

#[macro_export]
macro_rules! error {
    ($($arg:tt)+) => {{
        $crate::hel_log!(hel_sys::kHelLogSeverityError, $($arg)+);
    }}
}

#[macro_export]
macro_rules! warn {
    ($($arg:tt)+) => {{
        $crate::hel_log!(hel_sys::kHelLogSeverityWarning, $($arg)+);
    }}
}

#[macro_export]
macro_rules! info {
    ($($arg:tt)+) => {{
        $crate::hel_log!(hel_sys::kHelLogSeverityInfo, $($arg)+);
    }}
}

#[macro_export]
macro_rules! debug {
    ($($arg:tt)+) => {{
        $crate::hel_log!(hel_sys::kHelLogSeverityDebug, $($arg)+);
    }}
}
