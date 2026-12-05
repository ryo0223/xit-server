//! The device actor: one thread that owns the `XitCtx`, executes jobs and,
//! while a stream runs, pumps it into the fan-out hub.
//!
//! `xit_ctx` is not thread-safe (`src/ffi/xit_ffi.h`), so exactly one thread
//! creates and uses it. Every other thread posts a job and waits for the reply
//! with the bounded wait from `PLAN-STEP2.md` section 4.6. State policy lives
//! here, in the actor, so no HTTP thread can race a check against a command.
//!
//! This is the only module in `xit-server` that calls `xit-sys`.
//!
//! # The pump (`BRIEF-STEP2-M4.md`, behaviour pins)
//!
//! While a stream runs, the owner's turn is: `stream_read` into a `read_chunk`
//! (192,512-byte) buffer with a 200 ms timeout, offer the bytes to the hub,
//! refresh the C ring's drop delta, then drain every queued job. A `Timeout`
//! from `stream_read` is the normal idle turn, not an error. `Cancelled` (or any
//! other read status) while the server still believes the stream runs means the
//! device side ended it, and the run closes with `stopped_reason =
//! "device_error"` (`BRIEF-STEP2-M4.md` amendment A4.3).
//!
//! ## One deliberate departure: no read while no client is attached
//!
//! With zero registered clients the owner does not call `stream_read`; it idles
//! on the job channel instead, and the C ring holds the run's newest bytes under
//! its approved drop-oldest policy. Two pinned facts force this. First, the only
//! buffer between the pump and the clients is the C ring: an always-reading pump
//! would hand the first client's bytes to nobody and discard them, yet gates S9
//! and S10 require the two finite fake geometries to deliver exactly 132,352 and
//! 131,036 bytes to a client that can only connect *after* `action=start`.
//! Second, the alternative -- a hub-side pre-roll -- would drop bytes with no
//! honest place to count them, because `stream.dropped_bytes` is defined as the C
//! ring's counter (A4.5). Holding the bytes in the ring keeps every counter exact
//! and every drop accounted. With one or more clients attached the loop is
//! exactly the pinned one.
//!
//! # The post-tune lock loop (`BRIEF-STEP2-M5.md` amendment A5.1, FIX2B)
//!
//! `status.lock` is no longer filled in only by `GET /api/lock`: after every
//! successful tune the tune job itself runs a bounded lock acquisition, so a
//! `/api/status` reader watches an acquisition climb while the tune job is
//! still running. FIX2B uses the vendor capture's acquisition composition: each
//! poll is the five-frame `xit_lock_poll_once` unit (`xit_lock`, the same unit
//! the runner's core helper issues), the first poll is immediate, the next ones
//! are 10 ms apart, the window is 3 s (300 polls at most), and the loop stops
//! only at `locked` (0x03). A transient `no_signal` (0x10) does not end it.
//! [FIX8] On an ISDB-S tune the same five-frame unit carries the vendor's
//! THREE-byte `0x03c8` read (`xit_lock_poll_sat_page`); `xit_lock_ex()` returns
//! the mapped state and the raw page, and `locked` is the vendor's live
//! signature (status 0x35 and level >= 0x70), not a single byte. The cadence,
//! window and stop rule are identical to the terrestrial loop.
//! FIX2's status-block-per-poll is gone: that 62-frame composition is the
//! vendor's post-lock measurement block, sent only after the first TS data and
//! then about once a second, not the acquisition unit. Each successful poll is
//! published at once through [`crate::state::Shared::record_lock`]; a poll that
//! returns a device error aborts the loop and is logged, but never turns the
//! tune into an error: the tune happened, and the lock outcome lives in the
//! status document exactly as an `acquiring` outcome does. The state machine is
//! [`poll_lock_until_settled`], which runs against closures so its budget,
//! stop conditions and error path are unit-testable without a device.
//!
//! After the acquisition, [`Owner::refresh_lock`] re-reads the status block
//! every [`LOCK_REFRESH_INTERVAL`] while the device is tuned and the cached lock
//! is live (`sync`/`locked`), so `/api/status` keeps tracking the demod instead
//! of freezing at the post-tune snapshot. A refresh updates the byte, the state
//! and the age but leaves the acquisition's `polls` count alone.
//!
//! # FIX2D: no device job shares the lane with a running stream
//!
//! The refresh is gated on `!is_streaming()`. The vendor's in-stream command
//! traffic is the 62-frame measurement block, which this server does not
//! implement; the refresh is the *acquisition* poll, so issuing it during a
//! stream was both the wrong composition and the one thing that could hold the
//! FFI owner (and therefore the URB pump) while the client was reading. With a
//! stream running the owner's longest device call is now one pump slice, so a
//! `StreamStop` queued behind it is served in well under a second, and
//! `xit_stream_stats` no longer waits on the pump at all (FIX2D publishes a
//! counter snapshot). The lock record's `age_ms` therefore stops advancing
//! while a stream runs and resumes when it ends; `bytes`, `packets`, `clients`
//! and the drop counters stay live because they come from the hub.

use crate::logging::Log;
use crate::recordings;
use crate::scan;
use crate::state::{Band, Shared};
use crate::stream::Hub;
use std::io::{Read, Write};
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{self, Receiver, RecvTimeoutError, Sender, SyncSender, TryRecvError};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};
use xit_sys::{Error as AbiError, Status, XitCtx};

/// The largest TS excerpt the refresh dwell keeps for one multiplex's stills.
/// 3 MiB is ~1.5 s at typical terrestrial rates, enough for a keyframe.
const THUMB_TS_BYTES: usize = 3 * 1024 * 1024;
/// The wall-clock budget of one refresh dwell's still capture.
/// Deliberately shorter than [`STREAM_TIMEOUT`], so a `StreamStop` posted
/// during the dwell is normally served inside its 5 s reply bound; the dwell
/// also aborts early when a stop is already pending.
const THUMB_GRAB_BUDGET: Duration = Duration::from_secs(4);
/// The live watcher's bounded excerpt: the same size as the refresh dwell,
/// tee'd off the live pump output (zero extra dwell).
const LIVE_THUMB_TS_BYTES: usize = 3 * 1024 * 1024;
/// [ENRICH] The live excerpt is handed to the background grabber once it has
/// this much; 2 MiB is ~1 s at the ch24 rate, enough for a keyframe.
const LIVE_THUMB_MIN_BYTES: usize = 2 * 1024 * 1024;

/// Bounded wait for the captured init replay (`PLAN-STEP2.md` section 4.6).
pub(crate) const INIT_TIMEOUT: Duration = Duration::from_secs(60);
/// Bounded wait for one tune command.
///
/// [INVESTIGATE] It is 20 s, not 10 s, because a tune that hits a transport
/// timeout performs one full recovery before its retry: the proven 5 s
/// post-reset settle plus two or three open+init cycles already exceed 10 s
/// (the 2026-11-13 05:33 bench took 11.4 s end-to-end). A bound shorter than
/// the recovery the actor actually runs guarantees a spurious 504 and an
/// abandoned reply. The actor still logs an abandoned reply if even this
/// bound expires, and the outcome remains in `/api/status`.
pub(crate) const TUNE_TIMEOUT: Duration = Duration::from_secs(20);
/// Bounded wait for one lock poll.
pub(crate) const LOCK_TIMEOUT: Duration = Duration::from_secs(5);
/// [FIX4] Bounded wait for the scan-start job. It may stop a running stream
/// (inside the 1 s stop target) and then run the captured session-open replay
/// (the FFI job's own 15 s backstop), so it is larger than the tune bound.
pub(crate) const SCAN_START_TIMEOUT: Duration = Duration::from_secs(20);

/// BRIEF-CCP19 B1: total boot attempts (the first one plus four retries).
const STARTUP_ATTEMPTS: u32 = 5;
/// [TRANSFORM-DEBUG2] Upper bound on the `spawn()` handshake: five open+init
/// attempts (each bounded by `INIT_TIMEOUT`) plus the backoffs, with margin.
/// It is a last-resort watchdog, not the normal path: the actor reports ready
/// as soon as the device is open and initialised, and the card session runs
/// afterwards. If this expires the listener is served anyway (degraded), so a
/// wedged device thread can never hold the HTTP port down silently.
const STARTUP_READY_TIMEOUT: Duration = Duration::from_secs(360);
/// BRIEF-CCP19 B1: the pause between boot attempts (inside the 1-2 s brief).
const STARTUP_BACKOFF: Duration = Duration::from_secs(1);
/// BRIEF-CCP21: the pause after `usbreset`, before reopening the device.
///
/// Bench evidence (2026-11-07, `server-ccp20` log): a cross-band satellite tune
/// stalled on the card-conversation gate (-4) and Part B recovery fired, but
/// after the 2 s settle all three init attempts failed -13 (attempt 1 after
/// ~0.8 s, attempts 2/3 in ~20 ms each), leaving the device disconnected. The
/// proven manual recovery dance waits ~5-6 s after the reset before the device
/// answers init reliably; 2 s was still inside that settling window. BRIEF-CCP21
/// raises the pause to 5 s.
const RECOVERY_SETTLE: Duration = Duration::from_secs(5);
/// BRIEF-CCP19 B2 / BRIEF-CCP21: total recovery init attempts. Each attempt
/// opens its own fresh context (BRIEF-CCP21 item 1), because an init that fails
/// -13 leaves the context disconnected and re-initing it cannot succeed.
const RECOVERY_INIT_ATTEMPTS: u32 = 3;
/// BRIEF-CCP19 B2: the pause between recovery `close`/`open`+init cycles.
const RECOVERY_INIT_BACKOFF: Duration = Duration::from_millis(500);
/// BRIEF-CCP19 B2: the default USB reset command (the bench's proven reset).
const DEFAULT_USB_RESET_COMMAND: &str = "usbreset 06b8:106b";
/// [INVESTIGATE] The reset command is not allowed to hold the actor forever:
/// a hung helper is killed after this bound. The command is a recovery step,
/// not a place where a wedged child may park the only device thread.
const RECOVERY_RESET_TIMEOUT: Duration = Duration::from_secs(5);
/// BRIEF-CCP19 B2: environment override for the reset command line.
const USB_RESET_COMMAND_ENV: &str = "XIT_USB_RESET_CMD";
/// The post-tune lock loop's poll budget (`BRIEF-STEP2-M5.md` A5.1, retimed by
/// FIX2 and FIX2B). The 3 s acquisition window is the real bound; at the
/// vendor's ~10 ms cadence 300 five-frame polls fit inside it with margin.
const LOCK_POLL_BUDGET: u64 = 300;
/// The gap between two post-tune lock polls. FIX2B: 10 ms, the vendor capture's
/// cadence for the five-frame acquisition poll (51-63 polls at ~10.6 ms
/// start-to-start across the three post-tune episodes, RETUNE-ANALYSIS 1.2).
const LOCK_POLL_INTERVAL: Duration = Duration::from_millis(10);
/// How long a tune waits for `locked` before it publishes the last state.
/// The vendor locks in ~0.82 s; 3 s leaves margin for a cold AGC.
const LOCK_ACQUIRE_TIMEOUT: Duration = Duration::from_secs(3);
/// FIX2: how often the actor refreshes the lock record while tuned, so
/// `/api/status` does not freeze at the post-tune snapshot.
/// FIX2B gates the refresh on a live lock: the measurement block it issues is
/// the vendor's post-lock block, and on an unlocked device it is both wrong and
/// (when the page select is refused) the thing that can block the actor.
/// FIX2D gates it on `!is_streaming()` as well: the acquisition poll must not
/// share the FFI owner's lane with the URB pump while a stream runs.
const LOCK_REFRESH_INTERVAL: Duration = Duration::from_millis(1500);

/// Bounded wait for the new stream jobs (`BRIEF-STEP2-M4.md` amendment A4.6).
pub(crate) const STREAM_TIMEOUT: Duration = Duration::from_secs(5);
/// The URB chain count (`BRIEF-STEP2-M4.md`, stream geometry pin).
pub(crate) const STREAM_URB_COUNT: u32 = 4;
/// [FIX2C] The captured real-device geometry: six outstanding EP 0x84 reads of
/// 153,408 bytes at every stream start (RETUNE-ANALYSIS 1.2 phases 8/17/23 and
/// 5.7). The fake backend keeps the Step 1 4 x 16,384 pin so its tests and the
/// `size=` fixture agreement are unchanged.
pub(crate) const STREAM_URB_COUNT_REAL: u32 = 6;
/// The Step 1 default transfer size (`PLAN-STEP2.md` section 12.1).
pub(crate) const STREAM_URB_SIZE: u32 = 16_384;
/// [FIX2C] The real-device transfer size: the captured 153,408-byte buffer.
pub(crate) const STREAM_URB_SIZE_REAL: u32 = 153_408;
/// One `stream_read` turn: the pump's idle timeout (`BRIEF-STEP2-M4.md`).
const STREAM_READ_TIMEOUT_MS: u32 = 200;
/// How long the owner waits for a job while a stream runs with no client.
const STREAM_IDLE_WAIT: Duration = Duration::from_millis(50);

/// [STARTHEAL] Initial sample delay after stream start before checking the
/// decoder gate.
const START_HEAL_SAMPLE_1_DELAY: Duration = Duration::from_secs(4);
/// [STARTHEAL] Second sample delay to verify input_bytes growth and persistence
/// of a stranded pre-gate state.
const START_HEAL_SAMPLE_2_DELAY: Duration = Duration::from_secs(4);
/// [STARTHEAL] Maximum automatic stop/start rerolls per viewer-initiated start.
const START_HEAL_MAX_REROLLS: u8 = 2;

#[derive(Clone, Debug)]
struct StartHealMonitor {
    rerolls_used: u8,
    phase: StartHealPhase,
}

#[derive(Clone, Debug)]
enum StartHealPhase {
    WaitSample1 { at: Instant },
    WaitSample2 { at: Instant, s1_input_bytes: u64 },
}

impl StartHealMonitor {
    fn new_with_rerolls(now: Instant, rerolls_used: u8) -> Self {
        Self {
            rerolls_used,
            phase: StartHealPhase::WaitSample1 {
                at: now + START_HEAL_SAMPLE_1_DELAY,
            },
        }
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum StartHealDecision {
    Reroll(&'static str),
    Done,
    BoundReached(&'static str),
}

/// Pure predicate for whether a stream start's decoder gate is stranded.
fn evaluate_start_heal(
    s1_input_bytes: u64,
    sample: &crate::state::StartHealthSample,
    recording_lock_held: bool,
    rerolls_used: u8,
) -> StartHealDecision {
    if recording_lock_held
        || !sample.stream_running
        || !sample.descramble_enabled
        || sample.descramble_state == "running"
    {
        return StartHealDecision::Done;
    }
    if sample.descramble_input_bytes <= s1_input_bytes {
        return StartHealDecision::Done;
    }
    let has_signature = sample
        .descramble_last_error
        .as_deref()
        .is_some_and(|err| err.contains("no clear CRC-valid PAT") || err.contains("0x17 grid"));
    let keys_waiting_pending =
        sample.descramble_keys == "waiting" && sample.validation == "pending";
    let reason = if has_signature {
        "pre-gate/framing signature in last_error"
    } else if keys_waiting_pending {
        "keys waiting with validation pending past bound"
    } else {
        return StartHealDecision::Done;
    };
    if rerolls_used >= START_HEAL_MAX_REROLLS {
        return StartHealDecision::BoundReached(reason);
    }
    StartHealDecision::Reroll(reason)
}
/// [FIX2C] How long `stream_start` waits for the first byte of a started run.
/// The vendor's first TS completion follows the URB submissions by ~0.84 s
/// (RETUNE-ANALYSIS 1.2 phase 8: submits .850798, first data 1.694840). 1.5 s
/// is 1.8x that and leaves the 5 s job bound room for the heartbeat (up to
/// ~0.6 s of command timeouts) and the 2 s stop.
const STREAM_FIRST_DATA_TIMEOUT: Duration = Duration::from_millis(1500);
/// [FIX2C] The first-data wait's idle step; a no-data turn sleeps this long.
const STREAM_FIRST_DATA_POLL: Duration = Duration::from_millis(10);
/// The owner thread's stack budget (`PLAN-STEP2.md` section 7.1, H4 budget).
const ACTOR_STACK_BYTES: usize = 256 * 1024;

/// Which device backend the server opens.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) enum Backend {
    Fake,
    Libusb,
}

impl Backend {
    /// The backend name the C ABI expects in `xit_open`.
    pub(crate) fn abi_name(self) -> &'static str {
        match self {
            Backend::Fake => "fake",
            Backend::Libusb => "libusb",
        }
    }

    /// BRIEF-CCP19 B4: only the real transport has a USB bus to reset. The fake
    /// backend must keep its pre-CCP19 behaviour, so it never enters recovery.
    fn recovery_enabled(self) -> bool {
        matches!(self, Backend::Libusb)
    }
}

/// How the owner opens the device and pumps it.
pub(crate) struct DeviceConfig {
    pub(crate) backend: Backend,
    pub(crate) path: Option<String>,
    pub(crate) run_init: bool,
    /// The transfer size given to `xit_stream_start`.
    ///
    /// The Step 1 default, except that the C ABI rejects a fake `path` whose
    /// `size=` differs from the start geometry: when the operator set
    /// `--fake-buffer-size` on the fake backend, that size *is* the geometry.
    pub(crate) stream_urb_size: u32,
    /// [FIX2C] The URB chain count: the fake keeps 4, the real transport uses
    /// the captured 6.
    pub(crate) stream_urb_count: u32,
    /// The pump's read buffer and the writer's largest HTTP chunk.
    pub(crate) read_chunk: usize,
    /// External TS decoder command (`--decoder <command>`); None = pass through.
    pub(crate) decoder: Option<String>,
    /// [ENRICH] The best-effort per-service still grabber.
    pub(crate) thumbs: crate::thumbs::Grabber,
    /// [EPG] Timer-recording file home and the conversion prefix/probe.
    pub(crate) recordings_dir: std::path::PathBuf,
    /// [PIPORT] Where live TS bytes go: the local recordings dir or the X390.
    pub(crate) record_sink: crate::recordings::SinkSpec,
    /// [PHASE3] Optional X390 HTTP ingest API (`http://HOST:PORT`).
    pub(crate) record_api: Option<String>,
    pub(crate) record_cmd: String,
    /// [CMCUT] Optional external detector command; None = the built-in one.
    pub(crate) cmdet_cmd: Option<String>,
    pub(crate) ffprobe: String,
    /// [T6] Idle-only automatic 8-day guide refresh cadence parameters.
    pub(crate) guide_refresh_secs: u64,
    pub(crate) guide_lead_secs: u64,
    pub(crate) guide_dwell_secs: u64,
    pub(crate) guide_boot_grace_secs: u64,
}

/// One command for the owner. A job never carries the context.
pub(crate) enum Job {
    Init,
    Tune {
        band: Band,
        freq_hz: u64,
    },
    Lock,
    StreamStart,
    StreamStop,
    /// [FIX5] Start a scan of one or more targets. The job returns as soon as
    /// the first target's session is prepared; the actor then runs one entry
    /// per loop turn.
    ScanStart {
        targets: Vec<scan::Target>,
    },
    /// [FIX5] Start a listings refresh over the stored locked set. `auto` is
    /// the access-triggered form: the actor applies the freshness window and
    /// the current-target-first order.
    RefreshStart {
        targets: Vec<scan::Target>,
        auto: bool,
    },
}

enum Message {
    Job(Job),
    Shutdown,
}

struct Envelope {
    message: Message,
    reply: SyncSender<JobResult>,
}

/// A failed device command, with the ABI status and the copied error text.
#[derive(Debug)]
pub(crate) struct DeviceFailure {
    pub(crate) code: i32,
    pub(crate) status: Option<Status>,
    pub(crate) message: String,
}

impl DeviceFailure {
    fn from_abi(error: AbiError) -> Self {
        Self {
            code: error.code(),
            status: error.status(),
            message: error.message().to_string(),
        }
    }

    /// A failed recovery open: no context exists, so there is no ABI status.
    fn from_open(error: xit_sys::OpenError) -> Self {
        Self {
            code: 0,
            status: None,
            message: error.message().to_string(),
        }
    }

    /// The HTTP status from the `xit-sys` table (`PLAN-STEP2.md` section 4.5).
    pub(crate) fn http_status(&self) -> u16 {
        self.status.map(Status::http_status).unwrap_or(500)
    }

    /// The JSON error code from the same table.
    pub(crate) fn error_code(&self) -> &'static str {
        self.status
            .map(Status::http_error_code)
            .unwrap_or("device_error")
    }

    fn describe(&self) -> String {
        let name = match self.status {
            Some(status) => status.name(),
            None => "unknown",
        };
        if self.message.is_empty() {
            format!("ABI status {} ({name})", self.code)
        } else {
            format!("{} (ABI status {name} {})", self.message, self.code)
        }
    }
}

/// BRIEF-CCP19 B2: the three ABI statuses that mean the transport, not the
/// protocol, failed. Everything else (`device_status`, `out_of_range`, ...) is a
/// device answer and must not trigger a bus reset.
fn is_transport_failure(failure: &DeviceFailure) -> bool {
    matches!(
        failure.status,
        Some(Status::Timeout | Status::Io | Status::Disconnected)
    )
}

/// The configured USB reset command line (`BRIEF-CCP19` B2).
///
/// `XIT_USB_RESET_CMD` holds the program and its arguments separated by
/// whitespace; unset or blank means `usbreset 06b8:106b`. The value is a
/// command line, not a shell string: it is split on whitespace and executed
/// directly, so no shell quoting or metacharacter expansion is involved.
#[derive(Clone, Debug, Eq, PartialEq)]
struct UsbResetCommand {
    program: String,
    args: Vec<String>,
}

impl UsbResetCommand {
    fn from_env() -> Self {
        let text = std::env::var(USB_RESET_COMMAND_ENV)
            .ok()
            .filter(|value| !value.trim().is_empty())
            .unwrap_or_else(|| DEFAULT_USB_RESET_COMMAND.to_string());
        Self::parse(&text)
    }

    fn parse(text: &str) -> Self {
        let mut parts = text.split_whitespace();
        let program = parts.next().unwrap_or("usbreset").to_string();
        let args = parts.map(str::to_string).collect();
        Self { program, args }
    }

    /// The command as one line, for the log.
    fn describe(&self) -> String {
        let mut text = self.program.clone();
        for argument in &self.args {
            text.push(' ');
            text.push_str(argument);
        }
        text
    }

    /// Runs the command with a hard wall-clock bound. A spawn failure or a
    /// timeout is returned for the caller to log; it is never fatal
    /// (`BRIEF-CCP19` B2).
    ///
    /// A `usbreset` that hangs must not hold the only device thread: the helper
    /// is killed at `timeout`, reaped, and the caller continues to the open/init
    /// attempts (which decide on their own).
    fn run(&self, timeout: Duration) -> Result<std::process::ExitStatus, String> {
        let mut child = Command::new(&self.program)
            .args(&self.args)
            .spawn()
            .map_err(|error| format!("cannot spawn {}: {error}", self.describe()))?;
        let started = Instant::now();
        loop {
            match child.try_wait() {
                Ok(Some(status)) => return Ok(status),
                Ok(None) if started.elapsed() >= timeout => {
                    let _ = child.kill();
                    let _ = child.wait();
                    return Err(format!(
                        "{} timed out after {} ms",
                        self.describe(),
                        timeout.as_millis()
                    ));
                }
                Ok(None) => thread::sleep(Duration::from_millis(20)),
                Err(error) => {
                    let _ = child.kill();
                    let _ = child.wait();
                    return Err(format!("{} failed: {error}", self.describe()));
                }
            }
        }
    }
}

/// What a job produced.
pub(crate) enum JobResult {
    Init(Result<(), DeviceFailure>),
    Tune(Result<TuneReport, DeviceFailure>),
    Lock(Result<LockReport, DeviceFailure>),
    /// A control command refused because a stream is running (policy, 7.2).
    StreamRunning,
    /// Stream start/stop succeeded, or was already in the requested state.
    StreamStart(Result<(), DeviceFailure>),
    StreamStop(Result<(), DeviceFailure>),
    NotInitialised,
    AlreadyInitialised,
    /// [FIX5] The scan/refresh was accepted and is now running.
    Started,
    /// [FIX5] A control command refused because a scan or refresh is active.
    ScanRunning,
    /// [FIX5] A manual refresh was refused because a job is active.
    RefreshRunning,
    /// [FIX5] The auto refresh coalesced into the job that is already running
    /// (or queued): the caller answers 200 with that job's document.
    JobAlreadyRunning(Box<scan::Job>),
    /// [FIX5] The job could not start (session preparation failed).
    Scan(Result<(), DeviceFailure>),
    /// [RECLOCK] The tuner is owned by a running recording; the request is
    /// refused with the recording's identity and end so the client can explain
    /// the refusal.
    RecordingInProgress {
        id: String,
        end: u64,
        title: String,
    },
}

/// A successful tune, as the server recorded it.
pub(crate) struct TuneReport {
    pub(crate) band: Band,
    pub(crate) freq_hz: u64,
    pub(crate) wire_field: u64,
}

/// One lock poll's outcome.
pub(crate) struct LockReport {
    pub(crate) state: &'static str,
    pub(crate) byte: u8,
    /// This acquisition's polls including this one (`BRIEF-STEP2-M5.md` A5.2):
    /// the counter continues the tune job's post-tune loop rather than counting
    /// this request alone.
    pub(crate) polls: u64,
    /// [FIX8] The raw 3-byte satellite acquisition page, when this poll was a
    /// satellite one.
    pub(crate) page: Option<[u8; 3]>,
}

/// How the post-tune lock acquisition ended (`BRIEF-STEP2-M5.md` A5.1, FIX2).
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum LockOutcome {
    /// `locked` (0x03) arrived; FIX2 made this the only settling byte.
    Settled { byte: u8, polls: u64 },
    /// The 3 s window or the poll budget ran out without `locked`; the last
    /// poll's state stands.
    Exhausted { byte: u8, polls: u64 },
}

/// A failed poll of the post-tune loop, with the polls completed before it.
#[derive(Debug)]
struct LockPollFailure {
    polls: u64,
    failure: DeviceFailure,
}

/// Why a job produced no reply.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) enum RequestError {
    /// The bounded wait expired; the owner may still be busy.
    Timeout,
    /// The owner is not running (startup failure or shutdown).
    ActorGone,
}

