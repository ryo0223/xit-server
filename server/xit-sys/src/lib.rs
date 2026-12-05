//! Hand-written Rust bindings for the frozen C ABI in `src/ffi/xit_ffi.h`.
//!
//! The ABI is version 10 (EPG adds the guide-event drain and the service's
//! audio PID): the twelve pre-FIX4 entry points, FIX4's three scan
//! entry points, FIX5's six target/service entry points, ENRICH's service
//! record fields and LATCHFIX/LATCHFIX2's per-programme decodability report, an
//! opaque context pointer and integer or pointer arguments only. There are no structs on the boundary and no callbacks from C into Rust,
//! so the declarations are written by hand (no bindgen) and every `unsafe` block
//! lives in this crate.
//!
//! # Ownership and threading
//!
//! [`XitCtx`] owns one `xit_ctx *` and closes it exactly once, in [`Drop`]. The
//! C ABI documents the context as not thread-safe: one owner thread must perform
//! command and stream lifecycle calls. Consequently `XitCtx` is deliberately not
//! `Send` or `Sync`; a server actor opens and uses it on its own thread.
//!
//! # Errors
//!
//! Every fallible wrapper returns [`Error`] with the ABI's negative status and a
//! copy of `xit_last_error` taken immediately after the failing call. The text
//! is copied at the call site because the C pointer is only valid until the next
//! call on the context.
//!
//! # Policies deliberately absent
//!
//! The bindings expose the ABI's read semantics as they are: data, timeout and
//! cancellation. They encode no fail-closed, single-consumer or fan-out policy;
//! those belong to the server above the ABI (`BRIEF-STEP2-M2.md` amendment A2.3).

use std::ffi::{CStr, CString};
use std::fmt;
use std::marker::PhantomData;
use std::os::raw::{c_char, c_int, c_void};
use std::ptr::NonNull;

pub mod signal;
pub mod status;

pub use status::{Error, Status};

/// `XIT_FFI_VERSION` from `src/ffi/xit_ffi.h`.
pub const ABI_VERSION: u32 = 13;

/// `XIT_FFI_SCAN_CHANNELS` from `src/ffi/xit_ffi.h`: terrestrial channels
/// 13..52, 40 channels.
pub const SCAN_CHANNELS: u32 = 40;

/// `XIT_FFI_SCAN_NONE`: the "not read / not applicable" scan sentinel.
pub const SCAN_NONE: u32 = u32::MAX;

/// [FIX5] `XIT_FFI_SCAN_TARGET_*`: the three scan targets.
pub const SCAN_TARGET_TERRESTRIAL: u32 = 0;
pub const SCAN_TARGET_BS: u32 = 1;
pub const SCAN_TARGET_CS: u32 = 2;
pub const SCAN_TARGET_COUNT: u32 = 3;
/// [FIX5] The satellite plan sizes.
pub const SCAN_BS_COUNT: u32 = 12;
pub const SCAN_CS_COUNT: u32 = 12;
/// [FIX5] `XIT_FFI_SCAN_MAX_SERVICES` and the per-string bounds.
pub const SCAN_MAX_SERVICES: usize = 96;
pub const SCAN_SERVICE_NAME_MAX: usize = 64;
pub const SCAN_PROVIDER_NAME_MAX: usize = 64;
pub const SCAN_TITLE_MAX: usize = 96;
/// [ENRICH2] The present event's short and long description bounds.
pub const SCAN_DESC_MAX: usize = 512;
pub const SCAN_DESC_LONG_MAX: usize = 1536;

/// [EPG] The guide-event ring and text bounds (`xit_ffi.h`).
include!(concat!(env!("OUT_DIR"), "/ffi_consts.rs"));
pub const GUIDE_TITLE_MAX: usize = 96;
pub const GUIDE_DESC_MAX: usize = 256;
pub const GUIDE_DESC_LONG_MAX: usize = 512;

/// [FIX5]/[ENRICH] One service record, exactly the ABI's
/// `struct xit_ffi_service` (plain integers and fixed char arrays; no
/// pointers).
#[repr(C)]
#[derive(Clone, Copy)]
pub struct ServiceRecord {
    pub service_id: u16,
    pub service_name: [u8; SCAN_SERVICE_NAME_MAX],
    pub provider_name: [u8; SCAN_PROVIDER_NAME_MAX],
    pub now_title: [u8; SCAN_TITLE_MAX],
    /// [ENRICH] The service's PMT PID and main video PID, 0 when unknown.
    pub pmt_pid: u16,
    pub video_pid: u16,
    /// [EPG] The first audio elementary PID, 0 when unknown; the recorder's
    /// PID filter uses it.
    pub audio_pid: u16,
    /// [ENRICH] The present event's start (Unix epoch seconds) and duration
    /// (seconds); 0/0 when no EIT present event was captured.
    pub start_time: u32,
    pub duration: u32,
    pub have_now: u8,
    /// [ENRICH2] The present event's short_event_descriptor text and the
    /// extended_event_descriptor item text, NUL-terminated UTF-8.
    pub now_desc: [u8; SCAN_DESC_MAX],
    pub now_desc_long: [u8; SCAN_DESC_LONG_MAX],
    /// [GHOSTDEDUP] The service's HOME transport identity: the SDT section's
    /// transport_stream_id / original_network_id. `on_this_ts` is 1 when the
    /// service belongs to the captured transponder (SDT actual, or the PAT
    /// when the device framing hid the table id); 0 means this is an SDT-other
    /// mention that must be keyed by `home_tsid`, not by the visited frequency.
    /// `home_known` is 0 when the vendor's opaque prefix hid the header.
    pub home_tsid: u16,
    pub original_network_id: u16,
    pub on_this_ts: u8,
    pub home_known: u8,
}

