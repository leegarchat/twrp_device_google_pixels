//! fox-hsinstall: high-speed OTA installer engine.
//!
//! Exit codes (contract with the recovery installer):
//!   0 = success (slot NOT switched here; caller does bootctl)
//!   1 = install FAILED, rollback of critical partitions done
//!   2 = not a full OTA -> caller must take the stock update_engine path
//!   3 = IMPOSSIBLE fit -> hard error, nothing was written
//!   4 = DEVICE MISMATCH (pre-device vs ro.product.device) -> hard error
//!   5 = helper missing (siw) -> caller takes stock path
//!   6 = broken invocation (usage) -> hard error, never a fallback
//!
//! Progress protocol (same pipe language the recovery installer parses):
//!   progress <frac> <secs> / set_progress <frac> / ui_print <text>

pub mod backup;
pub mod contig;
pub mod device;
pub mod factory;
pub mod ffbpk;
pub mod fzip;
pub mod live;
pub mod ota;
pub mod rebuild;
pub mod run;
pub mod weights;

use std::io::Write;

pub const EXIT_OK: i32 = 0;
pub const EXIT_FAIL: i32 = 1;
pub const EXIT_NOT_FULL: i32 = 2;
pub const EXIT_IMPOSSIBLE: i32 = 3;
pub const EXIT_DEVICE_MISMATCH: i32 = 4;
pub const EXIT_NO_HELPERS: i32 = 5;
pub const EXIT_USAGE: i32 = 6;

/// Line sink: status fd when given (--status-fd N, inherited pipe),
/// stdout otherwise. Mirrors the updater/recovery wire protocol.
/// Human-readable lines (ui_print/log) carry a [t=seconds] stamp so a
/// single recovery.log gives the whole install timeline; protocol lines
/// (progress/set_progress) stay bare for the parser.
pub struct Out {
    f: std::fs::File,
    t0: std::time::Instant,
}

impl Out {
    pub fn new(status_fd: Option<i32>) -> Self {
        // Never take ownership of the caller's fd: from_raw_fd would
        // close stdout (fd 1) on drop. Duplicate first; fall back to
        // the original only if dup fails.
        let raw_fd = status_fd.unwrap_or(1);
        let dup_fd = unsafe { libc::dup(raw_fd) };
        let f = unsafe {
            use std::os::unix::io::FromRawFd;
            std::fs::File::from_raw_fd(if dup_fd >= 0 { dup_fd } else { raw_fd })
        };
        Out {
            f,
            t0: std::time::Instant::now(),
        }
    }
    pub fn line(&mut self, s: &str) {
        let _ = writeln!(self.f, "{s}");
        let _ = self.f.flush();
    }
    fn stamp(&self) -> String {
        format!("[t={:>7.1}s]", self.t0.elapsed().as_secs_f32())
    }
    pub fn ui_print(&mut self, s: &str) {
        self.line(&format!("ui_print {s}"));
    }
    /// Diagnostics channel: relayed to the recovery log only, never to
    /// the GUI (the twinstall relay truncates any other multi-word line
    /// to its first token, so full-text diagnostics must use `log`).
    pub fn log(&mut self, s: &str) {
        let t = self.stamp();
        self.line(&format!("log {t} {s}"));
    }
    pub fn set_progress(&mut self, frac: f64) {
        self.line(&format!("set_progress {frac:.4}"));
    }
}