impl Job {
    fn timeout(&self) -> Duration {
        match self {
            Job::Init => INIT_TIMEOUT,
            Job::Tune { .. } => TUNE_TIMEOUT,
            Job::Lock => LOCK_TIMEOUT,
            Job::StreamStart | Job::StreamStop => STREAM_TIMEOUT,
            Job::ScanStart { .. } => SCAN_START_TIMEOUT,
            Job::RefreshStart { .. } => SCAN_START_TIMEOUT,
        }
    }

    /// The name the abandoned-reply log and the existing job trace use.
    fn name(&self) -> &'static str {
        match self {
            Job::Init => "init",
            Job::Tune { .. } => "tune",
            Job::Lock => "lock",
            Job::StreamStart => "stream start",
            Job::StreamStop => "stream stop",
            Job::ScanStart { .. } => "scan start",
            Job::RefreshStart { .. } => "refresh start",
        }
    }
}

/// [INVESTIGATE] The cross-thread state of a `StreamStop` request.
///
/// A `POST /api/stream?action=stop` has a 5 s reply bound, but the actor may be
/// inside a refresh dwell or a scan capture and cannot dequeue the job. The
/// request thread therefore records two facts the actor can see:
///
/// * `requested` — a stop is in flight. The refresh dwell's read loop checks it
///   every 200 ms and stops the dwell early, so the stop is normally served
///   inside its bound instead of waiting the dwell out.
/// * `overdue` — the reply bound expired before the actor served the stop. The
///   actor replaces the device context at its next safe turn: a stop that
///   could not even be *started* within 5 s belongs to the class of transport
///   transitions that must not be followed by a blind restart (the 2026-11-13
///   04:46 episode: every later start reported OK and delivered zero bytes
///   until the stick was USB-reset).
///
/// The flag is sticky until the actor consumes it, so a normal (fast) stop can
/// never erase evidence of an earlier overdue one.
#[derive(Default)]
struct StopWatch {
    requested: AtomicBool,
    overdue: AtomicBool,
}

impl StopWatch {
    fn request(&self) {
        self.requested.store(true, Ordering::SeqCst);
    }

    fn pending(&self) -> bool {
        self.requested.load(Ordering::SeqCst)
    }

    /// The actor served (or refused) the stop job; a later stop must re-arm.
    fn served(&self) {
        self.requested.store(false, Ordering::SeqCst);
    }

    fn mark_overdue(&self) {
        self.overdue.store(true, Ordering::SeqCst);
    }

    fn take_overdue(&self) -> bool {
        self.overdue.swap(false, Ordering::SeqCst)
    }
}

/// A thread-safe handle used by the HTTP threads to post jobs.
#[derive(Clone)]
pub(crate) struct ActorClient {
    sender: Arc<Mutex<Sender<Envelope>>>,
    stop_watch: Arc<StopWatch>,
}

impl ActorClient {
    fn new(sender: Sender<Envelope>, stop_watch: Arc<StopWatch>) -> Self {
        Self {
            sender: Arc::new(Mutex::new(sender)),
            stop_watch,
        }
    }

    /// Posts `job` and waits for its bounded reply.
    pub(crate) fn post(&self, job: Job) -> Result<JobResult, RequestError> {
        let timeout = job.timeout();
        let stop = matches!(job, Job::StreamStop);
        if stop {
            self.stop_watch.request();
        }
        let (reply, receiver) = mpsc::sync_channel(1);
        let envelope = Envelope {
            message: Message::Job(job),
            reply,
        };
        if !self.send(envelope) {
            if stop {
                self.stop_watch.served();
            }
            return Err(RequestError::ActorGone);
        }
        match receiver.recv_timeout(timeout) {
            Ok(result) => Ok(result),
            Err(mpsc::RecvTimeoutError::Timeout) => {
                if stop {
                    self.stop_watch.mark_overdue();
                }
                Err(RequestError::Timeout)
            }
            Err(mpsc::RecvTimeoutError::Disconnected) => Err(RequestError::ActorGone),
        }
    }

    fn send(&self, envelope: Envelope) -> bool {
        let sender = self
            .sender
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        sender.send(envelope).is_ok()
    }
}

/// A startup `xit_open` failure: no context exists, so there is no ABI status.
pub(crate) struct OpenFailure {
    pub(crate) message: String,
}

/// The owned side of the owner thread, used by `main` to shut it down.
pub(crate) struct Actor {
    client: ActorClient,
    join: Option<JoinHandle<()>>,
}

/// Starts the owner thread and waits for the device to open.
pub(crate) fn spawn(
    config: DeviceConfig,
    shared: Arc<Shared>,
    hub: Arc<Hub>,
    log: Log,
) -> Result<Actor, OpenFailure> {
    let (sender, receiver) = mpsc::channel();
    let (ready_sender, ready_receiver) = mpsc::sync_channel(1);
    let stop_watch = Arc::new(StopWatch::default());
    let thread_watch = Arc::clone(&stop_watch);
    // The watchdog's log line is emitted after `log` moved into the thread.
    let ready_log = log.clone();
    let builder = thread::Builder::new()
        .name("xit-device".to_string())
        .stack_size(ACTOR_STACK_BYTES);
    let body = move || {
        actor_main(
            receiver,
            config,
            shared,
            hub,
            log,
            ready_sender,
            thread_watch,
        )
    };
    let join = match builder.spawn(body) {
        Ok(join) => join,
        Err(error) => {
            return Err(OpenFailure {
                message: format!("cannot start the device thread: {error}"),
            });
        }
    };
    match ready_receiver.recv_timeout(STARTUP_READY_TIMEOUT) {
        Ok(Ok(())) => Ok(Actor {
            client: ActorClient::new(sender, stop_watch),
            join: Some(join),
        }),
        Ok(Err(message)) => {
            let _ = join.join();
            Err(OpenFailure { message })
        }
        Err(RecvTimeoutError::Disconnected) => {
            let _ = join.join();
            Err(OpenFailure {
                message: "the device thread exited before opening the device".to_string(),
            })
        }
        // [TRANSFORM-DEBUG2] The watchdog: never let a wedged device thread keep
        // the listener unbound. The actor client is returned, so the HTTP layer
        // starts and every device job fails on its own bounded wait; the status
        // document reports the device as not opened.
        Err(RecvTimeoutError::Timeout) => {
            ready_log.error(&format!(
                "device thread has not reported readiness within {} s; serving the \
                 listener anyway (device calls will time out)",
                STARTUP_READY_TIMEOUT.as_secs()
            ));
            Ok(Actor {
                client: ActorClient::new(sender, stop_watch),
                join: Some(join),
            })
        }
    }
}

impl Actor {
    /// A cloneable handle for the HTTP layer.
    pub(crate) fn client(&self) -> ActorClient {
        self.client.clone()
    }

    /// Posts the shutdown job and joins the owner thread.
    pub(crate) fn shutdown(&mut self) {
        let join = match self.join.take() {
            Some(join) => join,
            None => return,
        };
        let (reply, keep_alive) = mpsc::sync_channel(1);
        let _ = self.client.send(Envelope {
            message: Message::Shutdown,
            reply,
        });
        let _ = join.join();
        drop(keep_alive);
    }
}

impl Drop for Actor {
    fn drop(&mut self) {
        self.shutdown();
    }
}

/// Installs the SIGINT/SIGTERM handlers (`BRIEF-STEP2-M3.md` amendment A3.5).
///
/// This module is the server crate's only bridge to `xit-sys`; the signal hook
/// is a safe, non-ABI entry point, but routing it here keeps that rule literal.
pub(crate) fn install_signal_handlers() -> Result<(), xit_sys::signal::SignalError> {
    xit_sys::signal::install()
}

/// True once a SIGINT/SIGTERM shutdown was requested.
pub(crate) fn shutdown_requested() -> bool {
    xit_sys::signal::shutdown_requested()
}

enum DecoderOutput {
    Data(Vec<u8>),
    Eof(Option<String>),
}

/// External TS decoder child process (`--decoder <command>`).
///
/// Spawned via `/bin/sh -c <command>` with piped stdin/stdout. Dedicated writer
/// and reader threads prevent pipe buffer deadlocks on the actor thread.
struct ExternalDecoder {
    child: Child,
    stdin_tx: Option<SyncSender<Vec<u8>>>,
    stdout_rx: Receiver<DecoderOutput>,
    writer: Option<thread::JoinHandle<()>>,
    reader: Option<thread::JoinHandle<()>>,
}

impl ExternalDecoder {
    fn spawn(command: &str) -> Result<Self, String> {
        let mut child = Command::new("/bin/sh")
            .arg("-c")
            .arg(command)
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::inherit())
            .spawn()
            .map_err(|e| format!("failed to spawn external decoder {command:?}: {e}"))?;

        let mut stdin = child
            .stdin
            .take()
            .ok_or_else(|| "external decoder stdin unavailable".to_string())?;
        let mut stdout = child
            .stdout
            .take()
            .ok_or_else(|| "external decoder stdout unavailable".to_string())?;

        let (stdin_tx, stdin_rx) = mpsc::sync_channel::<Vec<u8>>(64);
        let (stdout_tx, stdout_rx) = mpsc::channel::<DecoderOutput>();

        let writer = thread::Builder::new()
            .name("xit-decoder-in".to_string())
            .spawn(move || {
                while let Ok(chunk) = stdin_rx.recv() {
                    if stdin.write_all(&chunk).is_err() {
                        break;
                    }
                    if stdin.flush().is_err() {
                        break;
                    }
                }
            })
            .map_err(|e| format!("failed to spawn decoder writer thread: {e}"))?;

        let reader = thread::Builder::new()
            .name("xit-decoder-out".to_string())
            .spawn(move || {
                const TS_PACKET: usize = 188;
                let mut buf = vec![0u8; 65_536];
                let mut carry: Vec<u8> = Vec::with_capacity(TS_PACKET);
                loop {
                    match stdout.read(&mut buf) {
                        Ok(0) => {
                            let _ = stdout_tx.send(DecoderOutput::Eof(None));
                            break;
                        }
                        Ok(n) => {
                            carry.extend_from_slice(&buf[..n]);
                            let whole = (carry.len() / TS_PACKET) * TS_PACKET;
                            if whole > 0 {
                                let out = carry[..whole].to_vec();
                                carry.drain(..whole);
                                if stdout_tx.send(DecoderOutput::Data(out)).is_err() {
                                    break;
                                }
                            }
                        }
                        Err(e) => {
                            let _ = stdout_tx.send(DecoderOutput::Eof(Some(e.to_string())));
                            break;
                        }
                    }
                }
            })
            .map_err(|e| format!("failed to spawn decoder reader thread: {e}"))?;

        Ok(Self {
            child,
            stdin_tx: Some(stdin_tx),
            stdout_rx,
            writer: Some(writer),
            reader: Some(reader),
        })
    }

    fn exit_message(&mut self, detail: Option<&str>) -> String {
        let status_desc = match self.child.try_wait() {
            Ok(Some(status)) => format!("external decoder exited ({status})"),
            Ok(None) => {
                // Give the child a brief moment to finish exiting after closing stdout.
                thread::sleep(Duration::from_millis(20));
                match self.child.try_wait() {
                    Ok(Some(status)) => format!("external decoder exited ({status})"),
                    _ => "external decoder closed its pipe".to_string(),
                }
            }
            Err(e) => format!("external decoder wait failed: {e}"),
        };
        match detail {
            Some(d) => format!("{status_desc}: {d}"),
            None => status_desc,
        }
    }

    fn feed(&mut self, data: &[u8]) -> Result<(), String> {
        if let Ok(Some(status)) = self.child.try_wait() {
            return Err(format!("external decoder exited ({status})"));
        }
        let Some(tx) = self.stdin_tx.as_ref() else {
            return Err("external decoder stdin closed".to_string());
        };
        if tx.send(data.to_vec()).is_err() {
            return Err(self.exit_message(Some("stdin broken pipe")));
        }
        Ok(())
    }

    fn drain_output(&mut self) -> Result<Vec<Vec<u8>>, String> {
        let mut chunks = Vec::new();
        loop {
            match self.stdout_rx.try_recv() {
                Ok(DecoderOutput::Data(chunk)) => {
                    if !chunk.is_empty() {
                        chunks.push(chunk);
                    }
                }
                Ok(DecoderOutput::Eof(err)) => {
                    return Err(self.exit_message(err.as_deref()));
                }
                Err(TryRecvError::Disconnected) => {
                    return Err(self.exit_message(None));
                }
                Err(TryRecvError::Empty) => break,
            }
        }
        Ok(chunks)
    }

    fn stop(mut self) {
        drop(self.stdin_tx.take());
        let deadline = Instant::now() + Duration::from_millis(500);
        loop {
            match self.child.try_wait() {
                Ok(Some(_)) => break,
                Ok(None) if Instant::now() < deadline => {
                    std::thread::sleep(Duration::from_millis(10));
                }
                _ => {
                    let _ = self.child.kill();
                    let _ = self.child.wait();
                    break;
                }
            }
        }
        if let Some(writer) = self.writer.take() {
            let _ = writer.join();
        }
        if let Some(reader) = self.reader.take() {
            let _ = reader.join();
        }
    }
}

/// Publishes the external decoder state into the shared snapshot.
fn publish_decoder_status(
    shared: &Shared,
    command: Option<&str>,
    running: bool,
    input_bytes: u64,
    output_bytes: u64,
    error: Option<&str>,
) {
    let Some(cmd) = command else {
        shared.record_descramble(crate::state::DescrambleRecord {
            enabled: false,
            card: 1,
            keys: 0,
            state: 0,
            psi: 0,
            programs: 0,
            input_bytes: 0,
            output_bytes: 0,
            undecrypted: 0,
            ecm_unpurchased: 0,
            gate_programs: Vec::new(),
            last_error_code: 0,
            card_backend: "none".to_string(),
            transform: "none".to_string(),
            last_error: String::new(),
            validation: 0,
            video_pid: 0,
            seq_headers: 0,
            video_pes: 0,
            video_packets: 0,
            validation_failures: 0,
            recoveries: 0,
            validation_reason: String::new(),
            rearm_incomplete: 0,
            psi_ecm_len: 0,
        });
        return;
    };

    let (state, card, keys, validation, gate_programs) = if error.is_some() {
        (3, 2, 0, 2, Vec::new())
    } else if running && output_bytes > 0 {
        let progs: Vec<crate::state::ProgramRecord> = shared
            .live_programs_snapshot()
            .into_iter()
            .map(|p| crate::state::ProgramRecord {
                program_number: u32::from(p.service_id),
                flags: crate::state::PROGRAM_DECODABLE | crate::state::PROGRAM_WINDOW_READY,
                video_pid: u32::from(p.video_pid),
                audio_pid: u32::from(p.audio_pid),
                ..Default::default()
            })
            .collect();
        (2, 0, 1, 1, progs)
    } else {
        (1, 0, 0, 0, Vec::new())
    };

    shared.record_descramble(crate::state::DescrambleRecord {
        enabled: true,
        card,
        keys,
        state,
        psi: if gate_programs.is_empty() { 0 } else { 1 },
        programs: gate_programs.len() as u32,
        input_bytes,
        output_bytes,
        undecrypted: 0,
        ecm_unpurchased: 0,
        gate_programs,
        last_error_code: if error.is_some() { -1 } else { 0 },
        card_backend: "external".to_string(),
        transform: cmd.to_string(),
        last_error: error.unwrap_or("").to_string(),
        validation,
        video_pid: 0,
        seq_headers: 0,
        video_pes: 0,
        video_packets: 0,
        validation_failures: 0,
        recoveries: 0,
        validation_reason: error.unwrap_or("").to_string(),
        rearm_incomplete: 0,
        psi_ecm_len: 0,
    });
}

/// The owner thread: open the device, then execute jobs and pump until shutdown.
fn actor_main(
    receiver: Receiver<Envelope>,
    config: DeviceConfig,
    shared: Arc<Shared>,
    hub: Arc<Hub>,
    log: Log,
    ready: SyncSender<Result<(), String>>,
    stop_watch: Arc<StopWatch>,
) {
    let ctx = match open_and_init_at_startup(&config, &shared, &log) {
        Ok(ctx) => ctx,
        Err(message) => {
            let _ = ready.send(Err(message));
            return;
        }
    };
    // [TRANSFORM-DEBUG2] The listener is released BEFORE the card session is
    // opened. The device is open and initialised at this point, which is what
    // `spawn()` promises; the card open is a degraded-mode extra whose failure
    // must never keep `/api/status` off the air. It used to run above this
    // line, so one blocking step inside it held `spawn()` (and therefore
    // `http::bind`) forever with no log line and no error.
    let _ = ready.send(Ok(()));
    publish_decoder_status(&shared, config.decoder.as_deref(), false, 0, 0, None);
    let read_chunk = config.read_chunk;
    let urb_size = config.stream_urb_size;
    let urb_count = config.stream_urb_count;
    shared.set_guide_cadence_config(config.guide_refresh_secs, config.guide_lead_secs);
    let mut owner = Owner::new(
        ctx,
        shared,
        hub,
        log,
        read_chunk,
        urb_size,
        urb_count,
        SessionTarget {
            backend: config.backend,
            path: config.path,
            decoder: config.decoder,
        },
        config.thumbs,
        stop_watch,
        config.recordings_dir,
        config.record_sink,
        config.record_api,
        config.record_cmd,
        config.cmdet_cmd,
        config.ffprobe,
        config.guide_refresh_secs,
        config.guide_lead_secs,
        config.guide_dwell_secs,
        config.guide_boot_grace_secs,
    );
    // [EPG] Reservations survive a restart: past windows become missed, a live
    // window is started late by the first policy tick.
    owner.recording_boot();
    // FIX2: the periodic lock refresh's next due time. It only fires once the
    // device is tuned; before that the actor waits without a timeout as before.
    let mut next_lock_refresh = Instant::now() + LOCK_REFRESH_INTERVAL;
    loop {
        // [INVESTIGATE] A stop whose reply bound expired is evidence that the
        // actor could not even start the transport transition. Replace the
        // context before any further device work, so a later start cannot
        // submit a fresh URB chain onto a device the previous stop left dead.
        if let Some(reason) = owner.teardown_reason() {
            if shutdown_requested() {
                owner
                    .log
                    .info("shutdown requested; skipping the bounded teardown");
            } else {
                owner.escalate_teardown(&reason);
                continue;
            }
        }
        if owner.drain(&receiver) {
            break;
        }
        // A stop job served by `drain` can itself report that the backend
        // refused to quiesce; escalate before the next device turn.
        if let Some(reason) = owner.take_stop_recovery() {
            owner.escalate_teardown(&reason);
            continue;
        }
        // [EPG] Timer recording + the one conversion slot. It never runs while
        // a scan/refresh owns the tuner (checked inside), and it never retunes
        // for guide collection.
        owner.recording_tick();
        // [FIX5] One scan entry per turn: every entry is its own device call,
        // so a queued job (a refused tune, a stop, the shutdown message) is
        // served between entries and no single call outlives its bound.
        if owner.scan.is_some() {
            if shutdown_requested() {
                owner.scan_abort("server shutdown requested during the scan");
                break;
            }
            owner.scan_step();
            continue;
        }
        // [FIX5] A refresh never steals a stream that is actively consumed:
        // while a client is attached the actor keeps pumping (and serving the
        // live EIT), and the queued refresh waits. With no client the stream is
        // not being consumed, so it is stopped and the refresh runs.
        if owner.refresh_active() {
            if shutdown_requested() {
                owner.scan_abort("server shutdown requested during the refresh");
                break;
            }
            if owner.shared.is_streaming() && owner.hub.has_clients() {
                owner.poll_live();
                let progressed = owner.turn();
                owner.start_heal_tick();
                if !progressed
                    && owner.shared.is_streaming()
                    && owner.wait(&receiver, Some(STREAM_IDLE_WAIT))
                {
                    break;
                }
                continue;
            }
            if owner.shared.is_streaming() {
                owner.log.info(
                    "refresh: no client is consuming the stream; stopping it \
                     and using the tuner",
                );
                let _ = owner.stop_stream("refresh");
            }
            owner.shared.scan_job_running();
            owner.refresh_step();
            continue;
        }
        // [T6] Idle-only 8-day guide cadence: preemptible in < 2s by shutdown,
        // viewer activity, or recording reservations/windows.
        if owner.cadence.is_some() {
            if shutdown_requested() {
                owner.preempt_cadence("shutdown");
                break;
            }
            if owner.hub.has_clients() || owner.shared.is_streaming() {
                owner.preempt_cadence("viewer");
            } else {
                owner.cadence_step();
                continue;
            }
        }
        if owner.scan.is_none()
            && !owner.refresh_active()
            && owner.cadence.is_none()
            && !shutdown_requested()
        {
            owner.maybe_start_cadence();
            if owner.cadence.is_some() {
                continue;
            }
        }
        if owner.shared.has_tune()
            && !owner.shared.is_streaming()
            && Instant::now() >= next_lock_refresh
        {
            owner.refresh_lock();
            next_lock_refresh = Instant::now() + LOCK_REFRESH_INTERVAL;
        }
        if owner.shared.is_streaming() {
            if owner.hub.has_clients() {
                owner.poll_live();
                let progressed = owner.turn();
                owner.start_heal_tick();
                if !progressed
                    && owner.shared.is_streaming()
                    && owner.wait(&receiver, Some(STREAM_IDLE_WAIT))
                {
                    break;
                }
            } else {
                owner.drain_decoder_idle();
                owner.start_heal_tick();
                if owner.wait(&receiver, Some(STREAM_IDLE_WAIT)) {
                    break;
                }
            }
        } else if owner.shared.has_tune() {
            // Tuned but idle: wake up for the next refresh instead of waiting
            // for a job that may never come.
            let mut wait = next_lock_refresh.saturating_duration_since(Instant::now());
            if let Some(bound) = owner.idle_wait() {
                wait = wait.min(bound);
            }
            if owner.wait(&receiver, Some(wait)) {
                break;
            }
        } else if owner.wait(&receiver, owner.idle_wait()) {
            break;
        }
    }
    owner.finish();
}

/// Opens the device and runs the boot init replay, retrying the whole attempt
/// (`BRIEF-CCP19` B1).
///
/// A failed init leaves the device in an unknown state, so the next attempt
/// drops that context (`xit_close`) and opens a fresh one; a failed open has
/// nothing to drop. The returns are: `Ok(ctx)` on the first successful attempt,
/// or the last failure's text after all `STARTUP_ATTEMPTS` attempts.
fn open_and_init_at_startup(
    config: &DeviceConfig,
    shared: &Shared,
    log: &Log,
) -> Result<XitCtx, String> {
    let mut last_error = String::from("the device did not open");

    for attempt in 1..=STARTUP_ATTEMPTS {
        log.info(&format!(
            "startup attempt {attempt}/{STARTUP_ATTEMPTS}: opening the device"
        ));
        let mut ctx = match XitCtx::open(config.backend.abi_name(), config.path.as_deref()) {
            Ok(ctx) => ctx,
            Err(error) => {
                last_error = error.message().to_string();
                log.error(&format!(
                    "startup attempt {attempt}/{STARTUP_ATTEMPTS}: open failed: {last_error}"
                ));
                // A backend that was not built in, or an unknown backend name,
                // cannot be fixed by waiting: fail the same way as before
                // instead of making the operator wait out the retry budget.
                if last_error.contains("was not built into this binary")
                    || last_error.contains("unknown backend")
                {
                    shared.set_disconnected(true);
                    return Err(last_error);
                }
                if attempt < STARTUP_ATTEMPTS {
                    log.info(&format!(
                        "startup attempt {attempt}/{STARTUP_ATTEMPTS} failed; \
                         retrying in {} ms",
                        STARTUP_BACKOFF.as_millis()
                    ));
                    thread::sleep(STARTUP_BACKOFF);
                    if shutdown_requested() {
                        return Err("shutdown requested during startup".to_string());
                    }
                }
                continue;
            }
        };

        shared.set_opened(true);
        shared.set_disconnected(false);
        if !config.run_init {
            log.info(&format!(
                "startup attempt {attempt}/{STARTUP_ATTEMPTS}: device opened \
                 (init replay skipped by --no-init)"
            ));
            return Ok(ctx);
        }

        log.info(&format!(
            "startup attempt {attempt}/{STARTUP_ATTEMPTS}: running the init replay"
        ));
        match ctx.init(true) {
            Ok(()) => {
                shared.set_initialised(true);
                shared.set_disconnected(false);
                shared.record_last_error(None);
                log.info(&format!(
                    "startup attempt {attempt}/{STARTUP_ATTEMPTS}: init succeeded"
                ));
                return Ok(ctx);
            }
            Err(error) => {
                let failure = DeviceFailure::from_abi(error);
                last_error = failure.message.clone();
                log.error(&format!(
                    "startup attempt {attempt}/{STARTUP_ATTEMPTS}: init failed: {}",
                    failure.describe()
                ));
                shared.set_initialised(false);
                shared.set_opened(false);
                shared.record_last_error(Some(failure.message));
                drop(ctx);
            }
        }

        if attempt < STARTUP_ATTEMPTS {
            log.info(&format!(
                "startup attempt {attempt}/{STARTUP_ATTEMPTS} failed; \
                 retrying in {} ms",
                STARTUP_BACKOFF.as_millis()
            ));
            thread::sleep(STARTUP_BACKOFF);
            if shutdown_requested() {
                return Err("shutdown requested during startup".to_string());
            }
        }
    }

    shared.set_disconnected(true);
    Err(last_error)
}