/// [ENRICH2] The C static assert pins 2298 bytes; the Rust mirror must agree.
const _: () = assert!(std::mem::size_of::<ServiceRecord>() == 2296);
const _: () = assert!(std::mem::offset_of!(ServiceRecord, home_tsid) == 2290);
const _: () = assert!(std::mem::offset_of!(ServiceRecord, original_network_id) == 2292);
const _: () = assert!(std::mem::offset_of!(ServiceRecord, on_this_ts) == 2294);
const _: () = assert!(std::mem::offset_of!(ServiceRecord, home_known) == 2295);

impl ServiceRecord {
    pub fn empty() -> Self {
        Self {
            service_id: 0,
            service_name: [0; SCAN_SERVICE_NAME_MAX],
            provider_name: [0; SCAN_PROVIDER_NAME_MAX],
            now_title: [0; SCAN_TITLE_MAX],
            pmt_pid: 0,
            video_pid: 0,
            audio_pid: 0,
            start_time: 0,
            duration: 0,
            have_now: 0,
            now_desc: [0; SCAN_DESC_MAX],
            now_desc_long: [0; SCAN_DESC_LONG_MAX],
            home_tsid: 0,
            original_network_id: 0,
            on_this_ts: 0,
            home_known: 0,
        }
    }

    /// [GHOSTDEDUP] The home TSID when the capture could recover it.
    pub fn home_tsid(&self) -> Option<u16> {
        (self.home_tsid != 0).then_some(self.home_tsid)
    }

    /// [GHOSTDEDUP] The original_network_id when the capture could recover it.
    pub fn original_network_id(&self) -> Option<u16> {
        (self.original_network_id != 0).then_some(self.original_network_id)
    }

    /// The NUL-terminated text of a fixed ABI string field.
    fn field(bytes: &[u8]) -> String {
        let end = bytes
            .iter()
            .position(|byte| *byte == 0)
            .unwrap_or(bytes.len());
        String::from_utf8_lossy(&bytes[..end]).into_owned()
    }

    pub fn name(&self) -> String {
        Self::field(&self.service_name)
    }

    pub fn provider(&self) -> String {
        Self::field(&self.provider_name)
    }

    pub fn title(&self) -> String {
        Self::field(&self.now_title)
    }

    /// [ENRICH2] The present event's short description.
    pub fn desc(&self) -> String {
        Self::field(&self.now_desc)
    }

    /// [ENRICH2] The present event's best-effort long description.
    pub fn desc_long(&self) -> String {
        Self::field(&self.now_desc_long)
    }

    /// [ENRICH] The present event, when the record carried one.
    pub fn now_event(&self) -> Option<(u64, u64)> {
        if self.have_now == 0 || self.start_time == 0 {
            return None;
        }
        Some((
            self.start_time as u64,
            self.start_time as u64 + self.duration as u64,
        ))
    }
}

/// [EPG] One EIT schedule event, exactly `struct xit_ffi_guide_event`.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct GuideEventRecord {
    pub service_id: u16,
    pub event_id: u16,
    /// [GUIDE-SI-KEY] The EIT schedule section's SI identity.
    pub onid: u16,
    pub tsid: u16,
    pub start_time: u32,
    pub duration: u32,
    pub genre: u8,
    pub genre_user: u8,
    /// [GUIDE-VERSION] The EIT section's 5-bit version_number and table id.
    pub version: u8,
    pub table_id: u8,
    pub seq: u32,
    pub title: [u8; GUIDE_TITLE_MAX],
    pub desc: [u8; GUIDE_DESC_MAX],
    pub desc_long: [u8; GUIDE_DESC_LONG_MAX],
}

const _: () = assert!(std::mem::size_of::<GuideEventRecord>() == 888);
const _: () = assert!(std::mem::offset_of!(GuideEventRecord, onid) == 4);
const _: () = assert!(std::mem::offset_of!(GuideEventRecord, tsid) == 6);
const _: () = assert!(std::mem::offset_of!(GuideEventRecord, start_time) == 8);
const _: () = assert!(std::mem::offset_of!(GuideEventRecord, version) == 18);
const _: () = assert!(std::mem::offset_of!(GuideEventRecord, table_id) == 19);
const _: () = assert!(std::mem::offset_of!(GuideEventRecord, seq) == 20);
const _: () = assert!(std::mem::offset_of!(GuideEventRecord, title) == 24);

impl GuideEventRecord {
    pub fn empty() -> Self {
        Self {
            service_id: 0,
            event_id: 0,
            onid: 0,
            tsid: 0,
            start_time: 0,
            duration: 0,
            genre: 0,
            genre_user: 0,
            version: 0,
            table_id: 0,
            seq: 0,
            title: [0; GUIDE_TITLE_MAX],
            desc: [0; GUIDE_DESC_MAX],
            desc_long: [0; GUIDE_DESC_LONG_MAX],
        }
    }

