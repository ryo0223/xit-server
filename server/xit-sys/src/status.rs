//! The ABI's status codes and the binding-level error type.
//!
//! Every value mirrors `XIT_FFI_OK` / `XIT_FFI_ERR_*` in `src/ffi/xit_ffi.h`,
//! which is the sole source of truth for the boundary. The header's constants
//! are numerically identical to the core `xit_status` enum, but the bindings
//! read the ABI header, not a core header (`BRIEF-STEP2-M2.md` amendment A2.2).

use std::fmt;

/// A status returned by the C ABI.
///
/// This mirrors the sixteen `XIT_FFI_*` constants exactly. `Ok` is included so
/// the type can also describe a successful call; fallible wrappers use `Result`
/// instead of returning `Ok`.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
#[repr(i32)]
pub enum Status {
    /// `XIT_FFI_OK` (0).
    Ok = 0,
    /// `XIT_FFI_ERR_ARG` (-1).
    Arg = -1,
    /// `XIT_FFI_ERR_SPACE` (-2).
    NoSpace = -2,
    /// `XIT_FFI_ERR_IO` (-3).
    Io = -3,
    /// `XIT_FFI_ERR_TIMEOUT` (-4).
    Timeout = -4,
    /// `XIT_FFI_ERR_SHORT` (-5).
    ShortResponse = -5,
    /// `XIT_FFI_ERR_LENGTH` (-6).
    BadLength = -6,
    /// `XIT_FFI_ERR_CHECKSUM` (-7).
    BadChecksum = -7,
    /// `XIT_FFI_ERR_SEQ` (-8).
    BadSequence = -8,
    /// `XIT_FFI_ERR_STATUS` (-9).
    DeviceStatus = -9,
    /// `XIT_FFI_ERR_RANGE` (-10).
    OutOfRange = -10,
    /// `XIT_FFI_ERR_UNSUPPORTED` (-11).
    Unsupported = -11,
    /// `XIT_FFI_ERR_CANCELLED` (-12); a normal control path.
    Cancelled = -12,
    /// `XIT_FFI_ERR_DISCONNECTED` (-13).
    Disconnected = -13,
    /// `XIT_FFI_ERR_BUSY` (-14).
    Busy = -14,
    /// `XIT_FFI_ERR_NOMEM` (-15).
    NoMem = -15,
}

impl Status {
    /// Every status, in ABI order.
    pub const ALL: [Status; 16] = [
        Status::Ok,
        Status::Arg,
        Status::NoSpace,
        Status::Io,
        Status::Timeout,
        Status::ShortResponse,
        Status::BadLength,
        Status::BadChecksum,
        Status::BadSequence,
        Status::DeviceStatus,
        Status::OutOfRange,
        Status::Unsupported,
        Status::Cancelled,
        Status::Disconnected,
        Status::Busy,
        Status::NoMem,
    ];

    /// Maps an ABI integer to a status, or `None` if it is outside the ABI.
    pub fn from_code(code: i32) -> Option<Self> {
        match code {
            0 => Some(Status::Ok),
            -1 => Some(Status::Arg),
            -2 => Some(Status::NoSpace),
            -3 => Some(Status::Io),
            -4 => Some(Status::Timeout),
            -5 => Some(Status::ShortResponse),
            -6 => Some(Status::BadLength),
            -7 => Some(Status::BadChecksum),
            -8 => Some(Status::BadSequence),
            -9 => Some(Status::DeviceStatus),
            -10 => Some(Status::OutOfRange),
            -11 => Some(Status::Unsupported),
            -12 => Some(Status::Cancelled),
            -13 => Some(Status::Disconnected),
            -14 => Some(Status::Busy),
            -15 => Some(Status::NoMem),
            _ => None,
        }
    }

    /// The integer the ABI uses for this status.
    pub fn code(self) -> i32 {
        self as i32
    }

    /// A short stable name for logs and error messages.
    pub fn name(self) -> &'static str {
        match self {
            Status::Ok => "ok",
            Status::Arg => "arg",
            Status::NoSpace => "no_space",
            Status::Io => "io",
            Status::Timeout => "timeout",
            Status::ShortResponse => "short_response",
            Status::BadLength => "bad_length",
            Status::BadChecksum => "bad_checksum",
            Status::BadSequence => "bad_sequence",
            Status::DeviceStatus => "device_status",
            Status::OutOfRange => "out_of_range",
            Status::Unsupported => "unsupported",
            Status::Cancelled => "cancelled",
            Status::Disconnected => "disconnected",
            Status::Busy => "busy",
            Status::NoMem => "no_mem",
        }
    }

    /// The HTTP class from `PLAN-STEP2.md` section 4.5.
    ///
    /// This is a pure table, not server policy: `Cancelled` is 409 for a control
    /// call, while the stream writer treats it as a normal end of stream.
    pub fn http_status(self) -> u16 {
        match self {
            Status::Ok => 200,
            Status::Arg => 400,
            Status::NoSpace => 500,
            Status::Io => 503,
            Status::Timeout => 504,
            Status::ShortResponse => 502,
            Status::BadLength => 502,
            Status::BadChecksum => 502,
            Status::BadSequence => 502,
            Status::DeviceStatus => 502,
            Status::OutOfRange => 400,
            Status::Unsupported => 501,
            Status::Cancelled => 409,
            Status::Disconnected => 503,
            Status::Busy => 409,
            Status::NoMem => 500,
        }
    }

    /// The JSON `error` code from `PLAN-STEP2.md` section 4.5.
    pub fn http_error_code(self) -> &'static str {
        match self {
            Status::Ok => "ok",
            Status::Arg => "bad_request",
            Status::NoSpace => "no_space",
            Status::Io => "device_io",
            Status::Timeout => "device_timeout",
            Status::ShortResponse => "device_short",
            Status::BadLength => "device_bad_frame",
            Status::BadChecksum => "device_bad_frame",
            Status::BadSequence => "device_bad_frame",
            Status::DeviceStatus => "device_status",
            Status::OutOfRange => "out_of_range",
            Status::Unsupported => "unsupported",
            Status::Cancelled => "cancelled",
            Status::Disconnected => "disconnected",
            Status::Busy => "busy",
            Status::NoMem => "no_mem",
        }
    }
}

impl fmt::Display for Status {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.name())
    }
}

/// A failed ABI call: its negative status and the copied `xit_last_error` text.
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct Error {
    code: i32,
    status: Option<Status>,
    message: String,
}

impl Error {
    pub(crate) fn from_abi(code: i32, message: String) -> Self {
        Self {
            code,
            status: Status::from_code(code),
            message,
        }
    }

    /// The status integer exactly as the C ABI returned it.
    pub fn code(&self) -> i32 {
        self.code
    }

    /// The matching status, or `None` if the ABI returned an unmapped value.
    pub fn status(&self) -> Option<Status> {
        self.status
    }

    /// The copied `xit_last_error` text (possibly empty).
    pub fn message(&self) -> &str {
        &self.message
    }

    /// True when the ABI reported `XIT_FFI_ERR_CANCELLED`.
    ///
    /// Cancellation is a normal control path (`PLAN-STEP2.md` section 4.5), not
    /// a device failure.
    pub fn is_cancelled(&self) -> bool {
        self.status == Some(Status::Cancelled)
    }
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let name = match self.status {
            Some(status) => status.name(),
            None => "unknown",
        };
        if self.message.is_empty() {
            write!(f, "ABI status {} ({name})", self.code)
        } else {
            write!(f, "ABI status {} ({name}): {}", self.code, self.message)
        }
    }
}

impl std::error::Error for Error {}