/// What a recovery needs to reopen the same device (`BRIEF-CCP19` B2).
#[derive(Clone)]
struct SessionTarget {
    backend: Backend,
    path: Option<String>,
    /// External TS decoder command (`--decoder <command>`).
    decoder: Option<String>,
}

/// [FIX5] The scan the actor is running: one plan entry per loop turn. The
/// row is published only after its service capture, so `/api/scan` never shows
/// a locked row without the names that belong to it.
struct ScanRun {
    targets: Vec<scan::Target>,
    target_index: usize,
    next: u32,
    rows: Vec<scan::Row>,
    /// The row waiting for its service capture (index into `rows`).
    pending: Option<usize>,
}

/// [FIX5] The refresh the actor is running. `rows` is a private copy of the
/// stored section; `order` is the stored locked set (locked or stale) and
/// `cursor` walks it. The stored frequency set is never changed: the section is
/// written back with only its names/titles/lock flags updated.
struct RefreshRun {
    targets: Vec<scan::Target>,
    target_index: usize,
    rows: Vec<scan::Row>,
    order: Vec<usize>,
    cursor: usize,
    /// True once `scan_begin_target` prepared this target's session. The begin
    /// is deferred until the tuner is free, so a queued refresh never emits
    /// commands while a stream is being consumed.
    started: bool,
}

/// [T6] Per-mux state machine for the idle-only 8-day guide cadence.
enum CadenceStage {
    TuneMux,
    DwellMux {
        band: &'static str,
        freq_hz: u64,
        dwell_deadline: Instant,
        next_guide_poll: Instant,
        last_batch_at: Option<Instant>,
        guide_since: u32,
    },
}

/// [T6] Active idle-only 8-day guide refresh run.
struct CadenceRun {
    muxes: Vec<(scan::Target, scan::Row)>,
    cursor: usize,
    started_target: Option<scan::Target>,
    stage: CadenceStage,
    events_merged: usize,
    muxes_visited: usize,
    muxes_locked: usize,
}

/// The owner thread's state: the context, the shared views and the pump.
struct Owner {
    /// `BRIEF-CCP19` B2 needs to close and replace the context, so it is an
    /// `Option`; the actor only runs with `Some` and takes it only in
    /// [`Owner::recover`].
    ctx: Option<XitCtx>,
    shared: Arc<Shared>,
    hub: Arc<Hub>,
    log: Log,
    pump: Pump,
    urb_count: u32,
    target: SessionTarget,
    /// [FIX5] Some while a scan is running. The actor is the only writer.
    scan: Option<ScanRun>,
    /// [FIX5] Some while a listings refresh is queued or running.
    refresh: Option<RefreshRun>,
    /// [FIX5] The next due live-EIT poll while a stream runs.
    next_live: Instant,
    /// [ENRICH] Best-effort still grabber (the HLS binary or `ffmpeg`).
    thumbs: crate::thumbs::Grabber,
    /// A bounded copy of the live pump output, and whether its one grab was
    /// already handed to a worker.
    live_thumb: Vec<u8>,
    live_thumb_spawned: bool,
    /// [INVESTIGATE] A stop request the actor must not let wedge the
    /// transport: `requested` aborts the refresh dwell, `overdue` forces a
    /// bounded context replacement.
    stop_watch: Arc<StopWatch>,
    /// [INVESTIGATE] A stop/start failure that requires exactly one bounded
    /// teardown before the actor may touch the device again.
    stop_recovery: Option<String>,
    /// Active external decoder child process, if `--decoder` is set and a stream is running.
    decoder: Option<ExternalDecoder>,
    decoder_input_bytes: u64,
    decoder_output_bytes: u64,
    descramble_error: Option<String>,
    /// [EPG] The live guide drain cursor: the last schedule-event sequence the
    /// server merged from this stream.
    guide_since: u32,
    /// [EPG] The one active recording, or None.
    recorder: Option<crate::recordings::Recorder>,
    /// [EPG] The one active MP4 conversion, or None.
    converter: Option<ActiveConversion>,
    /// [CMCUT] The one active CM detection, or None.
    detector: Option<crate::cmdet::DetectionJob>,
    /// [CMINC] The one streaming analyzer for the live recording, or None.
    incremental: Option<crate::cminc::IncrementalJob>,
    /// [EPG] The next recording-policy tick (250 ms cadence).
    next_record_tick: Instant,
    /// [EPG] Launch configuration for the recording stage.
    recordings_dir: std::path::PathBuf,
    /// [PIPORT] The configured recording sink.
    record_sink: crate::recordings::SinkSpec,
    record_api: Option<String>,
    record_cmd: String,
    cmdet_cmd: Option<String>,
    ffprobe: String,
    /// Bounded start-health monitor for stranded decoder gates.
    start_heal: Option<StartHealMonitor>,
    /// [T6] Idle-only 8-day guide cadence run and configuration.
    cadence: Option<CadenceRun>,
    guide_refresh_secs: u64,
    guide_lead_secs: u64,
    guide_dwell_secs: u64,
    cadence_boot_eligible_at: Instant,
    cadence_backoff_until: Option<Instant>,
}

/// [EPG] One conversion child: one at a time, never on the stream path.
struct ActiveConversion {
    id: String,
    child: std::process::Child,
    started: Instant,
    mp4: std::path::PathBuf,
    ts: std::path::PathBuf,
    /// [CMCUT] True when the child is trimming the detected ranges.
    cut: bool,
    /// [CMCUT] Expected programme duration of that cut, for verification.
    expected: Option<f64>,
    /// [CMINC] The entry's `keep` policy: a full conversion whose index says
    /// the programme intentionally retains its CMs.
    kept: bool,
}

impl Owner {
    // The owner's dependencies are all distinct and constructed once at
    // startup; a config struct would only move the same fields one level down.
    #[allow(clippy::too_many_arguments)]
    fn new(
        ctx: XitCtx,
        shared: Arc<Shared>,
        hub: Arc<Hub>,
        log: Log,
        read_chunk: usize,
        urb_size: u32,
        urb_count: u32,
        target: SessionTarget,
        thumbs: crate::thumbs::Grabber,
        stop_watch: Arc<StopWatch>,
        recordings_dir: std::path::PathBuf,
        record_sink: crate::recordings::SinkSpec,
        record_api: Option<String>,
        record_cmd: String,
        cmdet_cmd: Option<String>,
        ffprobe: String,
        guide_refresh_secs: u64,
        guide_lead_secs: u64,
        guide_dwell_secs: u64,
        guide_boot_grace_secs: u64,
    ) -> Self {
        Self {
            ctx: Some(ctx),
            shared,
            hub,
            log,
            pump: Pump::new(urb_size, read_chunk),
            urb_count,
            target,
            scan: None,
            refresh: None,
            next_live: Instant::now(),
            thumbs,
            live_thumb: Vec::new(),
            live_thumb_spawned: false,
            stop_watch,
            stop_recovery: None,
            decoder: None,
            decoder_input_bytes: 0,
            decoder_output_bytes: 0,
            descramble_error: None,
            guide_since: 0,
            recorder: None,
            converter: None,
            detector: None,
            incremental: None,
            next_record_tick: Instant::now(),
            recordings_dir,
            record_sink,
            record_api,
            record_cmd,
            cmdet_cmd,
            ffprobe,
            start_heal: None,
            cadence: None,
            guide_refresh_secs,
            guide_lead_secs,
            guide_dwell_secs,
            cadence_boot_eligible_at: Instant::now() + Duration::from_secs(guide_boot_grace_secs),
            cadence_backoff_until: None,
        }
    }

    /// Samples the decoder gate at bounded points after a stream start.
    /// viewer-initiated stream start and rerolls (stop -> start) if stranded.
    fn start_heal_tick(&mut self) {
        let Some(monitor) = self.start_heal.take() else {
            return;
        };
        if self.shared.active_recording().is_some() {
            return;
        }
        let now = Instant::now();
        match monitor.phase {
            StartHealPhase::WaitSample1 { at } => {
                if now < at {
                    self.start_heal = Some(monitor);
                    return;
                }
                let sample = self.shared.start_health_sample();
                if !sample.stream_running
                    || !sample.descramble_enabled
                    || sample.descramble_state == "running"
                {
                    return;
                }
                self.start_heal = Some(StartHealMonitor {
                    rerolls_used: monitor.rerolls_used,
                    phase: StartHealPhase::WaitSample2 {
                        at: now + START_HEAL_SAMPLE_2_DELAY,
                        s1_input_bytes: sample.descramble_input_bytes,
                    },
                });
            }
            StartHealPhase::WaitSample2 { at, s1_input_bytes } => {
                if now < at {
                    self.start_heal = Some(monitor);
                    return;
                }
                let sample = self.shared.start_health_sample();
                match evaluate_start_heal(
                    s1_input_bytes,
                    &sample,
                    self.shared.active_recording().is_some(),
                    monitor.rerolls_used,
                ) {
                    StartHealDecision::Done => {}
                    StartHealDecision::BoundReached(reason) => {
                        self.log.error(&format!(
                            "start-heal: stream stranded after {} reroll(s) ({reason}); leaving stream as-is",
                            monitor.rerolls_used
                        ));
                    }
                    StartHealDecision::Reroll(reason) => {
                        let attempt = monitor.rerolls_used + 1;
                        self.log.error(&format!(
                            "start-heal: stranded stream start detected ({reason}); rerolling stream (attempt {attempt}/{START_HEAL_MAX_REROLLS})"
                        ));
                        self.shared.record_stream_start_reroll();
                        let _ = self.stop_stream("start_heal");
                        if matches!(self.stream_start_inner(false), JobResult::StreamStart(Ok(()))) {
                            self.start_heal =
                                Some(StartHealMonitor::new_with_rerolls(Instant::now(), attempt));
                        }
                    }
                }
            }
        }
    }

    /// [FIX5] True while the actor has a scan, refresh, or cadence run in flight.
    fn job_active(&self) -> bool {
        self.scan.is_some() || self.refresh.is_some() || self.cadence.is_some()
    }

    // ------------------------------------------------------------ [EPG] guide

    /// [EPG] Drains the live schedule collector once a stream has started, so
    /// the watched mux stays fresh with no retune and no stream disturbance.
    /// The C collector dedupes repeats; the cursor makes each poll incremental.
    fn drain_live_guide(&mut self) {
        let Some((band, freq_hz)) = self.shared.live_focus_band() else {
            return;
        };
        for _ in 0..8 {
            let since = self.guide_since;
            let batch = match self.device().live_guide(since, xit_sys::GUIDE_MAX_EVENTS) {
                Ok(batch) => batch,
                Err(error) => {
                    self.log
                        .debug(&format!("live guide poll failed: {}", error.message()));
                    return;
                }
            };
            if batch.events.is_empty() {
                return;
            }
            let count = batch.events.len();
            if let Some(msg) = guide_ring_saturation_warning("live", count, None, freq_hz) {
                self.log.error(&format!("warn: {msg}"));
            }
            self.shared.merge_guide(&band, freq_hz, &batch.events);
            self.guide_since = batch.last_seq;
            if count < xit_sys::GUIDE_MAX_EVENTS {
                return;
            }
        }
    }

    // -------------------------------------------------------- [EPG] recording

    /// [RECLOCK] The refusal a tuner-stealing request gets while a recording
    /// is in state `recording`. `None` when the tuner is free.
    fn recording_refusal(&self) -> Option<JobResult> {
        self.shared
            .active_recording()
            .map(|entry| JobResult::RecordingInProgress {
                id: entry.id,
                end: entry.end,
                title: entry.title,
            })
    }

    /// [RECLOCK] The actor's idle-wait cap. Without it an idle tuner sleeps
    /// until the next HTTP request, so a reservation never fires and a
    /// conversion child is never reaped. The wait is always bounded because a
    /// reservation is created by an HTTP thread, not by a job.
    fn idle_wait(&self) -> Option<Duration> {
        /* A reservation is created by an HTTP thread, not by a job, so the
         * actor's channel wait is never woken by it. The wait must therefore
         * always be bounded: 250 ms while recording work exists, 1 s otherwise
         * (the reservation then fires within one second of its start). */
        if self.converter.is_some()
            || self.detector.is_some()
            || self.shared.recording_has_pending()
        {
            Some(Duration::from_millis(250))
        } else {
            Some(Duration::from_secs(1))
        }
    }

    /// [EPG] The recording policy tick: the one active recording's end, the
    /// one conversion slot, and any reservation whose window just opened.
    /// It never runs while a scan/refresh owns the tuner, and it never retunes
    /// for guide collection.
    fn recording_tick(&mut self) {
        if Instant::now() < self.next_record_tick {
            return;
        }
        self.next_record_tick = Instant::now() + Duration::from_millis(250);
        self.poll_recording();
        self.poll_conversion();
        // [T6] Recordings always win: preempt an active cadence run before
        // checking job_active() when a reservation is due or within lead_secs.
        if self.cadence.is_some()
            && (!self.shared.recording_due().is_empty()
                || self.shared.recording_has_within(self.guide_lead_secs))
        {
            self.preempt_cadence("recording");
        }
        if self.job_active() {
            return;
        }
        self.shared.recording_mark_ended();
        for entry in self.shared.recording_due() {
            self.begin_recording(entry);
        }
    }

    /// [EPG] Boot recovery: past reservations become missed, a live window is
    /// started late by the first policy tick, dead live states are corrected.
    fn recording_boot(&mut self) {
        let late = self.shared.recording_recover();
        if self.shared.ingest_sweep_enabled() {
            self.shared.ingest_sweep_once(&self.log);
        }
        if !late.is_empty() {
            self.log.info(&format!(
                "recordings: {} reservation(s) are already live; starting them late",
                late.len()
            ));
        }
    }

    fn poll_recording(&mut self) {
        let Some(recorder) = self.recorder.as_ref() else {
            return;
        };
        let now = scan::now_unix();
        if now > recorder.end.saturating_add(recordings::OVERRUN_SECS + 10) {
            recorder.stop.store(true, Ordering::Relaxed);
        }
        if recorder.take_outcome().is_none() && !recorder.finished() {
            return;
        }
        let mut recorder = match self.recorder.take() {
            Some(recorder) => recorder,
            None => return,
        };
        if let Some(join) = recorder.join.take() {
            let _ = join.join();
        }
        let outcome = recorder
            .take_outcome()
            .unwrap_or_else(|| recordings::Outcome::Failed("the writer vanished".to_string()));
        let bytes = if recorder.sink.is_local() {
            std::fs::metadata(&recorder.path)
                .map(|metadata| metadata.len())
                .unwrap_or(0)
        } else {
            recorder.bytes.lock().map(|slot| *slot).unwrap_or_default()
        };
        let state = match &outcome {
            recordings::Outcome::Completed => recordings::State::Recorded,
            recordings::Outcome::DiskFull => recordings::State::DiskFull,
            recordings::Outcome::StreamEnded => recordings::State::Interrupted,
            recordings::Outcome::Failed(_) => recordings::State::Interrupted,
        };
        /* [CMINC] Finalize the streaming analysis before the entry becomes
         * `recorded`: conversion must consume final ranges without re-running
         * batch detection, and a failure must be visible in the index first. */
        self.finish_incremental(&recorder.id, &recorder.path, state);
        let (state, reason) = match outcome {
            recordings::Outcome::Completed => (recordings::State::Recorded, None),
            recordings::Outcome::DiskFull => (
                recordings::State::DiskFull,
                Some(
                    "free space fell below the 10 GiB floor; the partial file is kept".to_string(),
                ),
            ),
            recordings::Outcome::StreamEnded => (
                recordings::State::Interrupted,
                Some("the stream ended underneath the recording (viewer stop or tune)".to_string()),
            ),
            recordings::Outcome::Failed(message) => (recordings::State::Interrupted, Some(message)),
        };
        self.shared.recording_files(
            &recorder.id,
            Some(recorder.sink.locator(&recorder.id, &recorder.path)),
            Some(recorder.filter.clone()),
            Some(bytes),
            None,
            None,
            None,
        );
        self.shared
            .recording_transition(&recorder.id, state, reason.clone());
        self.log.info(&format!(
            "recording {} finished: state={} bytes={}",
            recorder.id,
            state.as_str(),
            bytes
        ));
        if !recorder.sink.is_local() {
            if let Some(api) = &self.record_api {
                let ok = state == recordings::State::Recorded;
                if let Err(err) = recordings::notify_push_finish(
                    api,
                    &recorder.id,
                    ok,
                    bytes,
                    reason.as_deref(),
                ) {
                    self.log.error(&format!(
                        "recording {}: push finish notify to {api} failed: {err}",
                        recorder.id
                    ));
                }
            }
        }
        if recorder.owns_stream && self.shared.is_streaming() {
            let _ = self.stop_stream("recording");
        }
        if state == recordings::State::Recorded && recorder.sink.is_local() {
            self.start_conversion(&recorder.id);
        }
    }

    /// [EPG] Starts one due reservation under the v1 conflict policy.
    fn begin_recording(&mut self, entry: recordings::Entry) {
        /* One tuner, one recorder: a second reservation that comes due while
         * the first is still capturing stays `reserved` and starts on a later
         * tick (late if its window already opened). Overwriting the active
         * recorder would leak its hub client and its thread. */
        if self.recorder.is_some() {
            return;
        }
        let now = scan::now_unix();
        if entry.end <= now {
            self.shared.recording_transition(
                &entry.id,
                recordings::State::Missed,
                Some("the window ended before a free tuner".to_string()),
            );
            return;
        }
        let floor = recordings::disk_floor_bytes(&self.record_sink);
        if recordings::disk_below_floor_for(recordings::free_bytes(&self.recordings_dir), floor) {
            self.shared.recording_transition(
                &entry.id,
                recordings::State::DiskFull,
                Some(if self.record_sink.is_local() {
                    "free space is below the 10 GiB floor at air time".to_string()
                } else {
                    "free space is below the 64 MiB state floor at air time".to_string()
                }),
            );
            return;
        }
        let band = if entry.band == "isdb-t" {
            Band::Terrestrial
        } else {
            Band::Satellite
        };
        let same_mux = self
            .shared
            .live_focus_band()
            .map(|(band, freq_hz)| band == entry.band && freq_hz == entry.freq_hz)
            .unwrap_or(false);
        let mut owns_stream = false;
        if self.shared.is_streaming() {
            /* [RECLOCK] THE RECORDING TAKES THE TUNER. A stream on another mux
             * is retuned to the recording's mux; its viewers keep their
             * connection and follow the channel. Same mux is a plain fan-out. */
            if !same_mux {
                match self.retune_for_recording(band, entry.freq_hz) {
                    Ok(()) => {
                        self.log.info(&format!(
                            "recording {} retuned the tuner from the live mux to {} Hz; viewers follow",
                            entry.id, entry.freq_hz
                        ));
                    }
                    Err(message) => {
                        self.shared.recording_transition(
                            &entry.id,
                            recordings::State::Missed,
                            Some(message),
                        );
                        return;
                    }
                }
            }
        } else {
            if !matches!(self.run_tune(band, entry.freq_hz), JobResult::Tune(Ok(_))) {
                self.shared.recording_transition(
                    &entry.id,
                    recordings::State::Missed,
                    Some("the tuner could not tune to the event's mux".to_string()),
                );
                return;
            }
            if !matches!(self.stream_start(), JobResult::StreamStart(Ok(()))) {
                let _ = self.stop_stream("recording");
                self.shared.recording_transition(
                    &entry.id,
                    recordings::State::Missed,
                    Some("the stream could not start for the recording".to_string()),
                );
                return;
            }
            owns_stream = true;
        }
        let pids = self
            .shared
            .recording_pids(&entry.band, entry.freq_hz, entry.service_id);
        let (filter, selection) = match pids {
            Some(set) => ("service", Some(set)),
            None => ("mux", None),
        };
        let token = match self.hub.register(selection) {
            Ok(token) => token,
            Err(_) => {
                if owns_stream {
                    let _ = self.stop_stream("recording");
                }
                self.shared.recording_transition(
                    &entry.id,
                    recordings::State::Missed,
                    Some("the stream stopped before the recorder attached".to_string()),
                );
                return;
            }
        };
        let path = self.recordings_dir.join(format!("{}.ts", entry.id));
        self.shared.recording_files(
            &entry.id,
            Some(self.record_sink.locator(&entry.id, &path)),
            Some(filter.to_string()),
            None,
            None,
            None,
            None,
        );
        let stop = Arc::new(AtomicBool::new(false));
        let outcome = Arc::new(Mutex::new(None));
        let bytes = Arc::new(Mutex::new(0u64));
        let join = recordings::spawn_recorder(
            entry.id.clone(),
            Arc::clone(&self.hub),
            token,
            self.record_sink.clone(),
            path.clone(),
            entry.end,
            self.recordings_dir.clone(),
            Arc::clone(&stop),
            Arc::clone(&outcome),
            Arc::clone(&bytes),
        );
        self.recorder = Some(recordings::Recorder {
            id: entry.id.clone(),
            path: path.clone(),
            token,
            stop,
            outcome,
            join: Some(join),
            owns_stream,
            end: entry.end,
            filter: filter.to_string(),
            sink: self.record_sink.clone(),
            bytes: Arc::clone(&bytes),
        });
        self.shared
            .recording_transition(&entry.id, recordings::State::Recording, None);
        if entry.cm_policy == recordings::CmPolicy::Cut && self.record_sink.is_local() {
            self.start_incremental(&entry.id, &path);
        } else if !self.record_sink.is_local() {
            if let Some(api) = &self.record_api {
                if let Err(err) = recordings::notify_push_start(api, &entry) {
                    self.log.error(&format!(
                        "recording {}: push start notify to {api} failed: {err}",
                        entry.id
                    ));
                }
            }
        }
        if entry.late || now > entry.start.saturating_add(recordings::LATE_AFTER_SECS) {
            self.shared.recording_mark_late(&entry.id);
        }
        self.log.info(&format!(
            "recording {} started: {} filter={} live={}",
            entry.id, entry.title, filter, !owns_stream
        ));
    }

    /// [CMINC] Starts the streaming analyzer for a live recording. It only
    /// reads the growing TS, so the writer is never delayed; a `keep` entry
    /// never starts one (the brief forbids wasted compute).
    fn start_incremental(&mut self, id: &str, path: &std::path::Path) {
        if self.incremental.is_some() {
            return;
        }
        self.shared.recording_analysis(id, "running", None);
        let workdir = self.recordings_dir.join(format!(".cminc-{id}"));
        let job = crate::cminc::spawn(
            id.to_string(),
            path.to_path_buf(),
            workdir,
            self.record_cmd.clone(),
        );
        self.log.info(&format!(
            "recording {id}: incremental CM analysis started (nice -n 10)"
        ));
        self.incremental = Some(job);
    }

    /// [CMINC] Finalizes the streaming analyzer at recording stop, before the
    /// entry becomes `recorded` and before conversion is scheduled. On any
    /// failure the index says so and the existing batch detector takes over.
    fn finish_incremental(&mut self, id: &str, path: &std::path::Path, state: recordings::State) {
        let Some(job) = self.incremental.take() else {
            return;
        };
        if state != recordings::State::Recorded {
            job.abort();
            return;
        }
        let duration = match recordings::probe_duration(path, &self.ffprobe) {
            Ok(duration) => duration,
            Err(error) => {
                job.abort();
                self.shared.recording_analysis(
                    id,
                    "failed",
                    Some(format!("the TS duration was unavailable: {error}")),
                );
                self.log.error(&format!(
                    "recording {id}: incremental analysis could not probe the TS ({error}); \
                     batch detection will run"
                ));
                return;
            }
        };
        match job.finish(
            duration,
            crate::cminc::FINALIZE_GRACE + Duration::from_secs(5),
        ) {
            Ok(detection) => {
                let count = detection.ranges.len();
                self.shared
                    .recording_cm(id, Some(detection.ranges), None, None);
                self.shared.recording_analysis(id, "done", None);
                self.log.info(&format!(
                    "recording {id}: incremental CM analysis done: {} ({} range(s))",
                    detection.evidence, count
                ));
            }
            Err(message) => {
                self.shared.recording_analysis(
                    id,
                    "failed",
                    Some(format!("incremental analysis failed: {message}")),
                );
                self.log.error(&format!(
                    "recording {id}: incremental CM analysis failed ({message}); \
                     falling back to batch detection"
                ));
            }
        }
    }