    fn field(bytes: &[u8]) -> String {
        let end = bytes
            .iter()
            .position(|byte| *byte == 0)
            .unwrap_or(bytes.len());
        String::from_utf8_lossy(&bytes[..end]).into_owned()
    }

    pub fn title(&self) -> String {
        Self::field(&self.title)
    }

    pub fn desc(&self) -> String {
        Self::field(&self.desc)
    }

    pub fn desc_long(&self) -> String {
        Self::field(&self.desc_long)
    }

    /// The end of the event window in Unix seconds.
    pub fn end_time(&self) -> u64 {
        self.start_time as u64 + self.duration as u64
    }
}

/// [EPG] One guide drain: the events a capture or a live poll produced.
pub struct GuideCapture {
    pub events: Vec<GuideEventRecord>,
    /// Every event the collector saw (>= events.len() when the ring recycled).
    pub seen: u32,
    /// The highest sequence copied (live drain cursor).
    pub last_seq: u32,
}

/// [FIX5] One plan entry as the ABI reports it.
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct PlanEntry {
    pub target: u32,
    pub channel: u32,
    pub freq_hz: u64,
    pub wire_field: u32,
    /// The ABI label ("ch13" / "BS-01" / "CS-2"), copied to a String.
    pub label: String,
}

/// [FIX5] The services a capture/live query returned.
pub struct Services {
    pub count: u32,
    pub tsid: Option<u16>,
    pub records: Vec<ServiceRecord>,
}

/// `XIT_FFI_MAX_LIVE_PROGRAMS` from `src/ffi/xit_ffi.h`.
pub const MAX_LIVE_PROGRAMS: usize = 8;

/// [LATCHFIX] One live PAT programme with both elementary PIDs
/// (`xit_live_programs`). `audio_pid` is what the HLS encoder's second map
/// needs; the service record only carries the video PID.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub struct LiveProgramRecord {
    pub program_number: u16,
    pub pmt_pid: u16,
    pub video_pid: u16,
    pub audio_pid: u16,
}

const _: () = assert!(std::mem::size_of::<LiveProgramRecord>() == 8);

/// [FIX5] One capture's result: the services plus the wall clock it took.
pub struct Capture {
    pub services: Services,
    pub elapsed_ms: u32,
}

/// `XIT_FFI_SCAN_LOCK_*` values.
pub const SCAN_LOCK_NO_SIGNAL: u32 = 0;
/// `XIT_FFI_SCAN_LOCK_LOCKED`.
pub const SCAN_LOCK_LOCKED: u32 = 1;
/// `XIT_FFI_SCAN_LOCK_ERROR`.
pub const SCAN_LOCK_ERROR: u32 = 2;

/// `XIT_FFI_SCAN_STEP_*` values.
pub const SCAN_STEP_NONE: u32 = 0;
/// `XIT_FFI_SCAN_STEP_TUNE`.
pub const SCAN_STEP_TUNE: u32 = 1;
/// `XIT_FFI_SCAN_STEP_ACQUIRE`.
pub const SCAN_STEP_ACQUIRE: u32 = 2;
/// `XIT_FFI_SCAN_STEP_STATUS_BLOCK`.
pub const SCAN_STEP_STATUS_BLOCK: u32 = 3;

/// Number of bytes in the error buffer handed to `xit_open`.
const ERR_CAP: usize = 256;

/// The ISDB band selector passed to [`XitCtx::tune`].
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
#[repr(i32)]
pub enum Band {
    /// ISDB-T, terrestrial (`xit_tune` band 0).
    Terrestrial = 0,
    /// ISDB-S, satellite (`xit_tune` band 1).
    Satellite = 1,
}

impl Band {
    /// The integer the C ABI expects for this band.
    pub fn code(self) -> i32 {
        self as i32
    }
}

/// One terrestrial channel's scan result, as the ABI reports it.
///
/// `agc` and `acquire_ms` are `None` when the ABI sent `XIT_FFI_SCAN_NONE`: the
/// status block runs only after a lock, so a no-signal channel has no AGC, and
/// only a locked channel has an acquisition time. `error_step`, `error_status`
/// and `error_device_status` are meaningful only when `lock` is
/// [`SCAN_LOCK_ERROR`].
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct ScanChannel {
    /// [`SCAN_LOCK_NO_SIGNAL`], [`SCAN_LOCK_LOCKED`] or [`SCAN_LOCK_ERROR`].
    pub lock: u32,
    /// The raw AGC byte when the status block ran.
    pub agc: Option<u8>,
    /// The wall-clock acquisition time when the channel locked.
    pub acquire_ms: Option<u32>,
    /// [`SCAN_STEP_NONE`], [`SCAN_STEP_TUNE`], [`SCAN_STEP_ACQUIRE`] or
    /// [`SCAN_STEP_STATUS_BLOCK`].
    pub error_step: u32,
    /// The negative ABI status of the failing command.
    pub error_status: i32,
    /// The wire status byte when the failure was a device refusal.
    pub error_device_status: u32,
    /// [FIX8] The raw 3-byte 0x03c8 acquisition page of an ISDB-S entry (the
    /// last poll, locked or not). `None` for a terrestrial entry and for an
    /// entry whose acquisition never completed a poll.
    pub lock_page: Option<[u8; 3]>,
}

