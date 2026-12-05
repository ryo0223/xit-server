//! Process-wide shutdown signals for the server.
//!
//! `std` has no signal API, so the only route to SIGINT/SIGTERM detection from a
//! `std`-only program is the C library's `signal(2)`. This module keeps that
//! route in one place and exposes two safe functions:
//!
//! * [`install`] installs one handler for SIGINT and SIGTERM, once; and
//! * [`shutdown_requested`] polls whether a shutdown signal has arrived.
//!
//! Every `unsafe` operation in the workspace's signal handling lives in this
//! file (`BRIEF-STEP2-M3.md` amendment A3.5). The handler is a single C-ABI
//! function defined below: it is never exported under a linker name, it is
//! never passed to the XIT ABI, and its whole body is one atomic store. The XIT
//! ABI still receives no function pointers from Rust.

use std::fmt;
use std::sync::atomic::{AtomicBool, Ordering};

/// True once SIGINT or SIGTERM has been received.
static SHUTDOWN: AtomicBool = AtomicBool::new(false);

/// Returns true once a shutdown signal has been received.
pub fn shutdown_requested() -> bool {
    SHUTDOWN.load(Ordering::SeqCst)
}

/// Why the signal handlers could not be installed.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct SignalError {
    signum: i32,
}

impl SignalError {
    #[cfg(not(unix))]
    fn unsupported() -> Self {
        Self { signum: 0 }
    }
}

impl fmt::Display for SignalError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        if self.signum == 0 {
            f.write_str("this platform has no SIGINT/SIGTERM hook")
        } else {
            write!(f, "signal({}) failed", self.signum)
        }
    }
}

impl std::error::Error for SignalError {}

/// Installs the SIGINT and SIGTERM handlers, once per process.
#[cfg(unix)]
pub fn install() -> Result<(), SignalError> {
    unix::install()
}

/// Installs the SIGINT and SIGTERM handlers, once per process.
#[cfg(not(unix))]
pub fn install() -> Result<(), SignalError> {
    Err(SignalError::unsupported())
}

#[cfg(unix)]
mod unix {
    use super::{SignalError, SHUTDOWN};
    use std::os::raw::c_int;
    use std::sync::atomic::Ordering;
    use std::sync::OnceLock;

    /// `SIGINT`, fixed by POSIX.
    const SIGINT: c_int = 2;
    /// `SIGTERM`, fixed by POSIX.
    const SIGTERM: c_int = 15;
    /// `SIG_ERR`, the error return of `signal(2)`, as a pointer-sized integer.
    const SIG_ERR: usize = usize::MAX;

    /// The result of the one installation attempt, so later calls agree.
    static INSTALLED: OnceLock<Result<(), SignalError>> = OnceLock::new();

    // `signal(2)` takes and returns a function pointer. Both sides of this
    // declaration use `usize` so the module never constructs a synthetic
    // function pointer: `SIG_DFL` and `SIG_IGN` are not function addresses, and
    // the handler address is passed as an integer. Size and calling convention
    // are identical on every Unix target this crate builds for.
    extern "C" {
        fn signal(signum: c_int, handler: usize) -> usize;
    }

    /// The workspace's single C-ABI function: one atomic store, nothing else.
    extern "C" fn handle_signal(_signum: c_int) {
        SHUTDOWN.store(true, Ordering::SeqCst);
    }

    /// Installs both handlers once; later calls return the first result.
    pub(super) fn install() -> Result<(), SignalError> {
        *INSTALLED.get_or_init(install_once)
    }

    fn install_once() -> Result<(), SignalError> {
        install_one(SIGINT)?;
        install_one(SIGTERM)
    }

    fn install_one(signum: c_int) -> Result<(), SignalError> {
        // SAFETY: `handle_signal` has the C `void (*)(int)` shape and its whole
        // body is one atomic store, which is async-signal-safe. The pointer is
        // not retained by this module and no Rust code runs inside the handler.
        let previous = unsafe { signal(signum, handle_signal as *const () as usize) };
        if previous == SIG_ERR {
            Err(SignalError { signum })
        } else {
            Ok(())
        }
    }
}