    /// [CMCUT] Starts the detector for one finished TS. The thread does all
    /// ffmpeg work; the actor only polls it, so HTTP and the live pump are
    /// never blocked by a multi-minute analysis.
    fn start_detection(&mut self, id: &str) {
        if self.detector.is_some() || self.converter.is_some() {
            return;
        }
        let Some(entry) = self.shared.recording_entry(id) else {
            return;
        };
        if entry.state != recordings::State::Recorded
            || entry.cm_ranges.is_some()
            || entry.cm_policy == recordings::CmPolicy::Keep
        {
            return;
        }
        let Some(ts_text) = entry.ts_path.clone() else {
            return;
        };
        let ts = std::path::PathBuf::from(&ts_text);
        if !ts.is_file() {
            self.shared.recording_cm(
                id,
                Some(Vec::new()),
                Some("skipped".to_string()),
                Some("the recorded TS is missing; nothing to detect".to_string()),
            );
            return;
        }
        let workdir = self.recordings_dir.join(format!(".cmdet-{id}"));
        let job = crate::cmdet::spawn(
            id.to_string(),
            ts,
            workdir,
            self.record_cmd.clone(),
            self.cmdet_cmd.clone(),
        );
        self.log.info(&format!(
            "recording {id}: CM detection started{}",
            if self.cmdet_cmd.is_some() {
                " (external detector)"
            } else {
                ""
            }
        ));
        self.detector = Some(job);
    }

    /// [CMCUT] Polls the one detection job. A failure is not fatal: the entry
    /// gets `cm_ranges: []` and `cm_cut: "skipped"` with the reason, and the
    /// next tick starts today's full conversion.
    fn poll_detection(&mut self) {
        let Some(job) = self.detector.as_ref() else {
            return;
        };
        let timed_out =
            job.started.elapsed() > Duration::from_secs(crate::cmdet::DETECTION_TIMEOUT_SECS);
        if !job.finished() && !timed_out {
            return;
        }
        let job = self.detector.take().expect("checked above");
        let id = job.id.clone();
        if !job.finished() {
            /* The thread's own per-pass deadlines are shorter than this one;
             * dropping the handle detaches a thread that is already unwinding
             * rather than blocking the actor on join. */
            self.shared.recording_cm(
                &id,
                Some(Vec::new()),
                Some("skipped".to_string()),
                Some("CM detection timed out; full conversion".to_string()),
            );
            self.log.error(&format!(
                "recording {id}: CM detection timed out; falling back to the full conversion"
            ));
            return;
        }
        let result = job.take_result();
        let _ = job.join.join();
        match result {
            Some(Ok(detection)) => {
                let count = detection.ranges.len();
                self.shared
                    .recording_cm(&id, Some(detection.ranges), None, None);
                self.log.info(&format!(
                    "recording {id}: CM detection finished: {} ({} range(s))",
                    detection.evidence, count
                ));
            }
            Some(Err(message)) => {
                self.shared.recording_cm(
                    &id,
                    Some(Vec::new()),
                    Some("skipped".to_string()),
                    Some(format!("CM detection failed: {message}")),
                );
                self.log.error(&format!(
                    "recording {id}: CM detection failed: {message}; full conversion"
                ));
            }
            None => {
                self.shared.recording_cm(
                    &id,
                    Some(Vec::new()),
                    Some("skipped".to_string()),
                    Some("CM detection produced no result; full conversion".to_string()),
                );
                self.log
                    .error(&format!("recording {id}: CM detection produced no result"));
            }
        }
    }

    /// [EPG] Starts the MP4 conversion for a finished TS (one slot, low
    /// priority, never on the stream path).
    ///
    /// [CMCUT] When detection produced ranges, the encode trims the programme
    /// segments and concatenates them in one filter graph; otherwise it is
    /// exactly today's full conversion and the index says why.
    fn start_conversion(&mut self, id: &str) {
        if self.converter.is_some() || self.detector.is_some() {
            return; /* the next poll picks the oldest `recorded` entry */
        }
        let Some(entry) = self.shared.recording_entry(id) else {
            return;
        };
        if entry.state != recordings::State::Recorded {
            return;
        }
        let Some(ts_text) = entry.ts_path.clone() else {
            return;
        };
        let ts = std::path::PathBuf::from(&ts_text);
        if !ts.is_file() {
            self.shared.recording_transition(
                id,
                recordings::State::ConversionFailed,
                Some("the recorded TS is missing; nothing to convert".to_string()),
            );
            return;
        }
        let keep = entry.cm_policy == recordings::CmPolicy::Keep;
        let ranges = if keep {
            Vec::new()
        } else {
            let Some(ranges) = entry.cm_ranges.clone() else {
                /* Detection has not run yet: start it instead of guessing. */
                self.start_detection(id);
                return;
            };
            ranges
        };
        let mp4 = self.recordings_dir.join(format!("{id}.mp4"));
        let log_path = self.recordings_dir.join(format!("{id}.convert.log"));
        let log_file = std::fs::File::create(&log_path).ok();
        let words = crate::hls::split_command(&self.record_cmd);
        if words.is_empty() {
            self.shared.recording_transition(
                id,
                recordings::State::ConversionFailed,
                Some("no conversion command is configured; the TS is kept".to_string()),
            );
            return;
        }
        let mut cut_segments: Vec<(f64, f64)> = Vec::new();
        let mut cut_reason: Option<String> = None;
        if !keep {
            if ranges.is_empty() {
                /* Preserve a detection-failure reason; only a clean detector run
                 * with no ranges is `no_cm_ranges`. */
                if entry.cm_cut_reason.is_none() {
                    cut_reason = Some("no_cm_ranges".to_string());
                }
            } else {
                match recordings::probe_duration(&ts, &self.ffprobe) {
                    Ok(duration) => {
                        cut_segments = crate::cmdet::programme_segments(duration, &ranges);
                        let expected: f64 = cut_segments.iter().map(|(s, e)| e - s).sum();
                        if cut_segments.is_empty() || expected <= 0.5 {
                            cut_segments.clear();
                            cut_reason = Some("no_programme_segments".to_string());
                        }
                    }
                    Err(message) => {
                        cut_reason = Some(format!("ts_duration_unavailable: {message}"));
                    }
                }
            }
        }
        let cutting = !cut_segments.is_empty();
        if keep {
            /* [CMINC] `keep` is a policy, not a detection result: the index
             * must say the complete programme was saved on purpose. */
            self.shared
                .recording_cm(id, None, Some("kept".to_string()), None);
        } else if !cutting {
            self.shared
                .recording_cm(id, None, Some("skipped".to_string()), cut_reason);
        }
        let mut command = Command::new("nice");
        command.arg("-n").arg("10").arg(&words[0]);
        for word in &words[1..] {
            command.arg(word);
        }
        if cutting {
            command.args(recordings::conversion_args_cut(&ts, &mp4, &cut_segments));
        } else {
            command.args(recordings::conversion_args(&ts, &mp4));
        }
        if let Some(file) = log_file {
            if let Ok(clone) = file.try_clone() {
                command.stdout(std::process::Stdio::from(clone));
            }
            command.stderr(std::process::Stdio::from(file));
        }
        match command.spawn() {
            Ok(child) => {
                self.shared.recording_transition(
                    id,
                    recordings::State::Converting,
                    Some(if cutting {
                        format!("cutting {} CM range(s) to MP4 (VAAPI)", ranges.len())
                    } else if keep {
                        "converting to MP4 (VAAPI, CM kept)".to_string()
                    } else {
                        "converting to MP4 (VAAPI)".to_string()
                    }),
                );
                self.shared.recording_files(
                    id,
                    None,
                    None,
                    None,
                    Some(mp4.to_string_lossy().into_owned()),
                    None,
                    None,
                );
                let expected = cutting.then(|| {
                    cut_segments
                        .iter()
                        .map(|(start, end)| end - start)
                        .sum::<f64>()
                });
                self.converter = Some(ActiveConversion {
                    id: id.to_string(),
                    child,
                    started: Instant::now(),
                    mp4,
                    ts,
                    cut: cutting,
                    expected,
                    kept: keep,
                });
                self.log.info(&format!(
                    "recording {id}: conversion started{}",
                    if cutting { " (CM cut)" } else { "" }
                ));
            }
            Err(error) => {
                self.shared.recording_transition(
                    id,
                    recordings::State::ConversionFailed,
                    Some(format!(
                        "conversion could not start: {error}; the TS is kept"
                    )),
                );
                self.log.error(&format!(
                    "recording {id}: conversion could not start: {error}"
                ));
            }
        }
    }

    fn try_adopt_mp4(&self, entry: &recordings::Entry) -> bool {
        let is_reg = |p: &std::path::Path| {
            std::fs::symlink_metadata(p)
                .map(|m| m.file_type().is_file())
                .unwrap_or(false)
        };
        let candidate = entry
            .mp4_path
            .as_deref()
            .map(std::path::PathBuf::from)
            .filter(|p| is_reg(p))
            .or_else(|| {
                let fallback = self.recordings_dir.join(format!("{}.mp4", entry.id));
                is_reg(&fallback).then_some(fallback)
            });
        let Some(mp4_path) = candidate else {
            return false;
        };
        let ts_ok = entry
            .ts_path
            .as_deref()
            .map(std::path::Path::new)
            .filter(|p| is_reg(p));
        let Some(ts_path) = ts_ok else {
            self.shared.recording_transition(
                &entry.id,
                recordings::State::ConversionFailed,
                Some("the recorded TS is missing; nothing to convert".to_string()),
            );
            return true;
        };
        let ts_duration = match recordings::probe_duration(ts_path, &self.ffprobe) {
            Ok(d) => d,
            Err(err) => {
                let reason = format!(
                    "an existing MP4 did not verify (TS probe failed: {err}); both files are kept"
                );
                self.shared.recording_transition(
                    &entry.id,
                    recordings::State::ConversionFailed,
                    Some(reason.clone()),
                );
                self.log
                    .error(&format!("recording {}: {reason}", entry.id));
                return true;
            }
        };
        let mut expected = vec![ts_duration];
        if entry.cm_policy == recordings::CmPolicy::Cut {
            if let Some(ranges) = entry.cm_ranges.as_deref().filter(|r| !r.is_empty()) {
                let segs = crate::cmdet::programme_segments(ts_duration, ranges);
                let cut_dur: f64 = segs.iter().map(|(s, e)| (e - s).max(0.0)).sum();
                if cut_dur > 0.5 {
                    expected.push(cut_dur);
                }
            }
        }
        match recordings::verify_adopted_mp4(&mp4_path, &self.ffprobe, &expected) {
            Ok((duration, match_idx)) => {
                let bytes = std::fs::metadata(&mp4_path).map(|m| m.len()).unwrap_or(0);
                let cm_cut = if entry.cm_policy == recordings::CmPolicy::Keep {
                    "kept"
                } else if match_idx == 1 {
                    "applied"
                } else {
                    "skipped"
                };
                self.shared.recording_adopt(
                    &entry.id,
                    mp4_path.to_string_lossy().into_owned(),
                    bytes,
                    cm_cut.to_string(),
                    "existing MP4 adopted".to_string(),
                );
                let _ = std::fs::remove_file(ts_path);
                self.log.info(&format!(
                    "recording {}: adopted existing MP4 ({bytes} bytes, {duration:.1} s)",
                    entry.id
                ));
            }
            Err(err) => {
                let reason = format!("an existing MP4 did not verify ({err}); both files are kept");
                self.shared.recording_transition(
                    &entry.id,
                    recordings::State::ConversionFailed,
                    Some(reason.clone()),
                );
                self.log
                    .error(&format!("recording {}: {reason}", entry.id));
            }
        }
        true
    }

    fn poll_conversion(&mut self) {
        /* [PIPORT] A TCP sink has no local TS: the X390 owns analysis and
         * conversion once the bytes land there. */
        if !self.record_sink.is_local() {
            return;
        }
        self.poll_detection();
        if self.detector.is_some() {
            return;
        }
        /* The one conversion slot: a `recorded` entry left by a previous
         * process (or queued behind another job) starts here. */
        if self.converter.is_none() {
            if let Some(entry) = self.shared.recording_next_conversion() {
                if self.try_adopt_mp4(&entry) {
                    return;
                }
                if entry.cm_ranges.is_none() && entry.cm_policy != recordings::CmPolicy::Keep {
                    self.start_detection(&entry.id);
                } else {
                    self.start_conversion(&entry.id);
                }
            }
        }
        let Some(active) = self.converter.as_mut() else {
            return;
        };
        let mut kill = false;
        let status = match active.child.try_wait() {
            Ok(status) => status,
            Err(_) => {
                kill = true;
                None
            }
        };
        if status.is_none()
            && active.started.elapsed() > Duration::from_secs(recordings::CONVERSION_TIMEOUT_SECS)
        {
            kill = true;
        }
        if kill {
            let _ = active.child.kill();
            let _ = active.child.wait();
        }
        let finished = kill || status.is_some();
        if !finished {
            return;
        }
        let active = self.converter.take().expect("checked above");
        let success = !kill && status.is_some_and(|status| status.success());
        if !success {
            let _ = std::fs::remove_file(&active.mp4);
            if active.cut {
                self.shared.recording_cm(
                    &active.id,
                    None,
                    Some("skipped".to_string()),
                    Some("the cut conversion failed; the TS is kept".to_string()),
                );
            }
            self.shared.recording_transition(
                &active.id,
                recordings::State::ConversionFailed,
                Some(format!(
                    "conversion failed ({}); the TS is kept and stays playable",
                    if kill {
                        "timed out or could not be reaped"
                    } else {
                        "ffmpeg exited non-zero"
                    }
                )),
            );
            self.log.error(&format!(
                "recording {}: conversion failed; TS kept at {}",
                active.id,
                active.ts.display()
            ));
            return;
        }
        let verified = if active.cut {
            match active.expected {
                Some(expected) => recordings::verify_cut_mp4(&active.mp4, &self.ffprobe, expected)
                    .map(|(mode, _duration)| mode),
                None => Err("the cut has no expected duration".to_string()),
            }
        } else {
            recordings::verify_mp4(&active.mp4, &self.ffprobe)
        };
        match verified {
            Ok(mode) => {
                let bytes = std::fs::metadata(&active.mp4)
                    .map(|metadata| metadata.len())
                    .unwrap_or(0);
                self.shared.recording_files(
                    &active.id,
                    None,
                    None,
                    None,
                    Some(active.mp4.to_string_lossy().into_owned()),
                    Some(bytes),
                    Some(mode.clone()),
                );
                self.shared.recording_cm(
                    &active.id,
                    None,
                    Some(
                        if active.kept {
                            "kept"
                        } else if active.cut {
                            "applied"
                        } else {
                            "skipped"
                        }
                        .to_string(),
                    ),
                    None,
                );
                self.shared
                    .recording_transition(&active.id, recordings::State::Ready, None);
                /* Only a verified MP4 deletes the TS (addendum 3). */
                let _ = std::fs::remove_file(&active.ts);
                self.log.info(&format!(
                    "recording {}: ready MP4 {} bytes (verified by {mode}{})",
                    active.id,
                    bytes,
                    if active.cut { ", CM cut" } else { "" }
                ));
            }
            Err(message) => {
                let _ = std::fs::remove_file(&active.mp4);
                if active.cut {
                    self.shared.recording_cm(
                        &active.id,
                        None,
                        Some("skipped".to_string()),
                        Some(format!("cut MP4 verification failed: {message}")),
                    );
                }
                self.shared.recording_transition(
                    &active.id,
                    recordings::State::ConversionFailed,
                    Some(format!("{message}; the TS is kept and stays playable")),
                );
                self.log.error(&format!(
                    "recording {}: MP4 verification failed: {message}",
                    active.id
                ));
            }
        }
    }

    /// [FIX5] True while a refresh is queued/running.
    fn refresh_active(&self) -> bool {
        self.refresh.is_some()
    }

    /// The open device context. The actor loop and every job run only while the
    /// context exists; only [`Owner::recover`] removes it, and it either puts a
    /// fresh one back or fails the job that called it.
    fn device(&mut self) -> &mut XitCtx {
        self.ctx
            .as_mut()
            .expect("the owner holds an open device context")
    }

    /// Executes every queued job without blocking; true means "stop".
    fn drain(&mut self, receiver: &Receiver<Envelope>) -> bool {
        loop {
            match receiver.try_recv() {
                Ok(envelope) => {
                    if self.execute(envelope) {
                        return true;
                    }
                }
                Err(TryRecvError::Empty) => return false,
                Err(TryRecvError::Disconnected) => return true,
            }
        }
    }

    /// Waits for one message (`None` waits forever); true means "stop".
    fn wait(&mut self, receiver: &Receiver<Envelope>, timeout: Option<Duration>) -> bool {
        let envelope = match timeout {
            Some(timeout) => match receiver.recv_timeout(timeout) {
                Ok(envelope) => envelope,
                Err(RecvTimeoutError::Timeout) => return false,
                Err(RecvTimeoutError::Disconnected) => return true,
            },
            None => match receiver.recv() {
                Ok(envelope) => envelope,
                Err(_) => return true,
            },
        };
        self.execute(envelope)
    }

    /// Executes one message; true means "stop".
    fn execute(&mut self, envelope: Envelope) -> bool {
        match envelope.message {
            Message::Shutdown => {
                if self.shared.is_streaming() {
                    self.stop_for_shutdown();
                }
                true
            }
            Message::Job(job) => {
                let name = job.name();
                let stop = matches!(job, Job::StreamStop);
                let result = self.run_job(job);
                if stop {
                    self.stop_watch.served();
                }
                self.publish_health(&result);
                self.publish_descramble();
                // [INVESTIGATE] The caller's bound is not a cancellation: when
                // it expires, `post` drops the receiver and the actor's reply
                // has nowhere to go. Say so, instead of logging a success the
                // operator never saw (the 05:33 tune-recovery episode).
                if envelope.reply.send(result).is_err() {
                    self.log.error(&format!(
                        "the {name} job finished after its caller's wait bound expired; its outcome is recorded in /api/status"
                    ));
                }
                false
            }
        }
    }

    /// Publishes the external decoder's current state after a pump turn or job.
    fn publish_descramble(&mut self) {
        publish_decoder_status(
            &self.shared,
            self.target.decoder.as_deref(),
            self.decoder.is_some(),
            self.decoder_input_bytes,
            self.decoder_output_bytes,
            self.descramble_error.as_deref(),
        );
    }

    fn stop_decoder(&mut self) {
        if let Some(decoder) = self.decoder.take() {
            decoder.stop();
        }
    }

    fn handle_decoder_error(&mut self, message: String) {
        self.log.error(&format!("decoder error: {message}"));
        self.stop_decoder();
        let _ = self.device().stream_stop();
        self.start_heal = None;
        let dropped = self.refresh_dropped();
        self.hub.end_run();
        self.shared.clear_live_services();
        self.live_thumb.clear();
        self.live_thumb_spawned = false;
        self.descramble_error = Some(message.clone());
        self.publish_descramble();
        self.shared
            .record_stream_stopped("decoder_error", dropped, Some(message));
    }

    /// [INVESTIGATE] The reason the actor must replace the device context
    /// before any further device work, if one is pending.
    ///
    /// An overdue `StreamStop` is included even when a late stop would still
    /// return OK: the only way the reply bound can expire is that the single
    /// device lane was held by refresh/scan work, and the 2026-11-13 bench
    /// showed that the stream chain can be left unable to complete after such
    /// a transition. A context replacement is the bounded way out.
    fn teardown_reason(&mut self) -> Option<String> {
        if self.stop_watch.take_overdue() {
            self.stop_recovery = Some(
                "the stream stop request exceeded its 5 s reply bound before the actor could start it"
                    .to_string(),
            );
        }
        self.stop_recovery.take()
    }

    /// [INVESTIGATE] Records a stop/start failure that requires a bounded
    /// teardown at the actor's next safe turn.
    fn require_teardown(&mut self, reason: String) {
        match &self.stop_recovery {
            Some(existing) => self.stop_recovery = Some(format!("{existing}; {reason}")),
            None => self.stop_recovery = Some(reason),
        }
    }

    /// [INVESTIGATE] Takes the pending stop-recovery reason without consulting
    /// the cross-thread overdue flag (used after `drain`).
    fn take_stop_recovery(&mut self) -> Option<String> {
        self.stop_recovery.take()
    }

    /// Bounded teardown: abort the job that owned the tuner, end the stream
    /// bookkeeping honestly, and replace the device context (a USB reset +
    /// settle + fresh open/init on the real backend).
    fn escalate_teardown(&mut self, reason: &str) {
        let was_streaming = self.shared.is_streaming();
        let dropped = if self.ctx.is_some() {
            self.refresh_dropped()
        } else {
            0
        };
        if self.scan.take().is_some() || self.refresh.take().is_some() {
            self.shared
                .scan_job_fail(format!("device recovery: {reason}"));
        }
        if was_streaming {
            self.start_heal = None;
            self.hub.end_run();
            self.shared.clear_live_services();
            self.live_thumb.clear();
            self.live_thumb_spawned = false;
            self.shared
                .record_stream_stopped("device_error", dropped, Some(reason.to_string()));
        }
        self.log.error(&format!(
            "bounded teardown: {reason}; replacing the device context"
        ));
        match self.recover(reason) {
            Ok(()) => self
                .log
                .info("bounded teardown: the device context was replaced"),
            Err(failure) => {
                self.log.error(&format!(
                    "bounded teardown: recovery failed: {}",
                    failure.describe()
                ));
                self.shared.set_opened(false);
                self.shared.set_initialised(false);
                self.shared.set_disconnected(true);
                self.shared.record_last_error(Some(failure.message.clone()));
            }
        }
    }

    /// One pump turn: `stream_read`, pipe through `--decoder` if set, offer to
    /// the hub, refresh the counters. Returns true when the turn moved bytes or
    /// ended the run; a no-data turn returns false so the caller can idle
    /// briefly instead of spinning on a device that yields nothing without
    /// timing out.
    fn turn(&mut self) -> bool {
        let ctx = self
            .ctx
            .as_mut()
            .expect("the owner holds an open device context");
        let result = ctx.stream_read(&mut self.pump.buffer, STREAM_READ_TIMEOUT_MS);
        match result {
            Ok(0) => self.drain_decoder_idle(),
            Ok(read) => {
                if self.decoder.is_some() {
                    let feed_res = self
                        .decoder
                        .as_mut()
                        .expect("checked is_some")
                        .feed(&self.pump.buffer[..read]);
                    if let Err(err) = feed_res {
                        self.handle_decoder_error(err);
                        return true;
                    }
                    self.decoder_input_bytes += read as u64;
                    let drain_res = self
                        .decoder
                        .as_mut()
                        .expect("checked is_some")
                        .drain_output();
                    match drain_res {
                        Ok(chunks) => {
                            for chunk in chunks {
                                self.decoder_output_bytes += chunk.len() as u64;
                                self.shared.record_stream_data();
                                self.hub.offer(&chunk);
                                self.harvest_live_thumb_slice(&chunk);
                            }
                            self.refresh_dropped();
                            self.publish_descramble();
                            true
                        }
                        Err(err) => {
                            self.handle_decoder_error(err);
                            true
                        }
                    }
                } else {
                    self.shared.record_stream_data();
                    self.hub.offer(&self.pump.buffer[..read]);
                    self.harvest_live_thumb(read);
                    self.refresh_dropped();
                    self.publish_descramble();
                    true
                }
            }
            Err(error) => {
                // A Timeout is the normal idle turn, not an error. Anything
                // else while the server still believes the stream runs means
                // the device side ended it (amendment A4.3).
                if status_is(&error, Status::Timeout) {
                    self.refresh_dropped();
                    return self.drain_decoder_idle();
                }
                self.log.error(&format!("stream ended: {error}"));
                self.stop_decoder();
                self.start_heal = None;
                let dropped = self.refresh_dropped();
                self.hub.end_run();
                self.shared.clear_live_services();
                self.live_thumb.clear();
                self.live_thumb_spawned = false;
                let message = abi_message(&error);
                self.shared
                    .record_stream_stopped("device_error", dropped, message);
                true
            }
        }
    }

    fn drain_decoder_idle(&mut self) -> bool {
        let Some(decoder) = self.decoder.as_mut() else {
            return false;
        };
        match decoder.drain_output() {
            Ok(chunks) => {
                if chunks.is_empty() {
                    return false;
                }
                for chunk in chunks {
                    self.decoder_output_bytes += chunk.len() as u64;
                    self.shared.record_stream_data();
                    self.hub.offer(&chunk);
                    self.harvest_live_thumb_slice(&chunk);
                }
                self.refresh_dropped();
                self.publish_descramble();
                true
            }
            Err(err) => {
                self.handle_decoder_error(err);
                true
            }
        }
    }

    /// Keeps the first [`LIVE_THUMB_TS_BYTES`] of the live pump's output.
    fn harvest_live_thumb(&mut self, read: usize) {
        if self.live_thumb_spawned || self.live_thumb.len() >= LIVE_THUMB_TS_BYTES {
            return;
        }
        let take = read.min(LIVE_THUMB_TS_BYTES - self.live_thumb.len());
        self.live_thumb.extend_from_slice(&self.pump.buffer[..take]);
    }

    fn harvest_live_thumb_slice(&mut self, data: &[u8]) {
        if self.live_thumb_spawned || self.live_thumb.len() >= LIVE_THUMB_TS_BYTES {
            return;
        }
        let take = data.len().min(LIVE_THUMB_TS_BYTES - self.live_thumb.len());
        self.live_thumb.extend_from_slice(&data[..take]);
    }