impl ScanChannel {
    /// True when the channel locked (0x03).
    pub fn is_locked(&self) -> bool {
        self.lock == SCAN_LOCK_LOCKED
    }

    /// True when one of the channel's commands failed.
    pub fn is_error(&self) -> bool {
        self.lock == SCAN_LOCK_ERROR
    }
}

/// Maps scan index 0..39 to the physical channel 13..52 and its centre in Hz.
///
/// This is a pure C function: no context and no device traffic. It exists so
/// the channel plan has one definition (the C one) rather than a second copy in
/// Rust.
pub fn scan_plan(index: u32) -> Result<(u32, u64), Error> {
    let mut channel = 0u32;
    let mut freq_hz = 0u64;
    // SAFETY: both pointers are writable locals and the ABI writes only through
    // them; it retains nothing.
    let rc = unsafe { ffi::xit_scan_plan(index, &mut channel, &mut freq_hz) };
    if rc == 0 {
        Ok((channel, freq_hz))
    } else {
        Err(Error::from_abi(rc, String::new()))
    }
}

/// [FIX5] The number of entries in a target's plan.
pub fn scan_target_plan_count(target: u32) -> Result<u32, Error> {
    let mut count = 0u32;
    let rc = unsafe { ffi::xit_scan_target_plan_count(target, &mut count) };
    if rc == 0 {
        Ok(count)
    } else {
        Err(Error::from_abi(rc, String::new()))
    }
}

/// [FIX5] Maps (target, index) to its plan entry.
pub fn scan_target_plan(target: u32, index: u32) -> Result<PlanEntry, Error> {
    let mut channel = 0u32;
    let mut freq_hz = 0u64;
    let mut wire_field = 0u32;
    let mut label = [0u8; 16];
    let rc = unsafe {
        ffi::xit_scan_target_plan(
            target,
            index,
            &mut channel,
            &mut freq_hz,
            &mut wire_field,
            label.as_mut_ptr() as *mut c_char,
            label.len(),
        )
    };
    if rc != 0 {
        return Err(Error::from_abi(rc, String::new()));
    }
    let end = label
        .iter()
        .position(|byte| *byte == 0)
        .unwrap_or(label.len());
    Ok(PlanEntry {
        target,
        channel,
        freq_hz,
        wire_field,
        label: String::from_utf8_lossy(&label[..end]).into_owned(),
    })
}

/// [GHOSTDEDUP] The transport_stream_id the curated satellite TSID table
/// assigns to plan entry (target, index). `None` for terrestrial entries and
/// for satellite entries the table does not know.
pub fn scan_plan_tsid(target: u32, index: u32) -> Option<u16> {
    let mut tsid = 0u32;
    let rc = unsafe { ffi::xit_scan_plan_tsid(target, index, &mut tsid) };
    (rc == 0 && tsid != 0).then_some(tsid as u16)
}

/// The counter set filled by `xit_stream_stats` (CCP-1).
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub struct StreamStats {
    /// Accepted stream buffers.
    pub buffers: u64,
    /// Forwarded TS bytes (always a multiple of 188).
    pub bytes: u64,
    /// Repaired sync markers.
    pub fixed: u64,
    /// Bad markers seen by the core.
    pub bad: u64,
    /// Bytes dropped by the C ring's drop-oldest policy.
    pub dropped: u64,
}

/// An owned `xit_ctx *`, closed exactly once when this value is dropped.
///
/// The wrapper is deliberately neither `Send` nor `Sync`: the C ABI requires a
/// single owner thread for command and stream lifecycle calls.
pub struct XitCtx {
    raw: NonNull<c_void>,
    // V-M2-2: `NonNull<c_void>` is `Send`/`Sync` (c_void is an ordinary
    // Send+Sync enum), which would silently void the single-owner-thread
    // contract this wrapper documents. A raw-pointer marker makes the
    // wrapper `!Send` and `!Sync`, so the type system enforces it.
    _not_send_sync: PhantomData<*mut c_void>,
}

impl XitCtx {
    /// Opens a device through `backend`.
    ///
    /// `backend` is `"fake"` or `"libusb"`. `path` is backend-specific: for the
    /// fake backend it is the fixture geometry `buffers=<n>,size=<bytes>,bps=<rate>`;
    /// for libusb, `None` selects VID:PID discovery. The ABI sends no command
    /// beyond enumeration/claim.
    ///
    /// # Errors
    ///
    /// Returns [`OpenError`] when the C ABI returns a NULL context. Its message
    /// is the text the ABI wrote into the caller's error buffer.
    pub fn open(backend: &str, path: Option<&str>) -> Result<Self, OpenError> {
        let backend_c = c_string(backend, "backend name")?;
        let path_c = path.map(|path| c_string(path, "device path")).transpose()?;
        let path_ptr = match path_c.as_ref() {
            Some(value) => value.as_ptr(),
            None => std::ptr::null(),
        };
        let mut err: [c_char; ERR_CAP] = [0; ERR_CAP];

        // SAFETY: both C strings outlive the call, `err` is a writable buffer of
        // `ERR_CAP` bytes, and the ABI retains no pointer after it returns.
        let raw =
            unsafe { ffi::xit_open(backend_c.as_ptr(), path_ptr, err.as_mut_ptr(), err.len()) };
        let raw = match NonNull::new(raw) {
            Some(raw) => raw,
            None => {
                let mut message = copy_c_buffer(&err);
                if message.is_empty() {
                    message.push_str("xit_open returned NULL without an error message");
                }
                return Err(OpenError::from_message(message));
            }
        };
        Ok(Self {
            raw,
            _not_send_sync: PhantomData,
        })
    }

    /// Runs the captured initialisation; `exact_replay` selects the captured
    /// sequence bytes instead of the re-framed sequence.
    pub fn init(&mut self, exact_replay: bool) -> Result<(), Error> {
        let exact = if exact_replay { 1 } else { 0 };
        let rc = unsafe { ffi::xit_init(self.as_ptr(), exact) };
        self.check(rc)
    }

    /// Selects the band and tunes to `freq_hz`.
    pub fn tune(&mut self, band: Band, freq_hz: u64) -> Result<(), Error> {
        let rc = unsafe { ffi::xit_tune(self.as_ptr(), band.code(), freq_hz) };
        self.check(rc)
    }

    /// Performs one lock poll and returns the lock state byte.
    pub fn lock(&mut self) -> Result<u8, Error> {
        let mut out = 0u8;
        let rc = unsafe { ffi::xit_lock(self.as_ptr(), &mut out) };
        if rc == 0 {
            Ok(out)
        } else {
            Err(self.take_error(rc))
        }
    }

    /// [FIX8] One lock poll plus the raw acquisition page.
    ///
    /// The state byte is the same semantic value [`XitCtx::lock`] returns. The
    /// page is `Some` for an ISDB-S tune (3 bytes) and `None` for ISDB-T, whose
    /// raw one-byte page is not needed by any caller and is not fabricated.
    pub fn lock_ex(&mut self) -> Result<(u8, Option<[u8; 3]>), Error> {
        let mut out = 0u8;
        let mut page = [0u8; 3];
        let mut page_len = 0u32;
        let rc = unsafe {
            ffi::xit_lock_page(self.as_ptr(), &mut out, page.as_mut_ptr(), &mut page_len)
        };
        if rc != 0 {
            return Err(self.take_error(rc));
        }
        let page = if page_len == 3 { Some(page) } else { None };
        Ok((out, page))
    }

    /// Starts the TS stream with the given URB chain geometry.
    pub fn stream_start(&mut self, urb_count: u32, urb_size: u32) -> Result<(), Error> {
        let rc = unsafe { ffi::xit_stream_start(self.as_ptr(), urb_count, urb_size) };
        self.check(rc)
    }

    /// Copies whole TS packets out of the C ring, blocking up to `timeout_ms`.
    ///
    /// `Ok(0)` is returned only when `buf` is empty. `Err` with
    /// [`Status::Cancelled`] is the normal end of a stopped stream;
    /// [`Status::Timeout`] means no packet arrived within the timeout.
    pub fn stream_read(&mut self, buf: &mut [u8], timeout_ms: u32) -> Result<usize, Error> {
        let rc =
            unsafe { ffi::xit_stream_read(self.as_ptr(), buf.as_mut_ptr(), buf.len(), timeout_ms) };
        if rc >= 0 {
            Ok(rc as usize)
        } else {
            Err(self.take_error(rc))
        }
    }

    /// Stops the stream and waits for quiescence.
    pub fn stream_stop(&mut self) -> Result<(), Error> {
        let rc = unsafe { ffi::xit_stream_stop(self.as_ptr()) };
        self.check(rc)
    }

    /// Prepares the open session for a scan (FIX4).
    ///
    /// Runs the captured session-open replay once if this device session has
    /// not run it yet, and refuses with [`Status::Busy`] while a stream is
    /// started or still draining. The caller's sequencing is explicit: stop the
    /// stream first; nothing is restarted afterwards.
    pub fn scan_begin(&mut self) -> Result<(), Error> {
        let rc = unsafe { ffi::xit_scan_begin(self.as_ptr()) };
        self.check(rc)
    }

    /// Runs ONE terrestrial channel on the session prepared by
    /// [`XitCtx::scan_begin`] (FIX4).
    ///
    /// A per-channel device error is `Ok(ScanChannel { lock: SCAN_LOCK_ERROR,
    /// .. })`, not an `Err`: the caller records the row and continues. An `Err`
    /// means the channel was not attempted (bad channel, no begin, or a stream
    /// active).
    pub fn scan_channel(&mut self, channel: u32) -> Result<ScanChannel, Error> {
        let mut lock = 0u32;
        let mut agc = SCAN_NONE;
        let mut acquire_ms = SCAN_NONE;
        let mut error_step = 0u32;
        let mut error_status = 0i32;
        let mut error_device_status = 0u32;
        let rc = unsafe {
            ffi::xit_scan_channel(
                self.as_ptr(),
                channel,
                &mut lock,
                &mut agc,
                &mut acquire_ms,
                &mut error_step,
                &mut error_status,
                &mut error_device_status,
            )
        };
        if rc != 0 {
            return Err(self.take_error(rc));
        }
        Ok(ScanChannel {
            lock,
            agc: (agc != SCAN_NONE).then_some(agc as u8),
            acquire_ms: (acquire_ms != SCAN_NONE).then_some(acquire_ms),
            error_step,
            error_status,
            error_device_status,
            lock_page: None,
        })
    }