    /// [ENRICH] Hands the live excerpt to one background worker when it is big
    /// enough and the PMT has named at least one service video PID. The worker
    /// runs the same grabber as the refresh dwell and then updates the store;
    /// the actor never waits for it.
    fn maybe_spawn_live_thumb(&mut self, services: &[scan::Service]) {
        if self.live_thumb_spawned
            || self.live_thumb.len() < LIVE_THUMB_MIN_BYTES
            || services.iter().all(|service| service.video_pid.is_none())
        {
            return;
        }
        let Some((target, freq_hz)) = self.shared.live_focus() else {
            return;
        };
        if !self.thumbs.try_begin() {
            return;
        }
        let ts = std::mem::take(&mut self.live_thumb);
        let services = services.to_vec();
        let grabber = self.thumbs.clone();
        let shared = Arc::clone(&self.shared);
        let log = self.log.clone();
        let spawned = thread::Builder::new()
            .name("xit-thumb".to_string())
            .spawn(move || {
                let written = grabber.grab(&ts, target.band(), freq_hz, &services);
                grabber.end();
                if !written.is_empty() {
                    shared.merge_thumbs(target, freq_hz, &written);
                    log.debug(&format!(
                        "thumb: {} live still(s) for {}",
                        written.len(),
                        target.as_str()
                    ));
                }
            });
        self.live_thumb_spawned = spawned.is_ok();
        if let Err(error) = spawned {
            self.thumbs.end();
            self.log
                .debug(&format!("thumb: cannot start the grab worker: {error}"));
        }
    }

    /// [FIX5] Publishes the live EIT view at most once a second while a stream
    /// runs. The C owner already parses the flowing TS in its sink, so this is
    /// a copy, not a tune (Amendment 6(a): zero tuner cost).
    fn poll_live(&mut self) {
        if !self.shared.is_streaming() || Instant::now() < self.next_live {
            return;
        }
        self.next_live = Instant::now() + Duration::from_secs(1);
        // [LATCHFIX] The PAT programme loop carries both elementary PIDs
        // (the service records only the video PID). It is a separate read of
        // the same live PSI collector, so the two views describe one turn.
        match self.device().live_programs(xit_sys::MAX_LIVE_PROGRAMS) {
            Ok(programs) => {
                let programs: Vec<crate::hls::LiveProgram> = programs
                    .iter()
                    .map(|record| crate::hls::LiveProgram {
                        service_id: record.program_number,
                        video_pid: record.video_pid,
                        audio_pid: record.audio_pid,
                    })
                    .collect();
                self.shared.record_live_programs(programs);
            }
            Err(error) => {
                self.log
                    .debug(&format!("live programme poll failed: {}", error.message()));
            }
        }
        match self.device().live_services(xit_sys::SCAN_MAX_SERVICES) {
            Ok(services) => {
                let services = scan::Service::from_records(&services.records);
                self.shared.record_live_services(services.clone());
                /* [ENRICH] The tuned channel's now_* is live: fold it into the
                 * stored row immediately, so /api/scan shows the present
                 * event without waiting for the next refresh. */
                self.shared.merge_live_services(&services);
                self.maybe_spawn_live_thumb(&services);
            }
            Err(error) => {
                self.log
                    .debug(&format!("live EIT poll failed: {}", error.message()));
            }
        }
        /* [EPG] The same Poll also drains the live schedule collector: the
         * watched mux stays fresh with no retune and no stream disturbance. */
        self.drain_live_guide();
    }

    /// Re-reads the C ring's drop counter and publishes this run's delta.
    /// A failed stats read publishes nothing: the last good delta stands,
    /// rather than collapsing to a fabricated zero.
    fn refresh_dropped(&mut self) -> u64 {
        match self.device().stream_stats() {
            Ok(stats) => {
                let dropped = stats.dropped.saturating_sub(self.pump.dropped_baseline);
                self.pump.last_dropped = dropped;
                self.shared.record_dropped_bytes(dropped);
                dropped
            }
            Err(_) => self.pump.last_dropped,
        }
    }

    /// FIX2/FIX2B/FIX2D: one low-rate lock refresh while the device is tuned
    /// and **not** streaming. FIX2B's `job_lock` is one five-frame acquisition
    /// poll, so this refresh is that poll, not the 62-frame measurement block
    /// (`xit_lock_status_block`). The measurement block is the vendor's
    /// post-first-TS telemetry and is not on the server's job path at all; the
    /// runner's probe/quiet experiments still use it.
    ///
    /// FIX2D gates the refresh on `!is_streaming()`: while a stream runs the
    /// FFI owner must be free to pump (the pump is the only consumer of the
    /// 6 x 153,408-byte URB chain, ~0.25 s of device buffering), and a stop
    /// must not queue behind a five-frame poll. The vendor sends the
    /// *measurement block* during a stream, not this acquisition unit.
    ///
    /// FIX2B refreshes only while the cached lock is live (`sync`/`locked`).
    /// On an unlocked or empty channel the poll is not the vendor sequence, so
    /// an unlocked device issues no refresh traffic after the tune. FIX2C
    /// bounds the start job's own first-data wait, so even a silent device
    /// cannot make a start POST sit until the 5 s job bound.
    ///
    /// A failure is debug-logged and never becomes `last_error`: a refresh is
    /// best-effort telemetry, and a transient timeout must not overwrite the
    /// job error the operator is looking at. Only a `disconnected` status moves
    /// the health flag, exactly as `publish_health` does for a job.
    fn refresh_lock(&mut self) {
        if !self.shared.has_tune()
            || !self.shared.is_initialised()
            || self.shared.is_streaming()
            || !self.shared.lock_is_live()
            || self.ctx.is_none()
        {
            return;
        }
        match self.device().lock_ex() {
            Ok((byte, page)) => {
                let state = lock_state(byte);
                self.shared.refresh_lock(byte, state, page);
                self.log
                    .debug(&format!("lock refresh state={state} byte=0x{byte:02x}"));
            }
            Err(error) => {
                let failure = DeviceFailure::from_abi(error);
                self.log
                    .debug(&format!("lock refresh failed: {}", failure.describe()));
                if failure.status == Some(Status::Disconnected) {
                    self.shared.set_disconnected(true);
                }
            }
        }
    }

    fn stop_for_shutdown(&mut self) {
        self.stop_decoder();
        let result = self.device().stream_stop();
        let dropped = self.refresh_dropped();
        self.hub.end_run();
        self.shared.clear_live_services();
        self.live_thumb.clear();
        self.live_thumb_spawned = false;
        match result {
            Ok(()) => self.shared.record_stream_stopped("shutdown", dropped, None),
            Err(error) => {
                let failure = DeviceFailure::from_abi(error);
                let message = format!("stream stop at shutdown: {}", failure.describe());
                self.log.error(&message);
                let last_error = Some(failure.message);
                self.shared
                    .record_stream_stopped("shutdown", dropped, last_error);
            }
        }
        self.log.info("stream stopped for shutdown");
    }

    fn run_job(&mut self, job: Job) -> JobResult {
        if self.cadence.is_some()
            && matches!(
                job,
                Job::Init
                    | Job::Tune { .. }
                    | Job::StreamStart
                    | Job::ScanStart { .. }
                    | Job::RefreshStart { .. }
            )
        {
            self.preempt_cadence("viewer");
        }
        match job {
            Job::Init => self.run_init(),
            Job::Tune { band, freq_hz } => self.run_tune(band, freq_hz),
            Job::Lock => self.run_lock(),
            Job::StreamStart => self.stream_start(),
            Job::StreamStop => self.stream_stop(),
            Job::ScanStart { targets } => self.scan_start(targets),
            Job::RefreshStart { targets, auto } => self.refresh_start(targets, auto),
        }
    }

    /// BRIEF-CCP19 B3: keep the snapshot's `disconnected` flag honest.
    ///
    /// Only `XIT_FFI_ERR_DISCONNECTED` marks the context known-disconnected; a
    /// timeout or I/O error is a transport fault but the bench showed lock polls
    /// still answer after one, so it is not evidence of a dead context. A
    /// successful init/tune/lock/stream command clears the flag.
    fn publish_health(&self, result: &JobResult) {
        let failure = match result {
            JobResult::Init(Err(failure))
            | JobResult::Tune(Err(failure))
            | JobResult::Lock(Err(failure))
            | JobResult::StreamStart(Err(failure))
            | JobResult::StreamStop(Err(failure))
            | JobResult::Scan(Err(failure)) => Some(failure),
            _ => None,
        };
        if let Some(failure) = failure {
            if failure.status == Some(Status::Disconnected) {
                self.shared.set_disconnected(true);
            }
            return;
        }
        // A tune clears the flag in `tune_succeeded` *before* its post-tune
        // poll loop, so a disconnected poll can set it again and have it stick.
        if matches!(
            result,
            JobResult::Init(Ok(()))
                | JobResult::Lock(Ok(_))
                | JobResult::StreamStart(Ok(()))
                | JobResult::StreamStop(Ok(()))
                | JobResult::Started
        ) {
            self.shared.set_disconnected(false);
        }
    }

    fn run_init(&mut self) -> JobResult {
        if self.job_active() {
            return JobResult::ScanRunning;
        }
        if self.shared.is_streaming() {
            return JobResult::StreamRunning;
        }
        if self.shared.is_initialised() {
            return JobResult::AlreadyInitialised;
        }
        let started = Instant::now();
        self.log.debug("job init start");
        if self.ctx.is_none() {
            // A failed tune recovery drops the context and leaves no device.
            // A later explicit /api/init is the natural way back: run the same
            // recovery (close is a no-op here, reset, then up to 3 fresh
            // open+init cycles).
            self.log
                .info("init requested with no open context; running recovery");
            return match self.recover("init requested with no context") {
                Ok(()) => {
                    log_job_ok(&self.log, "init", started);
                    JobResult::Init(Ok(()))
                }
                Err(failure) => {
                    self.log
                        .error(&format!("init recovery failed: {}", failure.describe()));
                    self.shared.record_last_error(Some(failure.message.clone()));
                    JobResult::Init(Err(failure))
                }
            };
        }
        match self.device().init(true) {
            Ok(()) => {
                self.shared.set_initialised(true);
                self.shared.set_disconnected(false);
                self.shared.record_last_error(None);
                log_job_ok(&self.log, "init", started);
                JobResult::Init(Ok(()))
            }
            Err(error) => {
                let failure = DeviceFailure::from_abi(error);
                self.log
                    .error(&format!("init failed: {}", failure.describe()));
                self.shared.record_last_error(Some(failure.message.clone()));
                JobResult::Init(Err(failure))
            }
        }
    }

    /// The tune job, with BRIEF-CCP19 B2/B3 recovery.
    ///
    /// At most one recovery runs per job. B3's recovery happens before the
    /// first attempt when the context is already known-disconnected; B2's
    /// happens after a transport-class failure. If either already ran, a
    /// failure of the retry is returned as-is and never recovered again.
    fn run_tune(&mut self, band: Band, freq_hz: u64) -> JobResult {
        // [RECLOCK] The recording owns the tuner for its whole data window.
        // This check precedes the stream/scan checks so the caller gets the
        // recording's identity and end, not a generic policy refusal.
        if let Some(refusal) = self.recording_refusal() {
            return refusal;
        }
        // [FIX5] A tune during a scan/refresh is REJECTED, not queued. The job
        // owns the tuner for its whole run; the HTTP request gets a clear 409
        // instead of waiting behind minutes of work.
        if self.job_active() {
            return JobResult::ScanRunning;
        }
        if self.shared.is_streaming() {
            return JobResult::StreamRunning;
        }

        let recovery_enabled = self.target.backend.recovery_enabled();
        let mut recovered = false;
        if self.ctx.is_none() {
            // A recovery that could not reopen leaves no context; B3's task is
            // to try again on the next tune rather than panic on a missing one.
            self.shared.set_disconnected(true);
        }
        // B3 runs before the initialised check: a failed recovery leaves the
        // context both disconnected and uninitialised, and a later tune is
        // exactly when the brief asks us to try the recovery again.
        if recovery_enabled && self.shared.is_disconnected() {
            self.log.info(
                "tune requested while the device is known-disconnected; \
                 recovering before the first attempt",
            );
            match self.recover("known-disconnected context") {
                Ok(()) => recovered = true,
                Err(failure) => {
                    self.log.error(&format!(
                        "tune not attempted: recovery failed: {}",
                        failure.describe()
                    ));
                    self.shared.record_last_error(Some(failure.message.clone()));
                    return JobResult::Tune(Err(failure));
                }
            }
        }
        if !self.shared.is_initialised() {
            return JobResult::NotInitialised;
        }

        let started = Instant::now();
        self.start_heal = None;
        self.log.debug(&format!(
            "job tune start band={} freq_hz={freq_hz}",
            band.as_str()
        ));

        match self.tune_once(band, freq_hz) {
            Ok(()) => self.tune_succeeded(band, freq_hz, started),
            Err(failure) => {
                self.log
                    .error(&format!("tune failed: {}", failure.describe()));
                self.shared.record_last_error(Some(failure.message.clone()));

                if !recovery_enabled || recovered || !is_transport_failure(&failure) {
                    return JobResult::Tune(Err(failure));
                }

                self.log.info(&format!(
                    "tune transport failure ({:?}); performing one recovery and retry",
                    failure.status
                ));
                match self.recover("tune transport failure") {
                    Ok(()) => match self.tune_once(band, freq_hz) {
                        Ok(()) => {
                            self.log.info("tune retry after recovery succeeded");
                            self.tune_succeeded(band, freq_hz, started)
                        }
                        Err(retry) => {
                            self.log.error(&format!(
                                "tune retry after recovery failed: {}",
                                retry.describe()
                            ));
                            self.shared.record_last_error(Some(retry.message.clone()));
                            JobResult::Tune(Err(retry))
                        }
                    },
                    Err(recovery_failure) => {
                        self.log.error(&format!(
                            "tune recovery failed: {}",
                            recovery_failure.describe()
                        ));
                        self.shared
                            .record_last_error(Some(recovery_failure.message.clone()));
                        JobResult::Tune(Err(recovery_failure))
                    }
                }
            }
        }
    }

    fn tune_once(&mut self, band: Band, freq_hz: u64) -> Result<(), DeviceFailure> {
        self.device()
            .tune(abi_band(band), freq_hz)
            .map_err(DeviceFailure::from_abi)
    }

    /// The success tail both a first attempt and a recovered retry share: record
    /// the tune, then run the bounded post-tune lock poll loop (A5.1).
    fn tune_succeeded(&mut self, band: Band, freq_hz: u64, started: Instant) -> JobResult {
        let wire_field = band.wire_field(freq_hz);
        self.shared.record_tune(band, freq_hz, wire_field);
        self.shared.set_disconnected(false);
        self.shared.record_last_error(None);
        let ctx = self
            .ctx
            .as_mut()
            .expect("the owner holds an open device context");
        poll_after_tune(ctx, &self.shared, &self.log, band, freq_hz);
        log_job_ok(&self.log, "tune", started);
        JobResult::Tune(Ok(TuneReport {
            band,
            freq_hz,
            wire_field,
        }))
    }

    /// BRIEF-CCP19 B2 / BRIEF-CCP21: one full recovery — close, `usbreset`,
    /// settle, then up to three `open`+`init` cycles, each on a fresh context
    /// (mirroring the startup loop). The caller performs it at most once per job
    /// and retries the tune itself afterwards.
    fn recover(&mut self, reason: &str) -> Result<(), DeviceFailure> {
        self.log
            .info(&format!("recovery ({reason}): closing the device context"));
        if let Some(ctx) = self.ctx.take() {
            // Drop is the ABI's xit_close: exactly once, on this thread.
            drop(ctx);
        }
        self.shared.set_opened(false);
        self.shared.set_initialised(false);
        self.shared.set_disconnected(true);

        // [INVESTIGATE] Only the real transport has a USB bus. The fake backend
        // replaces its in-process context without a reset command or a settle;
        // running `usbreset` there would touch hardware from a unit test.
        if self.target.backend.recovery_enabled() {
            let reset = UsbResetCommand::from_env();
            self.log.info(&format!(
                "recovery: running USB reset command: {}",
                reset.describe()
            ));
            match reset.run(RECOVERY_RESET_TIMEOUT) {
                Ok(status) if status.success() => {
                    self.log.info("recovery: USB reset command exited 0");
                }
                Ok(status) => {
                    // Not fatal by the brief: the following open/init decide.
                    self.log.error(&format!(
                        "recovery: USB reset command exited with {status}; continuing"
                    ));
                }
                Err(error) => {
                    // A hung helper is killed at the bound, and the following
                    // open/init still decide: a reset that could not run is not
                    // proof that the device cannot be re-opened.
                    self.log.error(&format!(
                        "recovery: USB reset command failed: {error}; continuing"
                    ));
                }
            }

            self.log.info(&format!(
                "recovery: waiting {} ms after the reset",
                RECOVERY_SETTLE.as_millis()
            ));
            thread::sleep(RECOVERY_SETTLE);
        } else {
            self.log.info(
                "recovery: the fake backend has no USB bus; replacing the context \
                 without a reset",
            );
        }

        self.log.info(&format!(
            "recovery: reopening the device for up to {RECOVERY_INIT_ATTEMPTS} \
             fresh open+init cycles"
        ));
        // The closures log and publish the intermediate flags; the loop itself
        // is [`init_with_fresh_opens`], so its shape is unit-testable without a
        // device.
        let log = &self.log;
        let shared = &self.shared;
        let target = &self.target;
        let outcome = init_with_fresh_opens(
            |attempt| {
                log.info(&format!(
                    "recovery: init attempt {attempt}/{RECOVERY_INIT_ATTEMPTS}: \
                     opening a fresh context"
                ));
                match XitCtx::open(target.backend.abi_name(), target.path.as_deref()) {
                    Ok(ctx) => {
                        shared.set_opened(true);
                        Ok(ctx)
                    }
                    Err(error) => {
                        let failure = DeviceFailure::from_open(error);
                        log.error(&format!(
                            "recovery: init attempt {attempt}/{RECOVERY_INIT_ATTEMPTS}: \
                             open failed: {}",
                            failure.describe()
                        ));
                        shared.record_last_error(Some(failure.message.clone()));
                        Err(failure)
                    }
                }
            },
            |ctx, attempt| {
                log.info(&format!(
                    "recovery: init attempt {attempt}/{RECOVERY_INIT_ATTEMPTS}: running init"
                ));
                match ctx.init(true) {
                    Ok(()) => Ok(()),
                    Err(error) => {
                        let failure = DeviceFailure::from_abi(error);
                        log.error(&format!(
                            "recovery: init attempt {attempt}/{RECOVERY_INIT_ATTEMPTS} \
                             failed: {}",
                            failure.describe()
                        ));
                        Err(failure)
                    }
                }
            },
            || thread::sleep(RECOVERY_INIT_BACKOFF),
        );

        match outcome {
            Ok((ctx, attempt)) => {
                self.shared.set_initialised(true);
                self.shared.set_disconnected(false);
                self.shared.record_last_error(None);
                self.log.info(&format!(
                    "recovery: init succeeded on attempt {attempt}/{RECOVERY_INIT_ATTEMPTS}"
                ));
                self.ctx = Some(ctx);
                Ok(())
            }
            Err(failure) => {
                self.shared.set_opened(false);
                self.shared.set_initialised(false);
                self.shared.set_disconnected(true);
                Err(failure)
            }
        }
    }

    fn run_lock(&mut self) -> JobResult {
        if self.job_active() {
            return JobResult::ScanRunning;
        }
        if self.shared.is_streaming() {
            return JobResult::StreamRunning;
        }
        if !self.shared.is_initialised() {
            return JobResult::NotInitialised;
        }
        let started = Instant::now();
        self.log.debug("job lock start");
        match self.device().lock_ex() {
            Ok((byte, page)) => {
                let state = lock_state(byte);
                // A5.2: the reply and the snapshot report the acquisition's total,
                // which includes the tune job's own post-tune polls.
                let polls = self.shared.record_lock(byte, state, page);
                self.shared.record_last_error(None);
                log_job_ok(&self.log, "lock", started);
                let report = LockReport {
                    state,
                    byte,
                    polls,
                    page,
                };
                JobResult::Lock(Ok(report))
            }
            Err(error) => {
                let failure = DeviceFailure::from_abi(error);
                self.log
                    .error(&format!("lock failed: {}", failure.describe()));
                self.shared.record_last_error(Some(failure.message.clone()));
                JobResult::Lock(Err(failure))
            }
        }
    }

    fn stream_start(&mut self) -> JobResult {
        let was_streaming = self.shared.is_streaming();
        let result = self.stream_start_inner(false);
        if !was_streaming && matches!(result, JobResult::StreamStart(Ok(()))) {
            self.start_heal = Some(StartHealMonitor::new_with_rerolls(Instant::now(), 0));
        }
        result
    }

    /// [RECLOCK] Restarts the device pump after a recording-driven retune
    /// without ending the hub's current run: the viewers' response threads stay
    /// registered and continue on the new multiplex.
    fn stream_start_resume(&mut self) -> JobResult {
        self.start_heal = None;
        self.stream_start_inner(true)
    }

    fn stream_start_inner(&mut self, resume: bool) -> JobResult {
        if self.job_active() {
            return JobResult::ScanRunning;
        }
        if !self.shared.is_initialised() {
            return JobResult::NotInitialised;
        }
        if !resume && self.shared.is_streaming() {
            // Idempotent by the pin: start on a running stream answers 200.
            return JobResult::StreamStart(Ok(()));
        }
        let started = Instant::now();
        let urb_size = self.pump.urb_size;
        let urb_count = self.urb_count;
        self.log.debug(&format!(
            "job stream start urb_count={urb_count} urb_size={urb_size}"
        ));
        self.stop_decoder();
        self.decoder_input_bytes = 0;
        self.decoder_output_bytes = 0;
        self.descramble_error = None;
        if let Some(command) = self.target.decoder.as_deref() {
            match ExternalDecoder::spawn(command) {
                Ok(decoder) => {
                    self.log.info(&format!("external decoder started: {command}"));
                    self.decoder = Some(decoder);
                }
                Err(message) => {
                    self.log.error(&message);
                    self.descramble_error = Some(message.clone());
                    self.publish_descramble();
                    self.shared
                        .record_stream_stopped("decoder_error", 0, Some(message.clone()));
                    return JobResult::StreamStart(Err(DeviceFailure {
                        code: -1,
                        status: None,
                        message,
                    }));
                }
            }
        }
        match self.device().stream_start(urb_count, urb_size) {
            Ok(()) => {
                // The baseline is read once the run really started: the ring
                // resets its counters in start, so this is the run's zero
                // point (A4.5).
                self.pump.dropped_baseline = self.dropped_now();
                self.pump.last_dropped = 0;
                if resume {
                    self.hub.resume_run();
                } else {
                    self.hub.begin_run();
                }
                self.shared.record_stream_started();
                self.shared.clear_live_services();
                self.live_thumb.clear();
                self.live_thumb_spawned = false;
                self.next_live = Instant::now();
                // [EPG] A new run has a new live schedule ring: drain it from 0.
                self.guide_since = 0;
                // [FIX2C] A start that returns while the device is silent is
                // indistinguishable from a working start until the first
                // byte. Wait for it here, bounded, so the HTTP job either
                // reports a real running stream or fails fast with a clear
                // error instead of leaving the caller to time out at 5 s.
                let deadline = Instant::now() + STREAM_FIRST_DATA_TIMEOUT;
                loop {
                    if self.shared.stream_has_data() {
                        break;
                    }
                    // Observe the core's forwarded-byte counter instead of
                    // reading the ring: a read here would hand the first
                    // buffer to a hub with no client attached yet, so a client
                    // that connects after start would lose it. The C owner
                    // thread pumps the stream and updates this counter.
                    if let Ok(stats) = self.device().stream_stats() {
                        if stats.bytes > 0 {
                            self.shared.record_stream_data();
                            break;
                        }
                    }
                    if !self.shared.is_streaming() || Instant::now() >= deadline {
                        break;
                    }
                    thread::sleep(STREAM_FIRST_DATA_POLL);
                }
                if !self.shared.stream_has_data() {
                    let _ = self.device().stream_stop();
                    let dropped = self.refresh_dropped();
                    self.hub.end_run();
                    let message = format!(
                        "stream started but no data arrived within {} ms",
                        STREAM_FIRST_DATA_TIMEOUT.as_millis()
                    );
                    self.log.error(&message);
                    self.shared
                        .record_stream_stopped("no_data", dropped, Some(message.clone()));
                    // [INVESTIGATE] This is the 04:47 bench loop: every start
                    // returned OK and every URB chain stayed silent until the
                    // stick was USB-reset. A single silent run is therefore
                    // escalated to a bounded context replacement instead of
                    // being retried blindly.
                    self.require_teardown(format!(
                        "the stream started but delivered zero bytes within {} ms",
                        STREAM_FIRST_DATA_TIMEOUT.as_millis()
                    ));
                    return JobResult::StreamStart(Err(DeviceFailure {
                        code: -4,
                        status: Some(Status::Timeout),
                        message,
                    }));
                }
                log_job_ok(&self.log, "stream start", started);
                JobResult::StreamStart(Ok(()))
            }
            Err(error) => {
                let failure = DeviceFailure::from_abi(error);
                let message = format!("stream start failed: {}", failure.describe());
                self.log.error(&message);
                self.shared.record_last_error(Some(failure.message.clone()));
                // [INVESTIGATE] A refused start means an earlier stop still
                // owns the backend (BUSY), or the transport failed. Both need
                // the bounded replacement, not another blind start.
                if is_transport_failure(&failure) || failure.status == Some(Status::Busy) {
                    self.require_teardown(format!(
                        "stream start could not use the transport: {}",
                        failure.describe()
                    ));
                }
                JobResult::StreamStart(Err(failure))
            }
        }
    }