    /// [FIX5] Prepares the open session for one scan target.
    pub fn scan_begin_target(&mut self, target: u32) -> Result<(), Error> {
        let rc = unsafe { ffi::xit_scan_begin_target(self.as_ptr(), target) };
        self.check(rc)
    }

    /// [FIX5] Runs ONE plan entry (target, index) on the prepared session.
    ///
    /// [FIX8] A satellite entry also reports the raw 3-byte acquisition page.
    pub fn scan_entry(&mut self, target: u32, index: u32) -> Result<ScanChannel, Error> {
        let mut lock = 0u32;
        let mut agc = SCAN_NONE;
        let mut acquire_ms = SCAN_NONE;
        let mut error_step = 0u32;
        let mut error_status = 0i32;
        let mut error_device_status = 0u32;
        let mut page = [0u8; 3];
        let mut page_len = 0u32;
        let rc = unsafe {
            ffi::xit_scan_entry_page(
                self.as_ptr(),
                target,
                index,
                &mut lock,
                &mut agc,
                &mut acquire_ms,
                &mut error_step,
                &mut error_status,
                &mut error_device_status,
                page.as_mut_ptr(),
                &mut page_len,
            )
        };
        if rc != 0 {
            return Err(self.take_error(rc));
        }
        Ok(ScanChannel {
            lock,
            agc: (agc != SCAN_NONE).then_some(agc as u8),
            acquire_ms: (acquire_ms != SCAN_NONE).then_some(acquire_ms),
            error_step,
            error_status,
            error_device_status,
            lock_page: (page_len == 3).then_some(page),
        })
    }

    /// [FIX5] Service discovery on the entry the last `scan_entry` locked.
    pub fn scan_capture(&mut self, cap: usize) -> Result<Capture, Error> {
        let mut records = vec![ServiceRecord::empty(); cap.clamp(1, SCAN_MAX_SERVICES)];
        let mut count = 0u32;
        let mut tsid = 0u32;
        let mut have_tsid = 0u32;
        let mut elapsed_ms = 0u32;
        let rc = unsafe {
            ffi::xit_scan_capture(
                self.as_ptr(),
                records.as_mut_ptr(),
                records.len() as u32,
                &mut count,
                &mut tsid,
                &mut have_tsid,
                &mut elapsed_ms,
            )
        };
        if rc != 0 {
            return Err(self.take_error(rc));
        }
        records.truncate(count as usize);
        Ok(Capture {
            services: Services {
                count,
                tsid: (have_tsid != 0).then_some(tsid as u16),
                records,
            },
            elapsed_ms,
        })
    }

    /// [EPG] Service discovery plus the schedule events the same dwell saw.
    /// `event_cap` is the ring size the caller is willing to carry (at most
    /// `GUIDE_MAX_EVENTS`); `seen` reports how many events the collector saw.
    pub fn scan_capture_guide(
        &mut self,
        cap: usize,
        event_cap: usize,
    ) -> Result<(Capture, GuideCapture), Error> {
        let mut records = vec![ServiceRecord::empty(); cap.clamp(1, SCAN_MAX_SERVICES)];
        let mut events = vec![GuideEventRecord::empty(); event_cap.clamp(1, GUIDE_MAX_EVENTS)];
        let mut count = 0u32;
        let mut tsid = 0u32;
        let mut have_tsid = 0u32;
        let mut elapsed_ms = 0u32;
        let mut event_count = 0u32;
        let mut event_seen = 0u32;
        let rc = unsafe {
            ffi::xit_scan_capture_guide(
                self.as_ptr(),
                records.as_mut_ptr(),
                records.len() as u32,
                &mut count,
                &mut tsid,
                &mut have_tsid,
                &mut elapsed_ms,
                events.as_mut_ptr(),
                events.len() as u32,
                &mut event_count,
                &mut event_seen,
            )
        };
        if rc != 0 {
            return Err(self.take_error(rc));
        }
        records.truncate(count as usize);
        events.truncate((event_count as usize).min(events.len()));
        Ok((
            Capture {
                services: Services {
                    count,
                    tsid: (have_tsid != 0).then_some(tsid as u16),
                    records,
                },
                elapsed_ms,
            },
            GuideCapture {
                events,
                seen: event_seen,
                last_seq: 0,
            },
        ))
    }

    /// [EPG] The live schedule drain of the running stream: events with
    /// `seq > since`, oldest first. `last_seq` is the caller's new cursor.
    pub fn live_guide(&mut self, since: u32, cap: usize) -> Result<GuideCapture, Error> {
        let mut events = vec![GuideEventRecord::empty(); cap.clamp(1, GUIDE_MAX_EVENTS)];
        let mut event_count = 0u32;
        let mut last_seq = since;
        let rc = unsafe {
            ffi::xit_live_guide(
                self.as_ptr(),
                since,
                events.as_mut_ptr(),
                events.len() as u32,
                &mut event_count,
                &mut last_seq,
            )
        };
        if rc != 0 {
            return Err(self.take_error(rc));
        }
        events.truncate((event_count as usize).min(events.len()));
        Ok(GuideCapture {
            events,
            seen: event_count,
            last_seq,
        })
    }