    /// [RECLOCK] The fire-time tuner handover: a stream is running on another
    /// mux, so the device is stopped, tuned to the recording's mux and started
    /// again. The hub run is *not* ended, so viewers already attached keep
    /// their response and continue on the recorded channel.
    ///
    /// Returns the failure text when the handover could not complete; the
    /// caller marks the reservation missed rather than pretending it recorded.
    fn retune_for_recording(&mut self, band: Band, freq_hz: u64) -> Result<(), String> {
        let started = Instant::now();
        self.stop_decoder();
        if let Err(error) = self.device().stream_stop() {
            let failure = DeviceFailure::from_abi(error);
            let message = format!(
                "the stream could not stop for the retune: {}",
                failure.describe()
            );
            self.log.error(&message);
            return Err(message);
        }
        /* The old pump is gone but the hub clients stay: `resume_run` reopens
         * registration without ending them (see `stream.rs`). */
        match self.tune_once(band, freq_hz) {
            Ok(()) => {
                let _ = self.tune_succeeded(band, freq_hz, started);
            }
            Err(failure) => {
                let message = format!(
                    "the tuner could not retune to the recording mux: {}",
                    failure.describe()
                );
                self.log.error(&message);
                self.hub.end_run();
                self.shared
                    .record_stream_stopped("recording", 0, Some(message.clone()));
                return Err(message);
            }
        }
        match self.stream_start_resume() {
            JobResult::StreamStart(Ok(())) => {
                self.pump.dropped_baseline = self.dropped_now();
                self.pump.last_dropped = 0;
                Ok(())
            }
            JobResult::StreamStart(Err(failure)) => {
                let message = format!(
                    "the stream could not restart on the recording mux: {}",
                    failure.describe()
                );
                self.log.error(&message);
                self.hub.end_run();
                self.shared
                    .record_stream_stopped("recording", 0, Some(message.clone()));
                Err(message)
            }
            _ => {
                let message = "the stream could not restart on the recording mux".to_string();
                self.log.error(&message);
                self.hub.end_run();
                self.shared
                    .record_stream_stopped("recording", 0, Some(message.clone()));
                Err(message)
            }
        }
    }

    fn stream_stop(&mut self) -> JobResult {
        /* [RECLOCK] While a recording runs the recorder owns the device pump.
         * A viewer's stop detaches viewing only: the pump keeps running for the
         * recording, and every hub client except the recorder is ended so its
         * response finishes normally. */
        if self.shared.is_streaming() {
            if let Some(recorder) = self.recorder.as_ref() {
                let detached = self.hub.detach_viewers(recorder.token);
                self.log.info(&format!(
                    "stream stop: viewing detached ({} client(s)); recording {} keeps the tuner",
                    detached, recorder.id
                ));
                return JobResult::StreamStop(Ok(()));
            }
        }
        self.stop_stream("api_stop")
    }

    /// Stops a running stream and records `reason` as the stopped reason. The
    /// scan path uses this with "scan": the sequencing is explicit, and nothing
    /// restarts the stream after the scan.
    fn stop_stream(&mut self, reason: &'static str) -> JobResult {
        self.start_heal = None;
        if !self.shared.is_streaming() {
            // Idempotent by the pin: stop on a stopped stream answers 200.
            return JobResult::StreamStop(Ok(()));
        }
        let started = Instant::now();
        self.log.debug(&format!("job stream stop ({reason})"));
        self.stop_decoder();
        let result = self.device().stream_stop();
        let dropped = self.refresh_dropped();
        self.hub.end_run();
        self.shared.clear_live_services();
        self.live_thumb.clear();
        self.live_thumb_spawned = false;
        match result {
            Ok(()) => {
                self.shared.record_stream_stopped(reason, dropped, None);
                log_job_ok(&self.log, "stream stop", started);
                JobResult::StreamStop(Ok(()))
            }
            Err(error) => {
                // The C ABI clears its streaming flag even when the stop
                // reports a failure, so the run is over either way.
                let failure = DeviceFailure::from_abi(error);
                let message = format!("stream stop failed: {}", failure.describe());
                self.log.error(&message);
                let last_error = Some(failure.message.clone());
                self.shared
                    .record_stream_stopped("device_error", dropped, last_error);
                // [INVESTIGATE] A stop that cannot quiesce leaves the URB chain
                // cancelled-but-unreaped (or the device un-armed). Do not let a
                // later start inherit that state: replace the context at the
                // actor's next turn.
                if is_transport_failure(&failure) || failure.status == Some(Status::Busy) {
                    self.require_teardown(format!(
                        "stream stop could not complete: {}",
                        failure.describe()
                    ));
                }
                JobResult::StreamStop(Err(failure))
            }
        }
    }

    /// [FIX5] `POST /api/scan`: start a scan of `targets` asynchronously.
    ///
    /// The job returns as soon as the first target's session is prepared and
    /// the shared state is `running`; `actor_main` then runs one plan entry per
    /// loop turn. A stream is stopped first (the explicit FIX4 sequencing) and
    /// is not restarted afterwards. The tune/lock record is cleared because the
    /// device is about to leave the recorded frequency.
    fn scan_start(&mut self, targets: Vec<scan::Target>) -> JobResult {
        // [RECLOCK] A scan needs the tuner: refused while a recording runs.
        if let Some(refusal) = self.recording_refusal() {
            return refusal;
        }
        if self.job_active() {
            return JobResult::ScanRunning;
        }
        if targets.is_empty() {
            return JobResult::Scan(Err(DeviceFailure {
                code: -1,
                status: None,
                message: "no scan target".to_string(),
            }));
        }
        if !self.shared.is_initialised() {
            return JobResult::NotInitialised;
        }
        if self.ctx.is_none() {
            let failure = DeviceFailure {
                code: -13,
                status: Some(Status::Disconnected),
                message: "no open device context".to_string(),
            };
            self.shared.scan_job_fail(failure.message.clone());
            return JobResult::Scan(Err(failure));
        }
        if self.shared.is_streaming() {
            self.log.info(
                "scan requested while a stream is running; stopping it first \
                 (the scan does not restore it)",
            );
            if let JobResult::StreamStop(Err(failure)) = self.stop_stream("scan") {
                // [INVESTIGATE] Do not start a scan on a backend whose stop
                // just failed; the loop will replace the context instead.
                self.shared.record_last_error(Some(failure.message.clone()));
                return JobResult::Scan(Err(failure));
            }
        }
        if !self.shared.scan_job_start(scan::Job::scan(targets.clone())) {
            return JobResult::ScanRunning;
        }
        self.shared.record_scan_started();
        let started = Instant::now();
        self.log.debug(&format!(
            "job scan begin targets={}",
            targets
                .iter()
                .map(|target| target.as_str())
                .collect::<Vec<_>>()
                .join(",")
        ));
        match self.device().scan_begin_target(targets[0].code()) {
            Ok(()) => {
                self.scan = Some(ScanRun {
                    targets,
                    target_index: 0,
                    next: 0,
                    rows: Vec::new(),
                    pending: None,
                });
                log_job_ok(&self.log, "scan begin", started);
                JobResult::Started
            }
            Err(error) => {
                let failure = DeviceFailure::from_abi(error);
                self.log
                    .error(&format!("scan begin failed: {}", failure.describe()));
                self.shared.scan_job_fail(failure.message.clone());
                self.shared.record_last_error(Some(failure.message.clone()));
                JobResult::Scan(Err(failure))
            }
        }
    }

    /// [FIX5] One scan step per actor-loop turn: capture the pending row's
    /// services, or run the next plan entry. A per-entry device error is a row
    /// (lock = error) and the scan continues, exactly as FIX3B defines.
    fn scan_step(&mut self) {
        let (target, index) = match &self.scan {
            Some(run) => (run.targets[run.target_index], run.next),
            None => return,
        };
        let total = target.plan_count();
        // A pending capture is the last row of the previous entry, so it must
        // run before the plan-end check (the entry that set it already
        // advanced `next` past the end when it was the final one).
        let pending = self.scan.as_ref().and_then(|run| run.pending);
        if let Some(row_index) = pending {
            let mut row = match self.scan.as_mut() {
                Some(run) => run.rows[row_index].clone(),
                None => return,
            };
            match self
                .device()
                .scan_capture_guide(xit_sys::SCAN_MAX_SERVICES, xit_sys::GUIDE_MAX_EVENTS)
            {
                Ok((capture, guide)) => {
                    let services = scan::Service::from_records(&capture.services.records);
                    /* [EPG] The same dwell's schedule events feed the guide;
                     * zero additional tuner time. */
                    if !guide.events.is_empty() {
                        if let Some(msg) = guide_ring_saturation_warning(
                            "scan",
                            guide.events.len(),
                            Some(guide.seen),
                            row.freq_hz,
                        ) {
                            self.log.error(&format!("warn: {msg}"));
                        }
                        self.shared
                            .merge_guide(target.band(), row.freq_hz, &guide.events);
                    }
                    if !services.is_empty() {
                        row.services = services;
                    }
                    if let Some(tsid) = capture.services.tsid {
                        row.tsid = Some(tsid);
                    }
                    /* [ENRICH] A full scan does not add a second dwell for a
                     * still, but it still publishes any still a previous
                     * refresh left for this service. */
                    let thumbs_dir = self.thumbs.dir.clone();
                    for service in &mut row.services {
                        service.attach_thumb(target.band(), row.freq_hz, &thumbs_dir);
                    }
                    self.log.debug(&format!(
                        "scan {} {} locked: {} service(s), tsid={:?}, {} ms",
                        target.as_str(),
                        row.label,
                        row.services.len(),
                        row.tsid,
                        capture.elapsed_ms
                    ));
                }
                Err(error) => {
                    let failure = DeviceFailure::from_abi(error);
                    self.log.debug(&format!(
                        "scan {} {} capture failed: {}",
                        target.as_str(),
                        row.label,
                        failure.describe()
                    ));
                    // [INVESTIGATE] The capture's own stream stop is part of
                    // the C job; a timeout there leaves the URB chain owned by
                    // a stream the scan never sees again.
                    if is_transport_failure(&failure) || failure.status == Some(Status::Busy) {
                        self.require_teardown(format!(
                            "the scan capture could not quiesce its stream: {}",
                            failure.describe()
                        ));
                    }
                }
            }
            if let Some(run) = self.scan.as_mut() {
                run.rows[row_index] = row.clone();
                run.pending = None;
            }
            self.shared.scan_job_advance();
            return;
        }
        if index >= total {
            self.finish_scan_target();
            return;
        }
        let entry = match xit_sys::scan_target_plan(target.code(), index) {
            Ok(entry) => entry,
            Err(error) => {
                let message = format!("scan plan failed: {}", error.message());
                self.scan = None;
                self.shared.scan_job_fail(message);
                return;
            }
        };
        match self.device().scan_entry(target.code(), index) {
            Ok(sample) => {
                let row = scan::Row::from_sample(target, index, &entry, &sample);
                self.log.debug(&format!(
                    "scan {} {} lock={} agc={:?} acquire_ms={:?}",
                    target.as_str(),
                    row.label,
                    row.lock.as_str(),
                    row.agc,
                    row.acquire_ms
                ));
                let locked = row.lock == scan::Lock::Locked;
                if let Some(run) = self.scan.as_mut() {
                    run.rows.push(row);
                    run.next += 1;
                    if locked {
                        run.pending = Some(run.rows.len() - 1);
                    } else {
                        self.shared.scan_job_advance();
                    }
                }
            }
            Err(error) => {
                let failure = DeviceFailure::from_abi(error);
                self.log.error(&format!(
                    "scan {} entry {} failed: {}",
                    target.as_str(),
                    index,
                    failure.describe()
                ));
                self.scan = None;
                self.shared.scan_job_fail(failure.message.clone());
                self.shared.record_last_error(Some(failure.message.clone()));
                if failure.status == Some(Status::Disconnected) {
                    self.shared.set_disconnected(true);
                }
                if is_transport_failure(&failure) || failure.status == Some(Status::Busy) {
                    self.require_teardown(format!(
                        "a scan entry could not use the transport: {}",
                        failure.describe()
                    ));
                }
            }
        }
    }

    /// [FIX5] Stores the completed target's section (scanned_at = now), saves
    /// the store atomically, and moves to the next target or finishes the job.
    fn finish_scan_target(&mut self) {
        let (target, rows) = match self.scan.as_mut() {
            Some(run) => {
                let target = run.targets[run.target_index];
                (target, std::mem::take(&mut run.rows))
            }
            None => return,
        };
        let mut section = scan::Section {
            results: rows,
            scanned_at: Some(scan::now_unix()),
            listings_refreshed_at: None,
        };
        /* [GHOSTDEDUP] Key every captured service by its home identity before
         * the section is stored. SDT-other mentions move to their own
         * transponder (or a no_signal placeholder), never the visited row. */
        let placed = section.place_services(target);
        if placed.moved != 0 || placed.unplaced != 0 {
            self.log.info(&format!(
                "scan {} ghostdedup: {} service(s) moved to their home \
                 transponder, {} mention(s) dropped (no home identity)",
                target.as_str(),
                placed.moved,
                placed.unplaced
            ));
        }
        self.shared.store_replace(target, section);
        self.save_store();
        self.log.info(&format!(
            "scan complete: {} target(s) recorded",
            target.as_str()
        ));
        if self.shared.scan_job_next_target() {
            let next = match self.scan.as_mut() {
                Some(run) => {
                    run.target_index += 1;
                    run.next = 0;
                    run.pending = None;
                    run.targets[run.target_index]
                }
                None => return,
            };
            if let Err(error) = self.device().scan_begin_target(next.code()) {
                let failure = DeviceFailure::from_abi(error);
                self.scan = None;
                self.shared.scan_job_fail(failure.message.clone());
                self.shared.record_last_error(Some(failure.message.clone()));
            }
        } else {
            self.scan = None;
            self.shared.scan_job_finish();
        }
    }

    /// [FIX5] `POST /api/refresh`: the manual form refreshes the requested
    /// targets; the auto form applies the freshness window and the
    /// current-target-first order, and coalesces into a job already running.
    fn refresh_start(&mut self, targets: Vec<scan::Target>, auto: bool) -> JobResult {
        if auto {
            if let Some(job) = self.shared.scan_job() {
                if job.is_active() {
                    return JobResult::JobAlreadyRunning(Box::new(job));
                }
            }
        } else if self.job_active() {
            return JobResult::RefreshRunning;
        }
        if !self.shared.is_initialised() {
            return JobResult::NotInitialised;
        }
        let mut selected: Vec<scan::Target> = Vec::new();
        if auto {
            let current = self.shared.last_tune_target();
            let mut order: Vec<scan::Target> = Vec::new();
            if let Some(current) = current {
                order.push(current);
            }
            for target in scan::TARGETS {
                if Some(target) != current {
                    order.push(target);
                }
            }
            let now = scan::now_unix();
            for target in order {
                if !self
                    .shared
                    .store_clone()
                    .is_fresh(target, now, scan::FRESHNESS_WINDOW_SECS)
                {
                    selected.push(target);
                }
            }
        } else {
            selected = targets;
        }
        selected.retain(|target| {
            self.shared
                .store_clone()
                .section(*target)
                .map(|section| !section.refreshable_indices().is_empty())
                .unwrap_or(false)
        });
        /* [RECLOCK] A refresh changes frequency for every row it visits, so a
         * non-empty selection needs the tuner. An auto refresh with nothing
         * stale is a no-op and stays allowed. */
        if !selected.is_empty() {
            if let Some(refusal) = self.recording_refusal() {
                return refusal;
            }
        }
        let queued = self.shared.is_streaming() && self.hub.has_clients();
        let job = scan::Job::refresh(selected.clone(), queued, auto);
        if !self.shared.scan_job_start(job) {
            if auto {
                if let Some(job) = self.shared.scan_job() {
                    return JobResult::JobAlreadyRunning(Box::new(job));
                }
            }
            return JobResult::RefreshRunning;
        }
        if selected.is_empty() {
            self.shared.scan_job_finish();
            return JobResult::Started;
        }
        self.log.info(&format!(
            "refresh start targets={} auto={auto} queued={queued}",
            selected
                .iter()
                .map(|target| target.as_str())
                .collect::<Vec<_>>()
                .join(",")
        ));
        let first = match self.load_refresh_target(0) {
            Some(run) => run,
            None => {
                self.shared.scan_job_finish();
                return JobResult::Started;
            }
        };
        self.refresh = Some(first);
        JobResult::Started
    }

    /// Loads the current refresh target's stored section into the run. Returns
    /// None (and marks the job done) when there is nothing to refresh.
    fn load_refresh_target(&mut self, mut target_index: usize) -> Option<RefreshRun> {
        let job = self.shared.scan_job()?;
        let targets = job.targets.clone();
        loop {
            let target = *targets.get(target_index)?;
            let section = self.shared.store_clone().section(target).cloned();
            if let Some(section) = section {
                let order = section.refreshable_indices();
                if !order.is_empty() {
                    self.shared.scan_job_set_total(target, order.len() as u32);
                    return Some(RefreshRun {
                        targets,
                        target_index,
                        rows: section.results,
                        order,
                        cursor: 0,
                        started: false,
                    });
                }
            }
            target_index += 1;
        }
    }

    /// [ENRICH] One refresh dwell's still grab.
    ///
    /// The existing scan capture has already stopped its own stream, so this
    /// starts the normal stream path for a bounded moment and drains it on
    /// this thread. Only the first [`THUMB_TS_BYTES`] are kept; the stream is
    /// stopped before returning, so the tuner is held for at most
    /// [`THUMB_GRAB_BUDGET`]. The ffmpeg work then runs on a background worker
    /// (one at a time), so a slow decode can never hold the tuner or the actor,
    /// and a failure leaves the previous still untouched.
    fn spawn_refresh_thumbs(
        &mut self,
        band: &'static str,
        freq_hz: u64,
        services: &[scan::Service],
    ) {
        if services.iter().all(|service| service.video_pid.is_none()) || self.ctx.is_none() {
            return;
        }
        let urb_count = self.urb_count;
        let urb_size = self.pump.urb_size;
        if let Err(error) = self.device().stream_start(urb_count, urb_size) {
            let failure = DeviceFailure::from_abi(error);
            self.log.debug(&format!(
                "thumb: stream start for the refresh dwell failed: {}",
                failure.describe()
            ));
            // [INVESTIGATE] BUSY here means the preceding scan capture could
            // not stop its own stream; a transport status means the chain is
            // already unusable. Either way the dwell must not proceed on a
            // stream it did not start.
            if is_transport_failure(&failure) || failure.status == Some(Status::Busy) {
                self.require_teardown(format!(
                    "the refresh dwell could not start its stream: {}",
                    failure.describe()
                ));
            }
            return;
        }
        let mut ts = Vec::with_capacity(THUMB_TS_BYTES);
        let deadline = Instant::now() + THUMB_GRAB_BUDGET;
        let mut buffer = vec![0u8; self.pump.buffer.len()];
        loop {
            if shutdown_requested() || Instant::now() >= deadline {
                break;
            }
            // [INVESTIGATE] A pending stop must not wait out the dwell. The
            // actor cannot execute the stop job re-entrantly (this thread owns
            // the context), so the next best thing is to end the dwell now and
            // let the loop serve it within its 5 s bound.
            if self.stop_watch.pending() {
                self.log
                    .debug("thumb: a stream stop is pending; ending the refresh dwell early");
                break;
            }
            let remaining = THUMB_TS_BYTES.saturating_sub(ts.len());
            if remaining == 0 {
                break;
            }
            match self.device().stream_read(&mut buffer, 200) {
                Ok(0) => break,
                Ok(read) => {
                    let take = read.min(remaining);
                    ts.extend_from_slice(&buffer[..take]);
                }
                Err(error) if status_is(&error, Status::Timeout) => continue,
                Err(error) => {
                    let failure = DeviceFailure::from_abi(error);
                    self.log.debug(&format!(
                        "thumb: stream read for the refresh dwell stopped: {}",
                        failure.describe()
                    ));
                    if is_transport_failure(&failure) {
                        self.require_teardown(format!(
                            "the refresh dwell's stream read failed: {}",
                            failure.describe()
                        ));
                    }
                    break;
                }
            }
        }
        if let Err(error) = self.device().stream_stop() {
            let failure = DeviceFailure::from_abi(error);
            self.log.debug(&format!(
                "thumb: stream stop after the refresh dwell failed: {}",
                failure.describe()
            ));
            if is_transport_failure(&failure) || failure.status == Some(Status::Busy) {
                self.require_teardown(format!(
                    "the refresh dwell could not stop its stream: {}",
                    failure.describe()
                ));
            }
        }
        if ts.len() < 188 || !self.thumbs.try_begin() {
            return;
        }
        let services = services.to_vec();
        let grabber = self.thumbs.clone();
        let shared = Arc::clone(&self.shared);
        let log = self.log.clone();
        let spawned = thread::Builder::new()
            .name("xit-thumb".to_string())
            .spawn(move || {
                let written = grabber.grab(&ts, band, freq_hz, &services);
                grabber.end();
                if !written.is_empty() {
                    shared.merge_thumbs(scan::Target::of_tune(band, freq_hz), freq_hz, &written);
                    log.debug(&format!(
                        "thumb: {} refresh still(s) for {}",
                        written.len(),
                        band
                    ));
                }
            });
        if let Err(error) = spawned {
            self.thumbs.end();
            self.log
                .debug(&format!("thumb: cannot start the grab worker: {error}"));
        }
    }

    /// [FIX5] One refresh step: tune one stored locked frequency and update its
    /// names/titles. A frequency that no longer locks becomes `stale` and is
    /// kept; the stored set is never changed.
    fn refresh_step(&mut self) {
        let (target, row_index, started) = match &self.refresh {
            Some(run) => {
                if run.cursor >= run.order.len() {
                    self.finish_refresh_target();
                    return;
                }
                (
                    run.targets[run.target_index],
                    run.order[run.cursor],
                    run.started,
                )
            }
            None => return,
        };
        if !started {
            // The session preparation is deferred to the first free-tuner
            // step: a refresh queued behind a live stream must not emit the
            // session-open replay or a band select while that stream runs.
            match self.device().scan_begin_target(target.code()) {
                Ok(()) => {
                    if let Some(run) = self.refresh.as_mut() {
                        run.started = true;
                    }
                }
                Err(error) => {
                    let failure = DeviceFailure::from_abi(error);
                    self.refresh = None;
                    self.shared.scan_job_fail(failure.message.clone());
                    self.shared.record_last_error(Some(failure.message.clone()));
                    if is_transport_failure(&failure) || failure.status == Some(Status::Busy) {
                        self.require_teardown(format!(
                            "a refresh could not prepare its session: {}",
                            failure.describe()
                        ));
                    }
                    return;
                }
            }
        }
        let row = match self.refresh.as_ref() {
            Some(run) => run.rows[row_index].clone(),
            None => return,
        };
        let plan_index = match xit_sys::scan_target_plan(target.code(), row.plan_index) {
            Ok(entry) if entry.freq_hz == row.freq_hz => row.plan_index,
            _ => {
                self.log.debug(&format!(
                    "refresh {} {}: stored frequency is not in the current plan; \
                     leaving the row unchanged",
                    target.as_str(),
                    row.label
                ));
                if let Some(run) = self.refresh.as_mut() {
                    run.cursor += 1;
                }
                self.shared.scan_job_advance();
                return;
            }
        };
        match self.device().scan_entry(target.code(), plan_index) {
            Ok(sample) => {
                let mut updated = row.clone();
                if sample.lock == xit_sys::SCAN_LOCK_LOCKED {
                    updated.lock = scan::Lock::Locked;
                    updated.agc = sample.agc;
                    updated.acquire_ms = sample.acquire_ms;
                    updated.error = None;
                    match self
                        .device()
                        .scan_capture_guide(xit_sys::SCAN_MAX_SERVICES, xit_sys::GUIDE_MAX_EVENTS)
                    {
                        Ok((capture, guide)) => {
                            let services = scan::Service::from_records(&capture.services.records);
                            if !guide.events.is_empty() {
                                if let Some(msg) = guide_ring_saturation_warning(
                                    "refresh",
                                    guide.events.len(),
                                    Some(guide.seen),
                                    updated.freq_hz,
                                ) {
                                    self.log.error(&format!("warn: {msg}"));
                                }
                                self.shared.merge_guide(
                                    target.band(),
                                    updated.freq_hz,
                                    &guide.events,
                                );
                            }
                            if !services.is_empty() {
                                updated.services = services;
                            }
                            if let Some(tsid) = capture.services.tsid {
                                updated.tsid = Some(tsid);
                            }
                            /* Best effort, after the capture's own stream
                             * stopped: one bounded dwell yields one still per
                             * service video PID. */
                            if !updated.services.is_empty() {
                                self.spawn_refresh_thumbs(
                                    target.band(),
                                    updated.freq_hz,
                                    &updated.services,
                                );
                            }
                        }
                        Err(error) => {
                            let failure = DeviceFailure::from_abi(error);
                            self.log.debug(&format!(
                                "refresh {} {} capture failed: {}",
                                target.as_str(),
                                updated.label,
                                failure.describe()
                            ));
                            if is_transport_failure(&failure)
                                || failure.status == Some(Status::Busy)
                            {
                                self.require_teardown(format!(
                                    "a refresh capture could not quiesce its stream: {}",
                                    failure.describe()
                                ));
                            }
                        }
                    }
                } else {
                    // The frequency no longer locks: flag it and keep it. The
                    // old names stay until a full scan replaces the set.
                    updated.lock = scan::Lock::Stale;
                    updated.agc = None;
                    updated.acquire_ms = None;
                    updated.error = None;
                }
                /* [ENRICH] A failed grab leaves the previous still (the
                 * file survives); a deleted one disappears from the JSON. */
                let thumbs_dir = self.thumbs.dir.clone();
                for service in &mut updated.services {
                    service.attach_thumb(target.band(), updated.freq_hz, &thumbs_dir);
                }
                self.log.debug(&format!(
                    "refresh {} {} -> {}",
                    target.as_str(),
                    updated.label,
                    updated.lock.as_str()
                ));
                if let Some(run) = self.refresh.as_mut() {
                    run.rows[row_index] = updated;
                    run.cursor += 1;
                }
                self.shared.scan_job_advance();
            }
            Err(error) => {
                let failure = DeviceFailure::from_abi(error);
                self.log.error(&format!(
                    "refresh {} {} failed: {}",
                    target.as_str(),
                    row.label,
                    failure.describe()
                ));
                self.refresh = None;
                self.shared.scan_job_fail(failure.message.clone());
                self.shared.record_last_error(Some(failure.message.clone()));
                if failure.status == Some(Status::Disconnected) {
                    self.shared.set_disconnected(true);
                }
                if is_transport_failure(&failure) || failure.status == Some(Status::Busy) {
                    self.require_teardown(format!(
                        "a refresh entry could not use the transport: {}",
                        failure.describe()
                    ));
                }
            }
        }
    }

    /// [T6] Starts an idle-only 8-day guide cadence run if all eligibility
    /// conditions hold.
    fn maybe_start_cadence(&mut self) {
        let now_unix = scan::now_unix();
        let now_inst = Instant::now();
        let muxes = self.shared.scan_locked_muxes();
        let eligible = cadence_eligible(
            self.guide_refresh_secs,
            now_unix,
            self.shared.guide_last_auto_refresh(),
            now_inst >= self.cadence_boot_eligible_at,
            self.cadence_backoff_until
                .map_or(true, |until| now_inst >= until),
            self.ctx.is_some()
                && self.shared.is_initialised()
                && !self.shared.is_disconnected(),
            !self.shared.is_streaming() && !self.hub.has_clients(),
            !self.job_active(),
            self.recorder.is_none()
                && self.shared.active_recording().is_none()
                && !self.shared.recording_has_within(self.guide_lead_secs),
            !muxes.is_empty(),
        );
        if !eligible {
            return;
        }
        self.log.info(&format!(
            "guide cadence: starting idle 8-day refresh across {} locked mux(es)",
            muxes.len()
        ));
        self.shared.update_guide_cadence(|c| {
            c.running = true;
        });
        self.cadence = Some(CadenceRun {
            muxes,
            cursor: 0,
            started_target: None,
            stage: CadenceStage::TuneMux,
            events_merged: 0,
            muxes_visited: 0,
            muxes_locked: 0,
        });
    }

    /// [T6] Preempts an active cadence run immediately (< 2 s) when a viewer
    /// or recording needs the tuner, or on shutdown.
    fn preempt_cadence(&mut self, reason: &str) {
        let Some(run) = self.cadence.take() else {
            return;
        };
        if let CadenceStage::DwellMux {
            band,
            freq_hz,
            mut guide_since,
            ..
        } = run.stage
        {
            let _ = self.drain_cadence_guide(&mut guide_since, band, freq_hz);
            let _ = self.device().stream_stop();
        }
        self.shared.clear_cadence_tune_state();
        self.cadence_backoff_until = Some(Instant::now() + Duration::from_secs(10));
        self.shared.update_guide_cadence(|c| {
            c.running = false;
            c.last_outcome = Some(format!("preempted:{reason}"));
            c.last_preempt_reason = Some(reason.to_string());
        });
        self.log.info(&format!(
            "guide cadence: preempted reason={reason} visited={}/{} events={}",
            run.muxes_visited,
            run.muxes.len(),
            run.events_merged
        ));
    }

    /// [T6] Drains up to 8 batches of live schedule events from the C ring for
    /// the current cadence mux. Returns the number of events merged.
    fn drain_cadence_guide(
        &mut self,
        guide_since: &mut u32,
        band: &str,
        freq_hz: u64,
    ) -> usize {
        let mut merged = 0;
        for _ in 0..8 {
            let batch = match self
                .device()
                .live_guide(*guide_since, xit_sys::GUIDE_MAX_EVENTS)
            {
                Ok(batch) => batch,
                Err(error) => {
                    self.log.debug(&format!(
                        "guide cadence: live_guide failed: {}",
                        error.message()
                    ));
                    break;
                }
            };
            if batch.events.is_empty() {
                break;
            }
            let count = batch.events.len();
            if let Some(msg) = guide_ring_saturation_warning("cadence", count, None, freq_hz) {
                self.log.error(&format!("warn: {msg}"));
            }
            self.shared.merge_guide(band, freq_hz, &batch.events);
            *guide_since = batch.last_seq;
            merged += count;
            if count < xit_sys::GUIDE_MAX_EVENTS {
                break;
            }
        }
        merged
    }

    /// [T6] Advances the active cadence run by one non-blocking slice (one mux
    /// tune or one 200 ms stream_read dwell slice).
    fn cadence_step(&mut self) {
        if !self.shared.recording_due().is_empty()
            || self.shared.recording_has_within(self.guide_lead_secs)
        {
            self.preempt_cadence("recording");
            return;
        }
        if self.hub.has_clients() || self.shared.is_streaming() {
            self.preempt_cadence("viewer");
            return;
        }

        let stage_is_tune = matches!(
            self.cadence.as_ref().map(|r| &r.stage),
            Some(CadenceStage::TuneMux)
        );
        if stage_is_tune {
            let (cursor, total, started_target, target_row) = match self.cadence.as_ref() {
                Some(run) => (
                    run.cursor,
                    run.muxes.len(),
                    run.started_target,
                    run.muxes.get(run.cursor).cloned(),
                ),
                None => return,
            };
            if cursor >= total {
                let Some(run) = self.cadence.take() else {
                    return;
                };
                let now = scan::now_unix();
                self.shared.set_guide_last_auto_refresh(now);
                let _ = self.shared.save_guide();
                self.shared.clear_cadence_tune_state();
                self.cadence_backoff_until = None;
                self.shared.update_guide_cadence(|c| {
                    c.running = false;
                    c.last_outcome = Some("ok".to_string());
                });
                self.log.info(&format!(
                    "guide cadence: completed muxes={} locked={} events={}",
                    run.muxes_visited, run.muxes_locked, run.events_merged
                ));
                return;
            }
            let Some((target, row)) = target_row else {
                return;
            };
            if started_target != Some(target) {
                if let Err(error) = self.device().scan_begin_target(target.code()) {
                    let failure = DeviceFailure::from_abi(error);
                    self.abort_cadence_with_error(&failure);
                    return;
                }
                if let Some(run) = self.cadence.as_mut() {
                    run.started_target = Some(target);
                }
            }
            let plan_index = match xit_sys::scan_target_plan(target.code(), row.plan_index) {
                Ok(entry) if entry.freq_hz == row.freq_hz => row.plan_index,
                _ => {
                    if let Some(run) = self.cadence.as_mut() {
                        run.cursor += 1;
                    }
                    return;
                }
            };
            match self.device().scan_entry(target.code(), plan_index) {
                Ok(sample) => {
                    if let Some(run) = self.cadence.as_mut() {
                        run.muxes_visited += 1;
                    }
                    if sample.lock == xit_sys::SCAN_LOCK_LOCKED {
                        if let Some(run) = self.cadence.as_mut() {
                            run.muxes_locked += 1;
                        }
                        let urb_size = self.pump.urb_size;
                        let urb_count = self.urb_count;
                        match self.device().stream_start(urb_count, urb_size) {
                            Ok(()) => {
                                let now = Instant::now();
                                if let Some(run) = self.cadence.as_mut() {
                                    run.stage = CadenceStage::DwellMux {
                                        band: target.band(),
                                        freq_hz: row.freq_hz,
                                        dwell_deadline: now
                                            + Duration::from_secs(self.guide_dwell_secs.max(1)),
                                        next_guide_poll: now + Duration::from_secs(1),
                                        last_batch_at: None,
                                        guide_since: 0,
                                    };
                                }
                            }
                            Err(error) => {
                                let failure = DeviceFailure::from_abi(error);
                                self.abort_cadence_with_error(&failure);
                            }
                        }
                    } else if let Some(run) = self.cadence.as_mut() {
                        run.cursor += 1;
                    }
                }
                Err(error) => {
                    let failure = DeviceFailure::from_abi(error);
                    self.abort_cadence_with_error(&failure);
                }
            }
            return;
        }

        // DwellMux: read one 200 ms slice, drain live_guide every ~1s, and exit
        // on quiet timeout (3s after >=1 batch), dwell_deadline, or EOF.
        let (band, freq_hz, dwell_deadline, should_poll, mut guide_since, last_batch_at) =
            match self.cadence.as_ref().map(|r| &r.stage) {
                Some(CadenceStage::DwellMux {
                    band,
                    freq_hz,
                    dwell_deadline,
                    next_guide_poll,
                    last_batch_at,
                    guide_since,
                }) => (
                    *band,
                    *freq_hz,
                    *dwell_deadline,
                    Instant::now() >= *next_guide_poll,
                    *guide_since,
                    *last_batch_at,
                ),
                _ => return,
            };

        let mut buf = [0u8; 16384];
        let mut eof_or_err = false;
        match self.device().stream_read(&mut buf, 200) {
            Ok(0) => eof_or_err = true,
            Ok(_) => {}
            Err(error) if status_is(&error, Status::Timeout) => {}
            Err(error) => {
                let failure = DeviceFailure::from_abi(error);
                if is_transport_failure(&failure) {
                    self.require_teardown(format!(
                        "guide cadence stream read failed: {}",
                        failure.describe()
                    ));
                }
                eof_or_err = true;
            }
        }

        let mut new_last_batch_at = last_batch_at;
        let mut merged_now = 0;
        if should_poll || eof_or_err {
            merged_now = self.drain_cadence_guide(&mut guide_since, band, freq_hz);
            if merged_now > 0 {
                new_last_batch_at = Some(Instant::now());
            }
        }

        let now = Instant::now();
        let quiet_done = new_last_batch_at
            .map(|t| now.saturating_duration_since(t) >= Duration::from_secs(3))
            .unwrap_or(false);
        let dwell_done = now >= dwell_deadline;

        if eof_or_err || quiet_done || dwell_done {
            if !eof_or_err {
                merged_now += self.drain_cadence_guide(&mut guide_since, band, freq_hz);
            }
            let _ = self.device().stream_stop();
            if let Some(run) = self.cadence.as_mut() {
                run.events_merged += merged_now;
                run.cursor += 1;
                run.stage = CadenceStage::TuneMux;
            }
        } else if let Some(run) = self.cadence.as_mut() {
            run.events_merged += merged_now;
            if let CadenceStage::DwellMux {
                next_guide_poll,
                last_batch_at: lba,
                guide_since: gs,
                ..
            } = &mut run.stage
            {
                if should_poll {
                    *next_guide_poll = now + Duration::from_secs(1);
                }
                *lba = new_last_batch_at;
                *gs = guide_since;
            }
        }
    }

    fn abort_cadence_with_error(&mut self, failure: &DeviceFailure) {
        self.cadence = None;
        self.shared.clear_cadence_tune_state();
        self.cadence_backoff_until = Some(Instant::now() + Duration::from_secs(60));
        self.shared.update_guide_cadence(|c| {
            c.running = false;
            c.last_outcome = Some(format!("error:{}", failure.message));
        });
        if failure.status == Some(Status::Disconnected) {
            self.shared.set_disconnected(true);
        }
        if is_transport_failure(failure) || failure.status == Some(Status::Busy) {
            self.require_teardown(format!(
                "guide cadence could not use the transport: {}",
                failure.describe()
            ));
        }
    }

    fn finish_refresh_target(&mut self) {
        let (target, rows) = match self.refresh.as_mut() {
            Some(run) => {
                let target = run.targets[run.target_index];
                (target, run.rows.clone())
            }
            None => return,
        };
        let mut section = match self.shared.store_clone().section(target).cloned() {
            Some(section) => section,
            None => return,
        };
        section.results = rows;
        section.listings_refreshed_at = Some(scan::now_unix());
        let placed = section.place_services(target);
        if placed.moved != 0 || placed.unplaced != 0 {
            self.log.info(&format!(
                "refresh {} ghostdedup: {} service(s) moved to their home \
                 transponder, {} mention(s) dropped (no home identity)",
                target.as_str(),
                placed.moved,
                placed.unplaced
            ));
        }
        self.shared.store_replace(target, section);
        self.save_store();
        self.log
            .info(&format!("refresh complete: {}", target.as_str()));
        if self.shared.scan_job_next_target() {
            let next_index = match self.refresh.as_ref() {
                Some(run) => run.target_index + 1,
                None => return,
            };
            match self.load_refresh_target(next_index) {
                Some(run) => self.refresh = Some(run),
                None => {
                    self.refresh = None;
                    self.shared.scan_job_finish();
                }
            }
        } else {
            self.refresh = None;
            self.shared.scan_job_finish();
        }
    }

    /// [FIX5] Writes the store atomically. A failure is logged, not fatal: the
    /// in-memory store still serves the UI.
    fn save_store(&self) {
        if let Err(error) = self.shared.save_store() {
            let path = self.shared.scan_store_path();
            self.log
                .error(&format!("cannot write scan store {path}: {error}"));
        }
    }

    /// [FIX5] Abort a job at shutdown; the partial in-memory store stays.
    fn scan_abort(&mut self, reason: &str) {
        if self.scan.take().is_some() || self.refresh.take().is_some() {
            self.shared.scan_job_fail(reason.to_string());
        }
    }

    /// The C ring's drop counter as it stands, without publishing it.
    fn dropped_now(&self) -> u64 {
        let stats = self
            .ctx
            .as_ref()
            .expect("the owner holds an open device context")
            .stream_stats();
        stats.map(|stats| stats.dropped).unwrap_or(0)
    }

    /// Releases the stream if the loop ended with one still marked running.
    /// This is the exit the loop takes when the job channel disconnects
    /// without a `Shutdown` message, so — unlike the shutdown path, which
    /// stops the stream in `stop_for_shutdown` — the stop must happen here,
    /// or the device would keep streaming after the server has gone.
    fn finish(&mut self) {
        /* [EPG] A shutdown ends the live recording as `interrupted` (partial
         * TS kept) and kills the conversion child so it cannot outlive the
         * server and race the next boot's recovery. */
        if let Some(job) = self.incremental.take() {
            job.abort();
        }
        if let Some(recorder) = self.recorder.take() {
            recorder.stop.store(true, Ordering::Relaxed);
            if let Some(join) = recorder.join {
                let _ = join.join();
            }
            let bytes = std::fs::metadata(&recorder.path)
                .map(|metadata| metadata.len())
                .unwrap_or(0);
            self.shared
                .recording_files(&recorder.id, None, None, Some(bytes), None, None, None);
            self.shared.recording_transition(
                &recorder.id,
                recordings::State::Interrupted,
                Some("server shutdown during recording; the partial TS is kept".to_string()),
            );
        }
        if let Some(mut active) = self.converter.take() {
            let _ = active.child.kill();
            let _ = active.child.wait();
            self.shared.recording_transition(
                &active.id,
                recordings::State::ConversionFailed,
                Some("server shutdown during conversion; the TS is kept".to_string()),
            );
        }
        if self.scan.take().is_some() || self.refresh.take().is_some() {
            self.shared.scan_job_fail("server shutdown");
        }
        if self.shared.is_streaming() {
            let _ = self.device().stream_stop();
            let dropped = self.refresh_dropped();
            self.hub.end_run();
            self.shared.clear_live_services();
            self.shared.record_stream_stopped("shutdown", dropped, None);
        }
        self.shared.set_opened(false);
    }
}

/// The pump's geometry and read buffer (`BRIEF-STEP2-M4.md`, behaviour pins).
struct Pump {
    urb_size: u32,
    buffer: Vec<u8>,
    dropped_baseline: u64,
    /// The last successfully published ring-drop delta of the current run.
    last_dropped: u64,
}

impl Pump {
    fn new(urb_size: u32, read_chunk: usize) -> Self {
        Self {
            urb_size,
            buffer: vec![0u8; read_chunk],
            dropped_baseline: 0,
            last_dropped: 0,
        }
    }
}

/// True when `error` carries `status`.
fn status_is(error: &AbiError, status: Status) -> bool {
    error.status() == Some(status)
}

/// The ABI's current error text, when it offered one (A4.3).
fn abi_message(error: &AbiError) -> Option<String> {
    if error.message().is_empty() {
        None
    } else {
        Some(error.message().to_string())
    }
}

/// [FIX8] One acquisition poll's result: the semantic state byte plus the raw
/// 3-byte ISDB-S page when the poll was a satellite one (`None` on terrestrial,
/// whose page is one byte and is not part of the status document).
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
struct LockSample {
    state: u8,
    page: Option<[u8; 3]>,
}

/// The post-tune lock acquisition, wired to the context, the snapshot and the
/// 10 ms pacing (`BRIEF-STEP2-M5.md` A5.1/A5.3; FIX2B retiming).
///
/// Each `ctx.lock()` is the vendor's five-frame acquisition poll, not the
/// status block (FIX2B). A poll error is logged at error level and recorded as
/// `last_error`; it does not propagate, because the tune already succeeded
/// (A5.1).
fn poll_after_tune(ctx: &mut XitCtx, shared: &Shared, log: &Log, band: Band, freq_hz: u64) {
    // The acquisition window is the bound the bench supports (~0.82 s to lock,
    // 3 s of margin). It also keeps tune + loop well inside TUNE_TIMEOUT, so the
    // waiter never times out on a tune that actually succeeded.
    let deadline = Instant::now() + LOCK_ACQUIRE_TIMEOUT;
    let outcome = poll_lock_until_settled(
        || {
            ctx.lock_ex()
                .map(|(state, page)| LockSample { state, page })
                .map_err(DeviceFailure::from_abi)
        },
        |byte, state, page| {
            // Published at once, so /api/status climbs while this job runs.
            shared.record_lock(byte, state, page);
        },
        || thread::sleep(LOCK_POLL_INTERVAL),
        deadline,
    );
    match outcome {
        Ok(LockOutcome::Settled { byte, polls }) => {
            log.debug(&format!(
                "lock settled state={} polls={polls}",
                lock_state(byte)
            ));
            // [FIX2C] The vendor's post-lock order is a warm retune followed by
            // a fresh acquisition (RETUNE-ANALYSIS 1.2 phases 8-11 and 5.6).
            // The second ctx.tune() is the same ABI call; the C tune history
            // selects the warm composition, so no new symbol or job kind is
            // added. Only the terrestrial composition is captured; the
            // satellite band keeps its post-tune acquisition unchanged.
            if band == Band::Terrestrial {
                log.debug("warm retune after lock");
                if let Err(failure) = ctx.tune(abi_band(band), freq_hz) {
                    log.error(&format!("warm retune after lock failed: {failure}"));
                    return;
                }
                let deadline = Instant::now() + LOCK_ACQUIRE_TIMEOUT;
                let again = poll_lock_until_settled(
                    || {
                        ctx.lock_ex()
                            .map(|(state, page)| LockSample { state, page })
                            .map_err(DeviceFailure::from_abi)
                    },
                    |byte, state, page| {
                        shared.record_lock(byte, state, page);
                    },
                    || thread::sleep(LOCK_POLL_INTERVAL),
                    deadline,
                );
                match again {
                    Ok(LockOutcome::Settled { byte, polls }) => log.debug(&format!(
                        "lock settled after retune state={} polls={polls}",
                        lock_state(byte)
                    )),
                    Ok(LockOutcome::Exhausted { byte, polls }) => log.debug(&format!(
                        "lock window exhausted after retune state={} polls={polls}",
                        lock_state(byte)
                    )),
                    Err(failure) => {
                        log.error(&format!(
                            "lock poll after retune failed after {} poll(s): {}",
                            failure.polls,
                            failure.failure.describe()
                        ));
                        if failure.failure.status == Some(Status::Disconnected) {
                            shared.set_disconnected(true);
                        }
                        shared.record_last_error(Some(failure.failure.message));
                    }
                }
            }
        }
        Ok(LockOutcome::Exhausted { byte, polls }) => {
            log.debug(&format!(
                "lock window exhausted state={} polls={polls}",
                lock_state(byte)
            ));
        }
        Err(failure) => {
            log.error(&format!(
                "lock poll failed after {} poll(s): {}",
                failure.polls,
                failure.failure.describe()
            ));
            if failure.failure.status == Some(Status::Disconnected) {
                shared.set_disconnected(true);
            }
            shared.record_last_error(Some(failure.failure.message));
        }
    }
}

/// The post-tune acquisition's state machine (A5.1, FIX2), over three closures:
/// one poll, one record, one pause. It polls immediately, records every
/// successful poll, stops at `locked`, when the poll budget is spent, or when
/// the deadline passes (a slow device must not stretch the tune job past its
/// timeout; a deadline stop reports as `Exhausted` with the last state), and
/// returns a poll error without recording that poll.
fn poll_lock_until_settled<P, R, S>(
    mut poll: P,
    mut record: R,
    mut pause: S,
    deadline: Instant,
) -> Result<LockOutcome, LockPollFailure>
where
    P: FnMut() -> Result<LockSample, DeviceFailure>,
    R: FnMut(u8, &'static str, Option<[u8; 3]>),
    S: FnMut(),
{
    let mut polls = 0u64;
    loop {
        let sample = match poll() {
            Ok(sample) => sample,
            Err(failure) => return Err(LockPollFailure { polls, failure }),
        };
        let byte = sample.state;
        polls += 1;
        record(byte, lock_state(byte), sample.page);
        if lock_settled(byte) {
            return Ok(LockOutcome::Settled { byte, polls });
        }
        if polls >= LOCK_POLL_BUDGET || Instant::now() >= deadline {
            return Ok(LockOutcome::Exhausted { byte, polls });
        }
        pause();
    }
}

/// The recovery's fresh-context init loop (`BRIEF-CCP21` item 1), over three
/// closures: one open, one init, one pause.
///
/// It mirrors the startup loop: every attempt opens its own context and inits
/// it. An attempt whose init fails drops that context before the next open,
/// because an init that returns `XIT_FFI_ERR_DISCONNECTED` (-13) leaves the
/// context disconnected and re-initing it fails again in ~20 ms — the signature
/// the bench saw. An attempt whose open fails has no context and is simply
/// retried, as at startup. `open` and `init` receive the 1-based attempt number
/// for logging; `pause` runs only between attempts, never after the last.
fn init_with_fresh_opens<C, O, I, P>(
    mut open: O,
    mut init: I,
    mut pause: P,
) -> Result<(C, u32), DeviceFailure>
where
    O: FnMut(u32) -> Result<C, DeviceFailure>,
    I: FnMut(&mut C, u32) -> Result<(), DeviceFailure>,
    P: FnMut(),
{
    let mut last_failure: Option<DeviceFailure> = None;
    for attempt in 1..=RECOVERY_INIT_ATTEMPTS {
        let mut ctx = match open(attempt) {
            Ok(ctx) => ctx,
            Err(failure) => {
                last_failure = Some(failure);
                if attempt < RECOVERY_INIT_ATTEMPTS {
                    pause();
                }
                continue;
            }
        };
        match init(&mut ctx, attempt) {
            Ok(()) => return Ok((ctx, attempt)),
            Err(failure) => {
                last_failure = Some(failure);
                // The failed context is dead; its Drop is the ABI's xit_close.
                drop(ctx);
                if attempt < RECOVERY_INIT_ATTEMPTS {
                    pause();
                }
            }
        }
    }
    Err(last_failure.unwrap_or(DeviceFailure {
        code: 0,
        status: None,
        message: "recovery: init failed without an ABI status".to_string(),
    }))
}

/// The debug-level success half of a job trace (`BRIEF-M3-LOG.md` item 3).
///
/// Failures keep their existing error lines and are not duplicated here.
fn log_job_ok(log: &Log, kind: &str, started: Instant) {
    log.debug(&format!(
        "job {kind} ok elapsed_ms={}",
        started.elapsed().as_millis()
    ));
}

fn abi_band(band: Band) -> xit_sys::Band {
    match band {
        Band::Terrestrial => xit_sys::Band::Terrestrial,
        Band::Satellite => xit_sys::Band::Satellite,
    }
}

/// The lock state name for one wire byte (`xit_tune.h` values plus `unknown`).
fn lock_state(byte: u8) -> &'static str {
    match byte {
        0x00 => "acquiring",
        0x02 => "sync",
        0x03 => "locked",
        0x10 => "no_signal",
        _ => "unknown",
    }
}

/// True only for the wire byte that ends the post-tune acquisition: `locked`
/// (0x03). FIX2 removed `no_signal` (0x10) from this set: on a live channel the
/// first ~0.6 s after a tune can read 0x10 while the AGC is still climbing, so
/// treating it as terminal froze the record at `no_signal` and skipped the
/// stream. A genuine empty channel now spends the whole 3 s window and reports
/// the last state it saw.
fn lock_settled(byte: u8) -> bool {
    byte == 0x03
}