    /// [FIX5] The live EIT view of the running stream (zero tuner cost).
    pub fn live_services(&mut self, cap: usize) -> Result<Services, Error> {
        let mut records = vec![ServiceRecord::empty(); cap.clamp(1, SCAN_MAX_SERVICES)];
        let mut count = 0u32;
        let mut tsid = 0u32;
        let mut have_tsid = 0u32;
        let rc = unsafe {
            ffi::xit_live_services(
                self.as_ptr(),
                records.as_mut_ptr(),
                records.len() as u32,
                &mut count,
                &mut tsid,
                &mut have_tsid,
            )
        };
        if rc != 0 {
            return Err(self.take_error(rc));
        }
        records.truncate(count as usize);
        Ok(Services {
            count,
            tsid: (have_tsid != 0).then_some(tsid as u16),
            records,
        })
    }

    /// [LATCHFIX] The live PAT programme loop of the running stream, in PAT
    /// order, with each programme's first video and audio PID. It is the same
    /// zero-tuner-cost PSI collector as [`XitCtx::live_services`], which
    /// carries only the video PID in its service records.
    pub fn live_programs(&mut self, cap: usize) -> Result<Vec<LiveProgramRecord>, Error> {
        let mut records = vec![LiveProgramRecord::default(); cap];
        let mut count = 0u32;
        let rc = unsafe {
            ffi::xit_live_programs(
                self.as_ptr(),
                records.as_mut_ptr(),
                records.len() as u32,
                &mut count,
            )
        };
        if rc != 0 {
            return Err(self.take_error(rc));
        }
        records.truncate((count as usize).min(records.len()));
        Ok(records)
    }

    /// Reads the CCP-1 stream counters.
    pub fn stream_stats(&self) -> Result<StreamStats, Error> {
        let mut stats = StreamStats::default();
        let rc = unsafe {
            ffi::xit_stream_stats(
                self.as_ptr(),
                &mut stats.buffers,
                &mut stats.bytes,
                &mut stats.fixed,
                &mut stats.bad,
                &mut stats.dropped,
            )
        };
        if rc == 0 {
            Ok(stats)
        } else {
            Err(self.take_error(rc))
        }
    }

    /// Reads opaque card bytes. On entry `n` is the requested length; on success
    /// it is the returned length. No APDU/T=1 field is interpreted.
    pub fn card_read(&mut self, buf: &mut [u8], n: &mut usize) -> Result<(), Error> {
        let rc = unsafe { ffi::xit_card_read(self.as_ptr(), buf.as_mut_ptr(), buf.len(), n) };
        self.check(rc)
    }

    /// Writes opaque card bytes. No APDU/T=1 field is interpreted.
    pub fn card_write(&mut self, data: &[u8]) -> Result<(), Error> {
        let rc = unsafe { ffi::xit_card_write(self.as_ptr(), data.as_ptr(), data.len()) };
        self.check(rc)
    }

    /// Copies the ABI's current error text.
    ///
    /// The C pointer is only valid until the next call on this context, so this
    /// accessor copies it immediately. Every fallible method here already does
    /// that; this is for diagnostics.
    pub fn last_error(&self) -> String {
        self.last_error_text()
    }

    fn as_ptr(&self) -> *mut c_void {
        self.raw.as_ptr()
    }

    fn check(&self, code: c_int) -> Result<(), Error> {
        if code == 0 {
            Ok(())
        } else {
            Err(self.take_error(code))
        }
    }

    fn take_error(&self, code: c_int) -> Error {
        Error::from_abi(code, self.last_error_text())
    }

    fn last_error_text(&self) -> String {
        // SAFETY: the ABI never returns NULL and keeps the text alive until the
        // next call on this context; it is copied before that can happen.
        let raw = unsafe { ffi::xit_last_error(self.as_ptr()) };
        if raw.is_null() {
            return String::new();
        }
        // SAFETY: the pointer is NUL-terminated C text owned by the context.
        let text = unsafe { CStr::from_ptr(raw) };
        text.to_string_lossy().into_owned()
    }
}

impl Drop for XitCtx {
    fn drop(&mut self) {
        // SAFETY: `raw` came from `xit_open` and has not been closed; `XitCtx`
        // is not `Clone`, so this is the only call. `xit_close` allocates
        // nothing and is idempotent on NULL, so Drop cannot panic or allocate.
        unsafe { ffi::xit_close(self.raw.as_ptr()) };
    }
}

/// A failed `xit_open`: no context exists yet, so there is no ABI status.
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct OpenError {
    message: String,
}

impl OpenError {
    pub(crate) fn from_message(message: String) -> Self {
        Self { message }
    }

    /// The text the C ABI wrote into the error buffer (possibly empty).
    pub fn message(&self) -> &str {
        &self.message
    }
}

impl fmt::Display for OpenError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.message)
    }
}

impl std::error::Error for OpenError {}

/// Builds the error for a string that cannot cross the C boundary.
fn interior_nul_error(what: &str) -> OpenError {
    OpenError::from_message(format!("{what} contains an interior NUL byte"))
}

/// Builds a C string, rejecting an interior NUL instead of truncating silently.
fn c_string(value: &str, what: &str) -> Result<CString, OpenError> {
    CString::new(value).map_err(|_| interior_nul_error(what))
}