#[cfg(test)]
mod tests {
    use super::{
        init_with_fresh_opens, Backend, DeviceFailure, ExternalDecoder, LockOutcome, StopWatch,
        UsbResetCommand, LOCK_POLL_BUDGET, RECOVERY_INIT_ATTEMPTS, RECOVERY_INIT_BACKOFF,
        RECOVERY_RESET_TIMEOUT, RECOVERY_SETTLE, STARTUP_ATTEMPTS, STARTUP_BACKOFF,
        THUMB_GRAB_BUDGET, TUNE_TIMEOUT,
    };
    use super::{
        is_transport_failure, lock_settled, lock_state, poll_lock_until_settled, LockSample,
    };
    use std::cell::RefCell;
    use std::rc::Rc;
    use std::time::{Duration, Instant};
    use xit_sys::Status;

    /// A deadline far enough away that only the poll budget can stop a test.
    fn far_future() -> Instant {
        Instant::now() + Duration::from_secs(60)
    }

    fn poll_failure(code: i32, status: Status, message: &str) -> DeviceFailure {
        DeviceFailure {
            code,
            status: Some(status),
            message: message.to_string(),
        }
    }

    /// The `(byte, polls)` of a settle, or a test failure naming the outcome.
    fn settled(outcome: LockOutcome) -> (u8, u64) {
        match outcome {
            LockOutcome::Settled { byte, polls } => (byte, polls),
            other => panic!("expected a settle, got {other:?}"),
        }
    }

    /// The `(byte, polls)` of an exhausted budget, or a test failure.
    fn exhausted(outcome: LockOutcome) -> (u8, u64) {
        match outcome {
            LockOutcome::Exhausted { byte, polls } => (byte, polls),
            other => panic!("expected an exhausted budget, got {other:?}"),
        }
    }

    /// A settling device: acquiring, sync, then locked on the third poll. The
    /// loop stops there — the scripted fourth byte is never read — and every
    /// recorded state is published in order.
    #[test]
    fn settles_on_locked_after_acquiring_and_sync() {
        let script = [0x00u8, 0x02, 0x03, 0x03];
        let mut next = 0usize;
        let mut recorded: Vec<(&'static str, u8)> = Vec::new();
        let mut pauses = 0u32;
        let outcome = poll_lock_until_settled(
            || -> Result<LockSample, DeviceFailure> {
                let byte = script[next];
                next += 1;
                Ok(LockSample {
                    state: byte,
                    page: None,
                })
            },
            |byte, state, _page| recorded.push((state, byte)),
            || pauses += 1,
            far_future(),
        );
        let outcome = outcome.expect("a settling device does not fail");
        assert_eq!(settled(outcome), (0x03, 3));
        assert_eq!(next, 3, "the loop stops on the locked poll");
        assert_eq!(
            recorded,
            [("acquiring", 0x00), ("sync", 0x02), ("locked", 0x03)],
            "each successful poll is recorded in order"
        );
        assert_eq!(pauses, 2, "one 10 ms pause between polls, none after");
    }

    /// FIX2: `no_signal` is NOT terminal. On a live channel the first post-tune
    /// polls can read 0x10 while the AGC is still climbing; the loop must keep
    /// polling and settle on the later 0x03.
    #[test]
    fn no_signal_does_not_stop_the_acquisition() {
        let script = [0x00u8, 0x10, 0x02, 0x03];
        let mut next = 0usize;
        let mut recorded: Vec<(&'static str, u8)> = Vec::new();
        let mut pauses = 0u32;
        let outcome = poll_lock_until_settled(
            || -> Result<LockSample, DeviceFailure> {
                let byte = script[next];
                next += 1;
                Ok(LockSample {
                    state: byte,
                    page: None,
                })
            },
            |byte, state, _page| recorded.push((state, byte)),
            || pauses += 1,
            far_future(),
        );
        let outcome = outcome.expect("a device that recovers does not fail");
        assert_eq!(settled(outcome), (0x03, 4));
        assert_eq!(next, 4, "the 0x10 poll was not terminal");
        assert_eq!(
            recorded,
            [
                ("acquiring", 0x00),
                ("no_signal", 0x10),
                ("sync", 0x02),
                ("locked", 0x03)
            ]
        );
        assert_eq!(pauses, 3);
    }

    /// A device that never leaves `sync`: the loop spends its whole budget,
    /// keeps the last state published, and does not pause after the last poll.
    #[test]
    fn exhausts_the_budget_and_keeps_the_last_state() {
        let mut calls = 0u64;
        let mut records = 0u64;
        let mut last_state = "";
        let mut pauses = 0u64;
        let outcome = poll_lock_until_settled(
            || -> Result<LockSample, DeviceFailure> {
                calls += 1;
                Ok(LockSample {
                    state: 0x02,
                    page: None,
                })
            },
            |_byte, state, _page| {
                records += 1;
                last_state = state;
            },
            || pauses += 1,
            far_future(),
        );
        let outcome = outcome.expect("a never-settling device is not an error");
        assert_eq!(exhausted(outcome), (0x02, LOCK_POLL_BUDGET));
        assert_eq!(calls, LOCK_POLL_BUDGET, "exactly the budget is spent");
        assert_eq!(records, LOCK_POLL_BUDGET, "every poll of the budget counts");
        assert_eq!(last_state, "sync", "the last seen state stands");
        assert_eq!(pauses, LOCK_POLL_BUDGET - 1);
    }

    /// A poll error aborts the loop, is reported with the completed poll count,
    /// and the failed poll is not recorded (A5.3).
    #[test]
    fn a_poll_error_aborts_without_recording_that_poll() {
        let mut calls = 0u64;
        let mut recorded: Vec<(&'static str, u8)> = Vec::new();
        let mut pauses = 0u32;
        let outcome = poll_lock_until_settled(
            || -> Result<LockSample, DeviceFailure> {
                calls += 1;
                if calls == 1 {
                    Ok(LockSample {
                        state: 0x00,
                        page: None,
                    })
                } else {
                    Err(poll_failure(-4, Status::Timeout, "lock poll timed out"))
                }
            },
            |byte, state, _page| recorded.push((state, byte)),
            || pauses += 1,
            far_future(),
        );
        let failure = outcome.expect_err("a poll error aborts the loop");
        assert_eq!(failure.polls, 1, "the failed poll is not counted");
        assert_eq!(failure.failure.code, -4);
        assert_eq!(failure.failure.status, Some(Status::Timeout));
        assert_eq!(calls, 2, "the poll was attempted twice: success, failure");
        assert_eq!(recorded, [("acquiring", 0x00)]);
        assert_eq!(pauses, 1, "a pause precedes the poll that failed");
    }

    /// A deadline in the past stops a never-settling device after its first
    /// (immediate) poll and reports as exhausted: the time bound exists so a
    /// slow device cannot stretch the tune job past its timeout.
    #[test]
    fn a_passed_deadline_stops_the_loop_after_the_first_poll() {
        let mut calls = 0u64;
        let mut recorded: Vec<(&'static str, u8)> = Vec::new();
        let outcome = poll_lock_until_settled(
            || -> Result<LockSample, DeviceFailure> {
                calls += 1;
                Ok(LockSample {
                    state: 0x02,
                    page: None,
                })
            },
            |byte, state, _page| recorded.push((state, byte)),
            || {},
            Instant::now() - Duration::from_secs(1),
        );
        let outcome = outcome.expect("a deadline stop is not an error");
        assert_eq!(exhausted(outcome), (0x02, 1));
        assert_eq!(calls, 1, "only the immediate first poll runs");
        assert_eq!(recorded, [("sync", 0x02)]);
    }

    /// The state names are the frozen `xit_tune.h` mapping; FIX2 leaves 0x03 as
    /// the only byte that settles the acquisition.
    #[test]
    fn state_names_and_terminal_bytes_are_the_frozen_mapping() {
        assert_eq!(lock_state(0x00), "acquiring");
        assert_eq!(lock_state(0x02), "sync");
        assert_eq!(lock_state(0x03), "locked");
        assert_eq!(lock_state(0x10), "no_signal");
        assert_eq!(lock_state(0x11), "unknown");
        assert!(lock_settled(0x03));
        assert!(!lock_settled(0x10), "0x10 is transient, not terminal");
        assert!(!lock_settled(0x00));
        assert!(!lock_settled(0x02));
        assert!(!lock_settled(0x11));
    }

    /// BRIEF-CCP19 B2: only timeout, I/O and disconnected trigger recovery; a
    /// device status answer must never cause a bus reset.
    #[test]
    fn only_transport_statuses_trigger_recovery() {
        for status in [Status::Timeout, Status::Io, Status::Disconnected] {
            let failure = poll_failure(status.code(), status, "transport");
            assert!(is_transport_failure(&failure), "{status:?}");
        }
        for status in [
            Status::DeviceStatus,
            Status::OutOfRange,
            Status::BadChecksum,
            Status::Busy,
            Status::Cancelled,
        ] {
            let failure = poll_failure(status.code(), status, "not transport");
            assert!(!is_transport_failure(&failure), "{status:?}");
        }
        let without_status = DeviceFailure {
            code: 0,
            status: None,
            message: "open failed".to_string(),
        };
        assert!(!is_transport_failure(&without_status));
    }

    /// The reset command defaults to the bench's proven line and splits an
    /// override into program plus arguments without a shell.
    #[test]
    fn usb_reset_command_is_a_plain_command_line() {
        assert_eq!(
            UsbResetCommand::parse("usbreset 06b8:106b"),
            UsbResetCommand {
                program: "usbreset".to_string(),
                args: vec!["06b8:106b".to_string()],
            }
        );
        assert_eq!(
            UsbResetCommand::parse(" /bin/true "),
            UsbResetCommand {
                program: "/bin/true".to_string(),
                args: Vec::new(),
            }
        );
        assert_eq!(
            UsbResetCommand::parse("reset-tool --video 06b8:106b --yes").describe(),
            "reset-tool --video 06b8:106b --yes"
        );
    }

    /// B4: the fake backend never takes a recovery path; only libusb can.
    #[test]
    fn fake_backend_has_no_recovery() {
        assert!(!Backend::Fake.recovery_enabled());
        assert!(Backend::Libusb.recovery_enabled());
    }

    /// A recovery attempt's stand-in context: its id plus a shared record of
    /// which contexts were dropped, so the fresh-open shape is observable.
    #[derive(Debug)]
    struct FakeCtx {
        id: u32,
        dropped: Rc<RefCell<Vec<u32>>>,
    }

    impl Drop for FakeCtx {
        fn drop(&mut self) {
            self.dropped.borrow_mut().push(self.id);
        }
    }

    fn fresh_ctx(id: u32, dropped: &Rc<RefCell<Vec<u32>>>) -> FakeCtx {
        FakeCtx {
            id,
            dropped: Rc::clone(dropped),
        }
    }

    fn disconnected_failure() -> DeviceFailure {
        poll_failure(-13, Status::Disconnected, "device disconnected")
    }

    fn open_failure(message: &str) -> DeviceFailure {
        DeviceFailure {
            code: 0,
            status: None,
            message: message.to_string(),
        }
    }

    /// BRIEF-CCP21 item 1: an init only ever runs on the context that attempt
    /// just opened. The first two inits fail -13 (the bench's signature) and
    /// the third fresh context succeeds; each failed context is dropped before
    /// the next open, and the backoff runs only between cycles.
    #[test]
    fn recovery_inits_each_attempt_on_a_fresh_context() {
        let dropped = Rc::new(RefCell::new(Vec::new()));
        let mut next_id = 0u32;
        let mut opened = 0u32;
        let mut inits: Vec<u32> = Vec::new();
        let mut pauses = 0u32;
        let outcome = init_with_fresh_opens(
            |attempt| {
                opened += 1;
                assert_eq!(attempt, opened, "one fresh open per attempt");
                next_id += 1;
                Ok(fresh_ctx(next_id, &dropped))
            },
            |ctx, attempt| {
                assert_eq!(attempt, ctx.id, "the init runs on this attempt's context");
                inits.push(ctx.id);
                if ctx.id < 3 {
                    Err(disconnected_failure())
                } else {
                    Ok(())
                }
            },
            || pauses += 1,
        );
        let (ctx, attempt) = outcome.expect("the third fresh context inits");
        assert_eq!(ctx.id, 3);
        assert_eq!(attempt, 3);
        assert_eq!(opened, 3);
        assert_eq!(inits, [1, 2, 3], "never a second init on the same context");
        assert_eq!(
            *dropped.borrow(),
            [1, 2],
            "failed contexts are dropped before the next open"
        );
        assert_eq!(pauses, 2, "one backoff between cycles, none after success");
    }

    /// BRIEF-CCP21 item 1: the total stays at three. Three failed inits spend
    /// all three fresh contexts, drop each, and return the last failure
    /// unchanged; no backoff follows the final attempt.
    #[test]
    fn recovery_gives_up_after_three_fresh_contexts() {
        let dropped = Rc::new(RefCell::new(Vec::new()));
        let mut next_id = 0u32;
        let mut opened = 0u32;
        let mut inits = 0u32;
        let mut pauses = 0u32;
        let outcome = init_with_fresh_opens(
            |_| {
                opened += 1;
                next_id += 1;
                Ok(fresh_ctx(next_id, &dropped))
            },
            |_ctx, _| {
                inits += 1;
                Err(disconnected_failure())
            },
            || pauses += 1,
        );
        let failure = outcome.expect_err("three failed inits fail the recovery");
        assert_eq!(failure.code, -13);
        assert_eq!(failure.status, Some(Status::Disconnected));
        assert_eq!(failure.message, "device disconnected");
        assert_eq!(opened, RECOVERY_INIT_ATTEMPTS);
        assert_eq!(inits, RECOVERY_INIT_ATTEMPTS);
        assert_eq!(*dropped.borrow(), [1, 2, 3]);
        assert_eq!(pauses, RECOVERY_INIT_ATTEMPTS - 1);
    }

    /// BRIEF-CCP21 item 1 mirrors the startup loop: a failed open costs an
    /// attempt but leaves nothing to drop, and the next fresh open can still
    /// init successfully.
    #[test]
    fn recovery_retries_a_failed_open_with_the_next_fresh_context() {
        let dropped = Rc::new(RefCell::new(Vec::new()));
        let mut opened = 0u32;
        let mut inits = 0u32;
        let mut pauses = 0u32;
        let outcome = init_with_fresh_opens(
            |_| {
                opened += 1;
                if opened == 1 {
                    Err(open_failure("device did not open"))
                } else {
                    Ok(fresh_ctx(9, &dropped))
                }
            },
            |_ctx, _| {
                inits += 1;
                Ok(())
            },
            || pauses += 1,
        );
        let (ctx, attempt) = outcome.expect("a later fresh open inits");
        assert_eq!(ctx.id, 9);
        assert_eq!(attempt, 2);
        assert_eq!(opened, 2);
        assert_eq!(inits, 1);
        assert!(
            dropped.borrow().is_empty(),
            "a failed open has no context to drop"
        );
        assert_eq!(pauses, 1);
    }

    #[test]
    fn external_decoder_passes_bytes_through_cat() {
        let mut dec = ExternalDecoder::spawn("cat").expect("spawn cat");
        let pkt = vec![0x47u8; 188];
        dec.feed(&pkt).expect("feed");
        let mut out = Vec::new();
        let deadline = Instant::now() + Duration::from_secs(2);
        while out.len() < 188 && Instant::now() < deadline {
            for chunk in dec.drain_output().expect("drain") {
                out.extend_from_slice(&chunk);
            }
            std::thread::sleep(Duration::from_millis(10));
        }
        assert_eq!(out, pkt);
        dec.stop();
    }

    #[test]
    fn external_decoder_reports_immediate_exit() {
        let mut dec = ExternalDecoder::spawn("false").expect("spawn false");
        let deadline = Instant::now() + Duration::from_secs(2);
        let mut got_err = None;
        while Instant::now() < deadline {
            match dec.drain_output() {
                Ok(_) => std::thread::sleep(Duration::from_millis(10)),
                Err(err) => {
                    got_err = Some(err);
                    break;
                }
            }
        }
        assert!(got_err.is_some(), "expected exit error from false");
        dec.stop();
    }

    /// [INVESTIGATE] The cross-thread stop flag: a request arms the dwell
    /// abort, and a reply timeout leaves a sticky overdue marker the actor
    /// consumes exactly once.
    #[test]
    fn a_timed_out_stop_leaves_one_overdue_marker() {
        let watch = StopWatch::default();
        assert!(!watch.pending());
        watch.request();
        assert!(watch.pending());
        watch.served();
        assert!(!watch.pending(), "a served stop disarms the dwell abort");
        assert!(!watch.take_overdue());
        watch.mark_overdue();
        assert!(watch.take_overdue(), "the actor sees the overdue stop");
        assert!(!watch.take_overdue(), "the marker is consumed once");
    }

    /// [INVESTIGATE] The reset helper is not allowed to hang the device thread:
    /// a child that outlives the bound is killed and reported, not joined
    /// forever.
    #[test]
    fn a_reset_helper_that_hangs_is_killed_at_the_bound() {
        let command = UsbResetCommand::parse("/bin/sleep 5");
        let started = Instant::now();
        let error = command
            .run(Duration::from_millis(100))
            .expect_err("the helper is killed at the bound");
        assert!(error.contains("timed out"), "{error}");
        assert!(
            started.elapsed() < Duration::from_secs(2),
            "the bound must win over the child's own sleep: {:?}",
            started.elapsed()
        );
    }

    /// [INVESTIGATE] A helper that exits quickly still reports its status to
    /// the caller, so the recovery log keeps the `usbreset` outcome.
    #[test]
    fn a_fast_reset_helper_reports_its_status() {
        let command = UsbResetCommand::parse("/bin/true");
        let status = command
            .run(Duration::from_secs(1))
            .expect("the helper runs");
        assert!(status.success());
    }

    /// [INVESTIGATE] Budgets that the 2026-11-13 failures pinned: the tune
    /// reply must outlive one real recovery (5 s settle + open/init + retry),
    /// the reset helper is bounded, and the refresh dwell is shorter than the
    /// stop reply bound so an ordinary stop is not starved.
    #[test]
    fn investigate_budgets_cover_the_observed_recovery_and_stop_bounds() {
        assert_eq!(TUNE_TIMEOUT, Duration::from_secs(20));
        assert_eq!(RECOVERY_RESET_TIMEOUT, Duration::from_secs(5));
        assert!(
            THUMB_GRAB_BUDGET < Duration::from_secs(5),
            "the refresh dwell must fit inside the 5 s stop bound"
        );
    }

    /// BRIEF-CCP21 item 2: the bench evidence raised the post-reset settle to
    /// 5 s; the attempt count and the 500 ms backoff are unchanged from CCP19.
    #[test]
    fn ccp21_recovery_budgets_are_the_briefed_ones() {
        assert_eq!(RECOVERY_SETTLE, Duration::from_secs(5));
        assert_eq!(RECOVERY_INIT_ATTEMPTS, 3);
        assert_eq!(RECOVERY_INIT_BACKOFF, Duration::from_millis(500));
    }

    #[test]
    fn ccp19_budgets_are_the_briefed_ones() {
        assert_eq!(STARTUP_ATTEMPTS, 5);
        assert!(STARTUP_BACKOFF >= Duration::from_secs(1));
        assert!(STARTUP_BACKOFF <= Duration::from_secs(2));
        assert_eq!(RECOVERY_INIT_ATTEMPTS, 3);
    }

    #[test]
    fn start_heal_predicate_covers_strand_exclusions_and_bound() {
        use super::{evaluate_start_heal, StartHealDecision};
        use crate::state::StartHealthSample;

        let stranded_sig = StartHealthSample {
            stream_running: true,
            descramble_enabled: true,
            descramble_state: "passthrough",
            descramble_keys: "waiting",
            descramble_input_bytes: 8_000_000,
            descramble_last_error: Some(
                "no clear CRC-valid PAT within the pre-gate cap: the stream is on a 0x17 grid (the core sink did not repair it to 0x47)".to_string(),
            ),
            validation: "pending",
        };
        assert_eq!(
            evaluate_start_heal(4_000_000, &stranded_sig, false, 0),
            StartHealDecision::Reroll("pre-gate/framing signature in last_error")
        );

        let stranded_keys_waiting = StartHealthSample {
            descramble_last_error: None,
            ..stranded_sig.clone()
        };
        assert_eq!(
            evaluate_start_heal(4_000_000, &stranded_keys_waiting, false, 0),
            StartHealDecision::Reroll("keys waiting with validation pending past bound")
        );

        // CA-free mux (e.g. Toshima ch37): no CA in PMT -> keys ok, validation ok, no signature.
        let ca_free_running = StartHealthSample {
            descramble_state: "running",
            descramble_keys: "ok",
            descramble_last_error: None,
            validation: "ok",
            ..stranded_sig.clone()
        };
        assert_eq!(
            evaluate_start_heal(4_000_000, &ca_free_running, false, 0),
            StartHealDecision::Done
        );
        let ca_free_passthrough = StartHealthSample {
            descramble_state: "passthrough",
            descramble_keys: "ok",
            descramble_last_error: None,
            validation: "ok",
            ..stranded_sig.clone()
        };
        assert_eq!(
            evaluate_start_heal(4_000_000, &ca_free_passthrough, false, 0),
            StartHealDecision::Done
        );

        // Recording lock held -> never restart.
        assert_eq!(
            evaluate_start_heal(4_000_000, &stranded_sig, true, 0),
            StartHealDecision::Done
        );

        // No input growth -> no-data/device class, not start-strand.
        assert_eq!(
            evaluate_start_heal(8_000_000, &stranded_sig, false, 0),
            StartHealDecision::Done
        );

        // Bound respected: 3rd strand (rerolls_used == 2) does not reroll.
        assert_eq!(
            evaluate_start_heal(4_000_000, &stranded_sig, false, 2),
            StartHealDecision::BoundReached("pre-gate/framing signature in last_error")
        );
    }

    #[test]
    fn guide_ring_saturation_warning_fires_only_at_cap() {
        assert!(super::guide_ring_saturation_warning(
            "scan",
            xit_sys::GUIDE_MAX_EVENTS - 1,
            Some(1023),
            527_142_000
        )
        .is_none());
        let msg = super::guide_ring_saturation_warning(
            "scan",
            xit_sys::GUIDE_MAX_EVENTS,
            Some(1100),
            527_142_000,
        )
        .expect("saturation warning must fire at GUIDE_MAX_EVENTS");
        assert!(msg.contains("saturated"), "{msg}");
        assert!(msg.contains("1024/1024"), "{msg}");
        assert!(msg.contains("seen=1100"), "{msg}");
    }

    #[test]
    fn cadence_eligibility_enforces_interval_and_idle_arbitration() {
        let base_ok = super::cadence_eligible(
            21_600,
            1_700_021_600,
            Some(1_700_000_000),
            true,
            true,
            true,
            true,
            true,
            true,
            true,
        );
        assert!(base_ok, "exact 6h elapsed and idle should be eligible");

        // Disabled when interval == 0.
        assert!(!super::cadence_eligible(
            0, 1_700_021_600, None, true, true, true, true, true, true, true
        ));
        // Before boot grace.
        assert!(!super::cadence_eligible(
            21_600, 1_700_021_600, None, false, true, true, true, true, true, true
        ));
        // Within backoff.
        assert!(!super::cadence_eligible(
            21_600, 1_700_021_600, None, true, false, true, true, true, true, true
        ));
        // Device not ready.
        assert!(!super::cadence_eligible(
            21_600, 1_700_021_600, None, true, true, false, true, true, true, true
        ));
        // Viewer active.
        assert!(!super::cadence_eligible(
            21_600, 1_700_021_600, None, true, true, true, false, true, true, true
        ));
        // Other job active.
        assert!(!super::cadence_eligible(
            21_600, 1_700_021_600, None, true, true, true, true, false, true, true
        ));
        // Recording active or within lead window.
        assert!(!super::cadence_eligible(
            21_600, 1_700_021_600, None, true, true, true, true, true, false, true
        ));
        // No locked muxes in scan store.
        assert!(!super::cadence_eligible(
            21_600, 1_700_021_600, None, true, true, true, true, true, true, false
        ));
        // Interval not yet elapsed (1s short of 6h).
        assert!(!super::cadence_eligible(
            21_600,
            1_700_021_599,
            Some(1_700_000_000),
            true,
            true,
            true,
            true,
            true,
            true,
            true
        ));
        // Never run before -> eligible immediately after boot grace.
        assert!(super::cadence_eligible(
            21_600, 1_700_000_000, None, true, true, true, true, true, true, true
        ));
    }
}

#[allow(clippy::too_many_arguments)]
fn cadence_eligible(
    guide_refresh_secs: u64,
    now_unix: u64,
    last_auto_refresh: Option<u64>,
    past_boot_grace: bool,
    past_backoff: bool,
    device_ready: bool,
    no_viewer_activity: bool,
    no_other_jobs: bool,
    no_recording_conflict: bool,
    has_locked_muxes: bool,
) -> bool {
    if guide_refresh_secs == 0
        || !past_boot_grace
        || !past_backoff
        || !device_ready
        || !no_viewer_activity
        || !no_other_jobs
        || !no_recording_conflict
        || !has_locked_muxes
    {
        return false;
    }
    match last_auto_refresh {
        Some(ts) => now_unix.saturating_sub(ts) >= guide_refresh_secs,
        None => true,
    }
}

fn guide_ring_saturation_warning(
    context: &str,
    count: usize,
    seen: Option<u32>,
    freq_hz: u64,
) -> Option<String> {
    if count < xit_sys::GUIDE_MAX_EVENTS {
        return None;
    }
    let seen_part = seen.map(|s| format!(", seen={s}")).unwrap_or_default();
    Some(format!(
        "{context} guide ring saturated ({count}/{} events{seen_part}, freq_hz={freq_hz}); older events may be evicted",
        xit_sys::GUIDE_MAX_EVENTS
    ))
}