/// Copies the NUL-terminated text in a C-owned error buffer.
fn copy_c_buffer(buffer: &[c_char]) -> String {
    // SAFETY: the buffer is zero-initialised and the ABI promises a
    // NUL-terminated message inside it, so CStr stays within the slice.
    let text = unsafe { CStr::from_ptr(buffer.as_ptr()) };
    text.to_string_lossy().into_owned()
}

/// The raw ABI declarations. Private: callers use the safe wrappers above.
mod ffi {
    use super::{GuideEventRecord, LiveProgramRecord, ServiceRecord};
    use std::os::raw::{c_char, c_int, c_void};

    unsafe extern "C" {
        pub(crate) fn xit_open(
            backend: *const c_char,
            path: *const c_char,
            err: *mut c_char,
            err_cap: usize,
        ) -> *mut c_void;

        pub(crate) fn xit_close(ctx: *mut c_void);

        pub(crate) fn xit_init(ctx: *mut c_void, exact_replay: c_int) -> c_int;

        pub(crate) fn xit_tune(ctx: *mut c_void, band: c_int, freq_hz: u64) -> c_int;

        pub(crate) fn xit_lock(ctx: *mut c_void, out: *mut u8) -> c_int;

        pub(crate) fn xit_lock_page(
            ctx: *mut c_void,
            out: *mut u8,
            page: *mut u8,
            page_len: *mut u32,
        ) -> c_int;

        pub(crate) fn xit_stream_start(ctx: *mut c_void, urb_count: u32, urb_size: u32) -> c_int;

        pub(crate) fn xit_stream_read(
            ctx: *mut c_void,
            buf: *mut u8,
            cap: usize,
            timeout_ms: u32,
        ) -> i32;

        pub(crate) fn xit_stream_stop(ctx: *mut c_void) -> c_int;

        pub(crate) fn xit_stream_stats(
            ctx: *mut c_void,
            buffers: *mut u64,
            bytes: *mut u64,
            fixed: *mut u64,
            bad: *mut u64,
            dropped: *mut u64,
        ) -> c_int;

        pub(crate) fn xit_card_read(
            ctx: *mut c_void,
            buf: *mut u8,
            cap: usize,
            n: *mut usize,
        ) -> c_int;

        pub(crate) fn xit_card_write(ctx: *mut c_void, buf: *const u8, n: usize) -> c_int;

        pub(crate) fn xit_scan_plan(index: u32, channel: *mut u32, freq_hz: *mut u64) -> c_int;

        pub(crate) fn xit_scan_begin(ctx: *mut c_void) -> c_int;

        pub(crate) fn xit_scan_channel(
            ctx: *mut c_void,
            channel: u32,
            lock: *mut u32,
            agc: *mut u32,
            acquire_ms: *mut u32,
            error_step: *mut u32,
            error_status: *mut i32,
            error_device_status: *mut u32,
        ) -> c_int;

        pub(crate) fn xit_scan_target_plan_count(target: u32, count: *mut u32) -> c_int;

        pub(crate) fn xit_scan_target_plan(
            target: u32,
            index: u32,
            channel: *mut u32,
            freq_hz: *mut u64,
            wire_field: *mut u32,
            label: *mut c_char,
            label_cap: usize,
        ) -> c_int;

        pub(crate) fn xit_scan_plan_tsid(target: u32, index: u32, tsid: *mut u32) -> c_int;

        pub(crate) fn xit_scan_begin_target(ctx: *mut c_void, target: u32) -> c_int;

        #[allow(clippy::too_many_arguments)]
        pub(crate) fn xit_scan_entry_page(
            ctx: *mut c_void,
            target: u32,
            index: u32,
            lock: *mut u32,
            agc: *mut u32,
            acquire_ms: *mut u32,
            error_step: *mut u32,
            error_status: *mut i32,
            error_device_status: *mut u32,
            page: *mut u8,
            page_len: *mut u32,
        ) -> c_int;

        pub(crate) fn xit_scan_capture(
            ctx: *mut c_void,
            services: *mut ServiceRecord,
            cap: u32,
            count: *mut u32,
            tsid: *mut u32,
            have_tsid: *mut u32,
            elapsed_ms: *mut u32,
        ) -> c_int;

        #[allow(clippy::too_many_arguments)]
        pub(crate) fn xit_scan_capture_guide(
            ctx: *mut c_void,
            services: *mut ServiceRecord,
            cap: u32,
            count: *mut u32,
            tsid: *mut u32,
            have_tsid: *mut u32,
            elapsed_ms: *mut u32,
            events: *mut GuideEventRecord,
            event_cap: u32,
            event_count: *mut u32,
            event_seen: *mut u32,
        ) -> c_int;

        pub(crate) fn xit_live_guide(
            ctx: *mut c_void,
            since: u32,
            events: *mut GuideEventRecord,
            event_cap: u32,
            event_count: *mut u32,
            last_seq: *mut u32,
        ) -> c_int;

        pub(crate) fn xit_live_programs(
            ctx: *mut c_void,
            programs: *mut LiveProgramRecord,
            cap: u32,
            count: *mut u32,
        ) -> c_int;

        pub(crate) fn xit_live_services(
            ctx: *mut c_void,
            services: *mut ServiceRecord,
            cap: u32,
            count: *mut u32,
            tsid: *mut u32,
            have_tsid: *mut u32,
        ) -> c_int;

        pub(crate) fn xit_last_error(ctx: *mut c_void) -> *const c_char;
    }
}
