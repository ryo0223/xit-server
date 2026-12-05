//! The cached status snapshot: the single source of truth for `/api/status`.
//!
//! The device actor is the only writer of device and stream-lifecycle state;
//! `/api/status` reads the mutex-protected snapshot and never touches the device
//! (`PLAN-STEP2.md` section 5.1). Two stated exceptions, both narrow:
//!
//! - when a bounded job wait expires, the waiting thread records the fault text,
//!   because a wedged actor cannot record it (`BRIEF-STEP2-M3.md`);
//! - client accounting (delivered bytes/packets, the client list and their
//!   drops) is connection-thread state and lives in the streaming hub, so the
//!   snapshot renders it from `crate::stream::Hub` under that module's lock
//!   (`BRIEF-STEP2-M4.md` amendment A4.5). Counters only: lifecycle stays here.

use crate::guide;
use crate::hls::{choose_pids, EncoderPids, HlsView, LiveProgram};
use crate::recordings;
use crate::scan;
use crate::stream::{Hub, HubView};
use std::fmt::Write as _;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::Instant;

/// The `xit-server` version reported by `/api/status`.
pub(crate) const VERSION: &str = env!("CARGO_PKG_VERSION");

/// `XIT_SAT_IF_OFFSET_KHZ` from `src/core/include/xit/xit_protocol.h`.
const SAT_IF_OFFSET_KHZ: u64 = 10_678_000;
/// `XIT_SAT_DIVISOR` from `src/core/include/xit/xit_protocol.h`.
const SAT_DIVISOR: u64 = 4;

/// The profile list of `BRIEF-STEP2-M3.md` amendment A3.4, as amended by A4.5
/// and `BRIEF-STEP2-M6.md` A6.4: `full` is delivered from M4 on, `pids` from M6
/// on (one entry changed, the other two keep their exact earlier bytes), and
/// `transcode` stays `not_in_build` because this binary links no transcoder.
const PROFILES_JSON: &str = concat!(
    "[{\"id\":\"full\",\"state\":\"available\",\"reason\":null},",
    "{\"id\":\"pids\",\"state\":\"available\",\"reason\":null},",
    "{\"id\":\"transcode\",\"state\":\"not_in_build\",\"reason\":\"no transcoder in this build\"}]"
);

/// The two ISDB bands the tune route accepts.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) enum Band {
    Terrestrial,
    Satellite,
}

impl Band {
    /// The query-and-status spelling of the band.
    pub(crate) fn as_str(self) -> &'static str {
        match self {
            Band::Terrestrial => "isdb-t",
            Band::Satellite => "isdb-s",
        }
    }

    /// The status field's unit name (`PLAN-STEP2.md` section 5.2).
    pub(crate) fn wire_units(self) -> &'static str {
        match self {
            Band::Terrestrial => "khz",
            Band::Satellite => "sat_field",
        }
    }

    /// The wire field, computed for the response and the snapshot only.
    ///
    /// It is never sent anywhere: the core computes its own field from the
    /// frequency it is given.
    pub(crate) fn wire_field(self, freq_hz: u64) -> u64 {
        let khz = freq_hz / 1_000;
        match self {
            Band::Terrestrial => khz,
            Band::Satellite => khz.saturating_sub(SAT_IF_OFFSET_KHZ) / SAT_DIVISOR,
        }
    }
}

/// The device flags reported under `"device"`.
struct DeviceState {
    opened: bool,
    disconnected: bool,
    initialised: bool,
}

struct LockRecord {
    state: &'static str,
    byte: u8,
    at: Instant,
    polls: u64,
    /// [FIX8] The raw ISDB-S acquisition page (3 bytes), when the poll was a
    /// satellite one. `None` on terrestrial and on an old-style record, so the
    /// terrestrial status document keeps its exact pre-FIX8 shape.
    page: Option<[u8; 3]>,
}

/// The stream-lifecycle half of the frozen `"stream"` object (`BRIEF-STEP2-M4.md`
/// amendment A4.5). `bytes`, `packets`, `clients` and `client_drops` are rendered
/// from the hub; `dropped_bytes` is the C ring's drop delta for this run.
struct StreamState {
    running: bool,
    dropped_bytes: u64,
    start_rerolls: u64,
    stopped_reason: Option<&'static str>,
    last_error: Option<String>,
}

/// [STARTHEAL] Point-in-time snapshot of the stream + descramble gate signals
/// sampled by the start-health monitor.
#[derive(Clone, Debug)]
pub(crate) struct StartHealthSample {
    pub stream_running: bool,
    pub descramble_enabled: bool,
    pub descramble_state: &'static str,
    pub descramble_keys: &'static str,
    pub descramble_input_bytes: u64,
    pub descramble_last_error: Option<String>,
    pub validation: &'static str,
}

/// Per-programme gate record used by the HLS PID selector and status output.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct ProgramRecord {
    pub program_number: u32,
    pub flags: u32,
    pub video_pid: u32,
    pub audio_pid: u32,
    pub total_packets: u64,
    pub undecrypted_packets: u64,
    pub ecm_unpurchased: u32,
    pub window_packets: u32,
    pub window_undecrypted: u32,
    pub video_clean: u32,
    pub audio_clean: u32,
    pub video_headers: u32,
    pub audio_headers: u32,
    pub audio_window_packets: u32,
    pub audio_window_undecrypted: u32,
}

pub(crate) const PROGRAM_DECODABLE: u32 = 0x1;
pub(crate) const PROGRAM_WINDOW_READY: u32 = 0x2;

/// Status of the external decoder pipe, as published by the actor.
struct DescrambleState {
    enabled: bool,
    card: &'static str,
    keys: &'static str,
    state: &'static str,
    psi: &'static str,
    backend: String,
    transform: String,
    programs: u32,
    input_bytes: u64,
    output_bytes: u64,
    undecrypted: u64,
    ecm_unpurchased: u64,
    /// [LATCHFIX] The gate's per-programme decodability report, in the
    /// decoder's PAT order. Empty when the filter is disabled or has no
    /// decoder yet.
    gate_programs: Vec<ProgramRecord>,
    last_error: Option<String>,
    /// Output validator view (see `DescrambleRecord`).
    validation: &'static str,
    video_pid: u32,
    seq_headers: u64,
    video_pes: u64,
    video_packets: u64,
    validation_failures: u32,
    recoveries: u32,
    validation_reason: Option<String>,
    /// See `DescrambleRecord::rearm_incomplete`. Cleared by `reset_for_tune`.
    rearm_incomplete: u64,
    /// See `DescrambleRecord::psi_ecm_len`.
    psi_ecm_len: u32,
}

impl DescrambleState {
    /// A successful tune ends the previous multiplex's decoder gate verdict.
    /// The gate for the new channel does not exist until the next stream
    /// starts, so the old run's `running`/`keys ok`/`validation ok` must not
    /// carry across the tune.
    fn reset_for_tune(&mut self) {
        if !self.enabled {
            return;
        }
        self.keys = "waiting";
        self.state = "waiting_psi";
        self.psi = "unknown";
        self.programs = 0;
        self.gate_programs.clear();
        self.input_bytes = 0;
        self.output_bytes = 0;
        self.undecrypted = 0;
        self.ecm_unpurchased = 0;
        self.last_error = None;
        self.validation = "pending";
        self.video_pid = 0;
        self.seq_headers = 0;
        self.video_pes = 0;
        self.video_packets = 0;
        self.validation_failures = 0;
        self.recoveries = 0;
        self.validation_reason = None;
        self.rearm_incomplete = 0;
        self.psi_ecm_len = 0;
    }

    fn disabled() -> Self {
        Self {
            enabled: false,
            card: "absent",
            keys: "waiting",
            state: "disabled",
            psi: "unknown",
            backend: "none".to_string(),
            transform: "none".to_string(),
            programs: 0,
            input_bytes: 0,
            output_bytes: 0,
            undecrypted: 0,
            ecm_unpurchased: 0,
            gate_programs: Vec::new(),
            last_error: None,
            validation: "pending",
            video_pid: 0,
            seq_headers: 0,
            video_pes: 0,
            video_packets: 0,
            validation_failures: 0,
            recoveries: 0,
            validation_reason: None,
            rearm_incomplete: 0,
            psi_ecm_len: 0,
        }
    }
}

/// One status snapshot for the external decoder pipe, as published by the actor.
#[derive(Clone)]
pub(crate) struct DescrambleRecord {
    pub enabled: bool,
    pub card: u32,
    pub keys: u32,
    pub state: u32,
    pub psi: u32,
    pub programs: u32,
    pub input_bytes: u64,
    pub output_bytes: u64,
    pub undecrypted: u64,
    pub ecm_unpurchased: u64,
    /// [LATCHFIX] The gate's programme report from the same read, PAT ordered.
    pub gate_programs: Vec<ProgramRecord>,
    pub last_error_code: i32,
    pub card_backend: String,
    pub transform: String,
    pub last_error: String,
    /// Validation state: 0 pending, 1 ok, 2 failing, 3 degraded, 4 recovering.
    pub validation: u32,
    pub video_pid: u32,
    pub seq_headers: u64,
    pub video_pes: u64,
    pub video_packets: u64,
    pub validation_failures: u32,
    pub recoveries: u32,
    pub validation_reason: String,
    /// Retained status diagnostic field (0 for external decoder).
    pub rearm_incomplete: u64,
    /// Retained status diagnostic field (0 for external decoder).
    pub psi_ecm_len: u32,
}

struct Limits {
    max_clients: usize,
    ring_bytes: u64,
    read_chunk: usize,
}

/// [T6] Idle-only 8-day guide cadence telemetry surfaced in `GET /api/status`.
#[derive(Clone, Debug, Default, Eq, PartialEq)]
pub(crate) struct GuideCadenceStatus {
    pub(crate) enabled: bool,
    pub(crate) interval_secs: u64,
    pub(crate) lead_secs: u64,
    pub(crate) running: bool,
    pub(crate) last_auto_refresh: Option<u64>,
    pub(crate) next_eligible_at: Option<u64>,
    pub(crate) last_outcome: Option<String>,
    pub(crate) last_preempt_reason: Option<String>,
}

struct Snapshot {
    started: Instant,
    backend: &'static str,
    device: DeviceState,
    band: Option<Band>,
    freq_hz: Option<u64>,
    tune: Option<(u64, &'static str)>,
    lock: Option<LockRecord>,
    stream: StreamState,
    /// The external decoder's last published status.
    descramble: DescrambleState,
    /// [FIX2C] True once this run has delivered at least one byte to the pump.
    /// The start job waits for it (bounded) so a started-but-silent device
    /// fails fast instead of looking like a successful start with 0 bytes.
    stream_has_data: bool,
    limits: Limits,
    /// [FIX5] The per-target scan store and the current async job. The actor is
    /// their only writer; the HTTP layer reads them under this same mutex.
    store: scan::Store,
    job: Option<scan::Job>,
    /// The server's `--scan-store` path, shown on the settings view.
    scan_store_path: String,
    /// [FIX5] The target of the current (or last) tune: the access-triggered
    /// refresh serves it first.
    last_tune_target: Option<scan::Target>,
    /// [FIX5] The live EIT view of the running stream (Amendment 6(a)).
    live_services: Vec<scan::Service>,
    /// [LATCHFIX] The same live PSI view's programme PIDs, kept in ABI record
    /// form because the encoder needs both elementary PIDs and the scan
    /// store's service type intentionally carries only the video one.
    live_programs: Vec<LiveProgram>,
    live_target: Option<scan::Target>,
    live_freq_hz: Option<u64>,
    /// [EPG] The EIT schedule guide (its own `--guide-store` document).
    guide: guide::Store,
    /// The server's `--guide-store` path, for the save and the API's honesty.
    guide_path: String,
    /// [T6] Idle-only automatic 8-day guide refresh cadence status.
    guide_cadence: GuideCadenceStatus,
}

/// The mutex-protected snapshot shared by the actor and the HTTP threads.
pub(crate) struct Shared {
    inner: Mutex<Snapshot>,
    hub: Arc<Hub>,
    /// [ENRICH] Serializes store saves: the actor and the background still
    /// grabber both write the same tmp file, and an interleaved write would
    /// corrupt it before the rename.
    save_lock: Mutex<()>,
    /// [EPG] The timer-recording index. A second mutex, not part of the
    /// snapshot, because the actor writes it on its own cadence and the HTTP
    /// list/delete paths must not widen the status lock.
    recordings: Mutex<recordings::Store>,
    recordings_dir: std::path::PathBuf,
    recordings_path: std::path::PathBuf,
    record_sink: recordings::SinkSpec,
    record_cmd: String,
    ffprobe: String,
    push_cminc: Mutex<std::collections::HashMap<String, crate::cminc::IncrementalJob>>,
    ingest_sweep: bool,
    ingest_settle_age: std::time::Duration,
    ingest_sweep_interval: std::time::Duration,
    tombstones: Mutex<std::collections::VecDeque<(String, Instant)>>,
    zero_byte_logged: Mutex<std::collections::HashSet<String>>,
    #[cfg(test)]
    disk_free_override: Mutex<Option<u64>>,
    /// [EPG] The last guide save (Unix seconds). The live poll merges once a
    /// second; rewriting the document every second would be pointless churn,
    /// so a coverage-only change is flushed at most every 30 s.
    guide_saved_at: AtomicU64,
}

/// [EPG] One `/api/guide` service object.
#[allow(clippy::too_many_arguments)]
fn write_guide_service(
    out: &mut String,
    guide: &guide::Store,
    band: &str,
    target: &str,
    freq_hz: u64,
    service_id: u16,
    service_name: &str,
    from: u64,
    to: u64,
) {
    out.push_str("{\"band\":");
    out.push_str(&scan::quote_public(band));
    out.push_str(",\"target\":");
    out.push_str(&scan::quote_public(target));
    out.push_str(",\"freq_hz\":");
    out.push_str(&freq_hz.to_string());
    out.push_str(",\"service_id\":");
    out.push_str(&service_id.to_string());
    out.push_str(",\"service_name\":");
    out.push_str(&scan::quote_public(service_name));
    let coverage = guide.coverage(band, freq_hz, service_id);
    out.push_str(",\"coverage\":{\"first_event\":");
    match coverage.first_event {
        Some(value) => out.push_str(&value.to_string()),
        None => out.push_str("null"),
    }
    out.push_str(",\"last_event\":");
    match coverage.last_event {
        Some(value) => out.push_str(&value.to_string()),
        None => out.push_str("null"),
    }
    out.push_str(",\"updated_at\":");
    match coverage.updated_at {
        Some(value) => out.push_str(&value.to_string()),
        None => out.push_str("null"),
    }
    out.push_str("},\"events\":");
    out.push_str(&guide::events_json(
        &guide.window(band, freq_hz, service_id, from, to),
    ));
    out.push('}');
}

impl Shared {
    /// Builds the initial snapshot; `started` is the uptime reference point.
    pub(crate) fn new(
        backend: &'static str,
        max_clients: usize,
        ring_bytes: u64,
        read_chunk: usize,
        hub: Arc<Hub>,
        store: scan::Store,
        scan_store_path: String,
        guide: guide::Store,
        guide_path: String,
        recordings: recordings::Store,
        recordings_dir: std::path::PathBuf,
    ) -> Self {
        let recordings_path = recordings::index_path_beside(std::path::Path::new(&guide_path));
        let last_auto_refresh = guide.last_auto_refresh;
        Self {
            inner: Mutex::new(Snapshot {
                started: Instant::now(),
                backend,
                device: DeviceState {
                    opened: false,
                    disconnected: false,
                    initialised: false,
                },
                band: None,
                freq_hz: None,
                tune: None,
                lock: None,
                stream: StreamState {
                    running: false,
                    dropped_bytes: 0,
                    start_rerolls: 0,
                    stopped_reason: None,
                    last_error: None,
                },
                descramble: DescrambleState::disabled(),
                stream_has_data: false,
                limits: Limits {
                    max_clients,
                    ring_bytes,
                    read_chunk,
                },
                store,
                job: None,
                scan_store_path,
                last_tune_target: None,
                live_services: Vec::new(),
                live_programs: Vec::new(),
                live_target: None,
                live_freq_hz: None,
                guide,
                guide_path,
                guide_cadence: GuideCadenceStatus {
                    last_auto_refresh,
                    ..GuideCadenceStatus::default()
                },
            }),
            hub,
            save_lock: Mutex::new(()),
            recordings: Mutex::new(recordings),
            recordings_dir,
            recordings_path,
            record_sink: recordings::SinkSpec::Local,
            record_cmd: "ffmpeg".to_string(),
            ffprobe: "ffprobe".to_string(),
            push_cminc: Mutex::new(std::collections::HashMap::new()),
            ingest_sweep: false,
            ingest_settle_age: std::time::Duration::from_secs(30),
            ingest_sweep_interval: std::time::Duration::from_secs(60),
            tombstones: Mutex::new(std::collections::VecDeque::new()),
            zero_byte_logged: Mutex::new(std::collections::HashSet::new()),
            #[cfg(test)]
            disk_free_override: Mutex::new(None),
            guide_saved_at: AtomicU64::new(0),
        }
    }

    pub(crate) fn with_ingest_sweep(mut self, enabled: bool) -> Self {
        self.ingest_sweep = enabled;
        self
    }

    pub(crate) fn with_ingest_sweep_timings(
        mut self,
        settle_age: std::time::Duration,
        sweep_interval: std::time::Duration,
    ) -> Self {
        self.ingest_settle_age = settle_age;
        self.ingest_sweep_interval = sweep_interval.max(std::time::Duration::from_millis(50));
        self
    }

    pub(crate) fn with_record_sink(mut self, sink: recordings::SinkSpec) -> Self {
        self.record_sink = sink;
        self
    }

    pub(crate) fn with_record_tools(mut self, record_cmd: String, ffprobe: String) -> Self {
        self.record_cmd = record_cmd;
        self.ffprobe = ffprobe;
        self
    }

    pub(crate) fn record_sink(&self) -> &recordings::SinkSpec {
        &self.record_sink
    }

    #[cfg(test)]
    pub(crate) fn set_disk_free_override(&self, free: Option<u64>) {
        *self
            .disk_free_override
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner()) = free;
    }

    fn current_disk_free(&self) -> Option<u64> {
        #[cfg(test)]
        if let Some(free) = *self
            .disk_free_override
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
        {
            return Some(free);
        }
        recordings::free_bytes(&self.recordings_dir)
    }

    /// Locks the snapshot, recovering from a panic in another writer.
    fn locked(&self) -> MutexGuard<'_, Snapshot> {
        self.inner
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
    }

    fn with<T>(&self, update: impl FnOnce(&mut Snapshot) -> T) -> T {
        let mut snapshot = self.locked();
        update(&mut snapshot)
    }

    /// Records that the actor opened (or dropped) the device.
    pub(crate) fn set_opened(&self, opened: bool) {
        self.with(|snapshot| snapshot.device.opened = opened);
    }

    /// [TRANSFORM-DEBUG2] The card word of the last published descramble
    /// status (`ok`, `absent`, `error`). The actor uses it for one startup log
    /// line, so a degraded card session is visible in the log and not only in
    /// `/api/status`.
    pub(crate) fn descramble_card_state(&self) -> &'static str {
        let mut card = "absent";

        self.with(|snapshot| card = snapshot.descramble.card);
        card
    }

    /// [STARTHEAL] Records one bounded stream-start reroll in the cumulative
    /// `/api/status` counter.
    pub(crate) fn record_stream_start_reroll(&self) {
        self.with(|snapshot| {
            snapshot.stream.start_rerolls += 1;
        });
    }

    /// [STARTHEAL] Reads the stream + descramble gate fields the start-health
    /// monitor evaluates.
    pub(crate) fn start_health_sample(&self) -> StartHealthSample {
        self.with(|snapshot| StartHealthSample {
            stream_running: snapshot.stream.running,
            descramble_enabled: snapshot.descramble.enabled,
            descramble_state: snapshot.descramble.state,
            descramble_keys: snapshot.descramble.keys,
            descramble_input_bytes: snapshot.descramble.input_bytes,
            descramble_last_error: snapshot.descramble.last_error.clone(),
            validation: snapshot.descramble.validation,
        })
    }

    /// Records one external decoder status snapshot. The actor is the only
    /// writer; the HTTP layer renders it from the same snapshot.
    pub(crate) fn record_descramble(&self, record: DescrambleRecord) {
        let card = match record.card {
            0 => "ok",
            1 => "absent",
            _ => "error",
        };
        let keys = if record.keys != 0 { "ok" } else { "waiting" };
        let state = if !record.enabled {
            "disabled"
        } else {
            match record.state {
                0 => "passthrough",
                1 => "waiting_psi",
                2 => "running",
                4 => "degraded",
                _ => "error",
            }
        };
        let psi = match record.psi {
            1 => "standard",
            2 => "absent",
            _ => "unknown",
        };
        let last_error = if !record.last_error.is_empty() {
            Some(record.last_error)
        } else if record.last_error_code != 0 {
            Some(format!("status {}", record.last_error_code))
        } else {
            None
        };
        let validation = match record.validation {
            1 => "ok",
            2 => "failing",
            3 => "degraded",
            4 => "recovering",
            _ => "pending",
        };
        let validation_reason = if record.validation_reason.is_empty() {
            None
        } else {
            Some(record.validation_reason)
        };
        self.with(|snapshot| {
            snapshot.descramble = DescrambleState {
                enabled: record.enabled,
                card,
                keys,
                state,
                psi,
                backend: record.card_backend,
                transform: record.transform,
                programs: record.programs,
                input_bytes: record.input_bytes,
                output_bytes: record.output_bytes,
                undecrypted: record.undecrypted,
                ecm_unpurchased: record.ecm_unpurchased,
                gate_programs: record.gate_programs,
                last_error,
                validation,
                video_pid: record.video_pid,
                seq_headers: record.seq_headers,
                video_pes: record.video_pes,
                video_packets: record.video_packets,
                validation_failures: record.validation_failures,
                recoveries: record.recoveries,
                validation_reason,
                rearm_incomplete: record.rearm_incomplete,
                psi_ecm_len: record.psi_ecm_len,
            };
        });
    }

    /// True while the last published output validation is degraded.
    pub(crate) fn descramble_degraded(&self) -> bool {
        let mut degraded = false;

        self.with(|snapshot| {
            degraded = snapshot.descramble.state == "degraded";
        });
        degraded
    }

    /// BRIEF-CCP19 B3: records that the device context is known-disconnected.
    ///
    /// The actor sets this only on an ABI `disconnected` status (or when a
    /// recovery cannot reopen/reinitialise); a successful device command clears
    /// it. `/api/status` reports the flag and the next tune may start with a
    /// recovery instead of a doomed command.
    pub(crate) fn set_disconnected(&self, disconnected: bool) {
        self.with(|snapshot| snapshot.device.disconnected = disconnected);
    }

    /// True when the actor knows the context is disconnected (B3).
    pub(crate) fn is_disconnected(&self) -> bool {
        self.with(|snapshot| snapshot.device.disconnected)
    }

    /// Records the initialised flag (the actor, after an init job).
    pub(crate) fn set_initialised(&self, initialised: bool) {
        self.with(|snapshot| snapshot.device.initialised = initialised);
    }

    /// True when the actor has completed the captured init replay.
    pub(crate) fn is_initialised(&self) -> bool {
        self.with(|snapshot| snapshot.device.initialised)
    }

    /// True while the actor believes a TS stream is running.
    pub(crate) fn is_streaming(&self) -> bool {
        self.with(|snapshot| snapshot.stream.running)
    }

    /// True once a tune has succeeded (FIX2: the lock refresher only runs for a
    /// device that is tuned, so an untuned fake or a bare init never gets a
    /// lock record from a periodic read).
    pub(crate) fn has_tune(&self) -> bool {
        self.with(|snapshot| snapshot.band.is_some())
    }

    /// FIX2B: true when the cached lock record is a live one (`sync` or
    /// `locked`), i.e. the only states in which the vendor sends its 62-frame
    /// measurement block. The actor's periodic refresh is gated on this, so an
    /// unlocked/empty channel issues no measurement traffic after the tune.
    pub(crate) fn lock_is_live(&self) -> bool {
        self.with(|snapshot| {
            snapshot
                .lock
                .as_ref()
                .map(|lock| lock.byte == 0x02 || lock.byte == 0x03)
                .unwrap_or(false)
        })
    }

    /// Records (or clears) the last device error text.
    pub(crate) fn record_last_error(&self, message: Option<String>) {
        self.with(|snapshot| snapshot.stream.last_error = message);
    }

    /// Records a successful tune.
    ///
    /// The lock record describes one *acquisition*, so a new tune starts a new
    /// one: the previous record is cleared, and the tune job's own poll loop
    /// fills it in again from 1 (`BRIEF-STEP2-M5.md` amendment A5.2). A failed
    /// tune never reaches this method, so it clears nothing: the old record is
    /// still the truth about the still-current tuning.
    pub(crate) fn record_tune(&self, band: Band, freq_hz: u64, wire_field: u64) {
        self.with(|snapshot| {
            snapshot.band = Some(band);
            snapshot.freq_hz = Some(freq_hz);
            snapshot.tune = Some((wire_field, band.wire_units()));
            snapshot.lock = None;
            snapshot.last_tune_target = Some(scan::Target::of_tune(band.as_str(), freq_hz));
            snapshot.live_services.clear();
            snapshot.live_target = snapshot.last_tune_target;
            snapshot.live_freq_hz = Some(freq_hz);
            snapshot.descramble.reset_for_tune();
        });
    }

    /// Records one lock poll and returns this acquisition's poll count,
    /// including the poll just recorded (A5.2).
    ///
    /// [FIX8] `page` is the raw 3-byte satellite acquisition page, or `None`
    /// for a terrestrial poll. It is carried alongside the mapped byte so
    /// `/api/status` can show both.
    pub(crate) fn record_lock(&self, byte: u8, state: &'static str, page: Option<[u8; 3]>) -> u64 {
        self.with(|snapshot| {
            let polls = snapshot.lock.as_ref().map_or(1, |lock| lock.polls + 1);
            snapshot.lock = Some(LockRecord {
                state,
                byte,
                at: Instant::now(),
                polls,
                page,
            });
            polls
        })
    }

    /// FIX2: records a periodic lock refresh while tuned.
    ///
    /// The byte, the state and the age move; the acquisition's `polls` count
    /// does not, because it describes the post-tune acquisition, not the
    /// refresher. If no record exists yet (the tune's first poll failed), this
    /// starts one at poll 1 so `/api/status` still reports the observed state.
    pub(crate) fn refresh_lock(&self, byte: u8, state: &'static str, page: Option<[u8; 3]>) {
        self.with(|snapshot| {
            let polls = snapshot.lock.as_ref().map_or(1, |lock| lock.polls);
            snapshot.lock = Some(LockRecord {
                state,
                byte,
                at: Instant::now(),
                polls,
                page,
            });
        });
    }

    /// [FIX5] Starts a scan or refresh job. Returns false when one is already
    /// active; the caller then refuses (manual) or coalesces (auto).
    pub(crate) fn scan_job_start(&self, job: scan::Job) -> bool {
        self.with(|snapshot| {
            if snapshot
                .job
                .as_ref()
                .map(scan::Job::is_active)
                .unwrap_or(false)
            {
                return false;
            }
            snapshot.job = Some(job);
            true
        })
    }

    /// [FIX5] The current job, if any.
    pub(crate) fn scan_job(&self) -> Option<scan::Job> {
        self.locked().job.clone()
    }

    /// [FIX5] Sets the current target's total (a refresh learns it from the
    /// store's locked set).
    pub(crate) fn scan_job_set_total(&self, target: scan::Target, total: u32) {
        self.with(|snapshot| {
            if let Some(job) = snapshot.job.as_mut() {
                job.set_total(target, total);
            }
        });
    }

    /// [FIX5] Records one completed row on the current job target.
    pub(crate) fn scan_job_advance(&self) {
        self.with(|snapshot| {
            if let Some(job) = snapshot.job.as_mut() {
                job.advance();
            }
        });
    }

    /// [FIX5] Moves the job to its next target; false when it is complete.
    pub(crate) fn scan_job_next_target(&self) -> bool {
        self.with(|snapshot| match snapshot.job.as_mut() {
            Some(job) => job.next_target(),
            None => false,
        })
    }

    /// [FIX5] The refresh's queued -> running transition (the tuner became
    /// free).
    pub(crate) fn scan_job_running(&self) {
        self.with(|snapshot| {
            if let Some(job) = snapshot.job.as_mut() {
                job.phase = scan::JobPhase::Running;
            }
        });
    }

    /// [FIX5] Marks the job done.
    pub(crate) fn scan_job_finish(&self) {
        self.with(|snapshot| {
            if let Some(job) = snapshot.job.as_mut() {
                job.finish();
            }
        });
    }

    /// [FIX5] Marks the job failed, keeping the partial store.
    pub(crate) fn scan_job_fail(&self, message: impl Into<String>) {
        self.with(|snapshot| {
            if let Some(job) = snapshot.job.as_mut() {
                job.fail(message);
            }
        });
    }

    /// [FIX5] Replaces one target's section in the store.
    pub(crate) fn store_replace(&self, target: scan::Target, section: scan::Section) {
        self.with(|snapshot| snapshot.store.replace(target, section));
    }

    /// [FIX5] A clone of the store for the atomic save (the file I/O runs
    /// outside the lock).
    pub(crate) fn store_clone(&self) -> scan::Store {
        self.locked().store.clone()
    }

    /// [FIX5] The `--scan-store` path shown on the settings view.
    pub(crate) fn scan_store_path(&self) -> String {
        self.locked().scan_store_path.clone()
    }

    /// [FIX5] The target of the current (or last) tune.
    pub(crate) fn last_tune_target(&self) -> Option<scan::Target> {
        self.locked().last_tune_target
    }

    /// [FIX5] `GET /api/scan`: the store plus the current job and its path.
    pub(crate) fn scan_body(&self) -> String {
        let snapshot = self.locked();
        let job = snapshot.job.as_ref();
        let mut out = String::with_capacity(2048);
        out.push_str("{\"store_path\":");
        out.push_str(&scan::quote_public(&snapshot.scan_store_path));
        out.push_str(",\"job\":");
        match job {
            Some(job) => out.push_str(&job.to_json()),
            None => out.push_str("null"),
        }
        out.push_str(",\"targets\":");
        out.push_str(&snapshot.store.api_targets_json(job));
        out.push('}');
        out
    }

    /// [FIX5] `GET /api/scan?target=...`: one target's section.
    pub(crate) fn scan_target_body(&self, target: scan::Target) -> String {
        let snapshot = self.locked();
        snapshot.store.target_json(target, snapshot.job.as_ref())
    }

    /// [ENRICH] The tuned target and frequency the live view belongs to.
    pub(crate) fn live_focus(&self) -> Option<(scan::Target, u64)> {
        let snapshot = self.locked();
        Some((snapshot.live_target?, snapshot.live_freq_hz?))
    }

    /// [ENRICH] Merges a live EIT view into the stored row of the tuned
    /// frequency and saves the store when a title or window actually moved.
    pub(crate) fn merge_live_services(&self, services: &[scan::Service]) {
        let (target, freq_hz) = {
            let snapshot = self.locked();
            match (snapshot.live_target, snapshot.live_freq_hz) {
                (Some(target), Some(freq_hz)) => (target, freq_hz),
                _ => return,
            }
        };
        let stats = self.with(|snapshot| {
            snapshot
                .store
                .merge_placed_services(target, freq_hz, services)
        });
        let changed = stats.changed;
        if changed {
            self.with(|snapshot| snapshot.store.attach_thumbs());
            let _ = self.save_store();
        }
    }

    // ---------------------------------------------------------------- [EPG]

    /// [EPG] Merges one capture/live batch of schedule events into the guide
    /// and saves the document when anything changed.
    pub(crate) fn merge_guide(
        &self,
        band: &str,
        freq_hz: u64,
        records: &[xit_sys::GuideEventRecord],
    ) -> bool {
        let events = guide::events_from_records(band, freq_hz, records);
        if events.is_empty() {
            return false;
        }
        let now = scan::now_unix();
        let changed = self.with(|snapshot| snapshot.guide.merge(&events, now));
        if changed {
            let last = self.guide_saved_at.load(Ordering::Relaxed);
            if now.saturating_sub(last) >= 30 {
                self.guide_saved_at.store(now, Ordering::Relaxed);
                let _ = self.save_guide();
            }
        }
        changed
    }

    /// Atomically saves the guide (the same serialization as the scan store).
    pub(crate) fn save_guide(&self) -> std::io::Result<()> {
        let _guard = self
            .save_lock
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        let (store, path) = self.with(|snapshot| {
            (
                snapshot.guide.clone(),
                std::path::PathBuf::from(&snapshot.guide_path),
            )
        });
        store.save(&path)
    }

    /// [T6] Configures cadence parameters in `/api/status`.
    pub(crate) fn set_guide_cadence_config(&self, interval_secs: u64, lead_secs: u64) {
        self.with(|snapshot| {
            snapshot.guide_cadence.enabled = interval_secs > 0;
            snapshot.guide_cadence.interval_secs = interval_secs;
            snapshot.guide_cadence.lead_secs = lead_secs;
            if interval_secs > 0 {
                snapshot.guide_cadence.next_eligible_at = snapshot
                    .guide_cadence
                    .last_auto_refresh
                    .map(|ts| ts.saturating_add(interval_secs));
            } else {
                snapshot.guide_cadence.next_eligible_at = None;
            }
        });
    }

    /// [T6] Updates cadence telemetry under the snapshot lock.
    pub(crate) fn update_guide_cadence<F: FnOnce(&mut GuideCadenceStatus)>(&self, f: F) {
        self.with(|snapshot| f(&mut snapshot.guide_cadence));
    }

    /// [T6] Returns the persisted `last_auto_refresh` timestamp, if any.
    pub(crate) fn guide_last_auto_refresh(&self) -> Option<u64> {
        self.with(|snapshot| snapshot.guide.last_auto_refresh)
    }

    /// [T6] Records `last_auto_refresh` on both the persisted guide store and
    /// the live status snapshot.
    pub(crate) fn set_guide_last_auto_refresh(&self, ts: u64) {
        self.with(|snapshot| {
            snapshot.guide.last_auto_refresh = Some(ts);
            snapshot.guide_cadence.last_auto_refresh = Some(ts);
            if snapshot.guide_cadence.interval_secs > 0 {
                snapshot.guide_cadence.next_eligible_at =
                    Some(ts.saturating_add(snapshot.guide_cadence.interval_secs));
            }
        });
    }

    /// [T6] Clears tune/lock/live PSI state left behind by a cadence mux visit
    /// when no viewer is active.
    pub(crate) fn clear_cadence_tune_state(&self) {
        self.with(|snapshot| {
            snapshot.band = None;
            snapshot.freq_hz = None;
            snapshot.tune = None;
            snapshot.lock = None;
            snapshot.last_tune_target = None;
            snapshot.live_services.clear();
            snapshot.live_programs.clear();
            snapshot.live_target = None;
            snapshot.live_freq_hz = None;
        });
    }

    /// [T6] Collects every `Lock::Locked` row across all targets in scan-store order.
    pub(crate) fn scan_locked_muxes(&self) -> Vec<(scan::Target, scan::Row)> {
        self.with(|snapshot| {
            let mut out = Vec::new();
            for target in [
                scan::Target::Terrestrial,
                scan::Target::Bs,
                scan::Target::Cs,
            ] {
                if let Some(section) = snapshot.store.section(target) {
                    for idx in section.refreshable_indices() {
                        if let Some(row) = section.results.get(idx) {
                            out.push((target, row.clone()));
                        }
                    }
                }
            }
            out
        })
    }

    /// [EPG] `GET /api/guide`: every service in the scan store, its events in
    /// [from, to) and a coverage object. A service with no guide data answers
    /// with an empty list and a null coverage stamp, never a fabricated grid.
    pub(crate) fn guide_body(&self, from: u64, to: u64) -> String {
        let snapshot = self.locked();
        let mut out = String::with_capacity(4096);
        out.push_str("{\"from\":");
        out.push_str(&from.to_string());
        out.push_str(",\"to\":");
        out.push_str(&to.to_string());
        out.push_str(",\"updated_at\":");
        out.push_str(&snapshot.guide.updated_at().to_string());
        out.push_str(",\"services\":[");
        /* [GHOSTDEDUP] One column list for the whole document, in scan-store
         * order, so the first service of a (band, freq) group is that group's
         * primary. Mirrored terrestrial sub-services collapse at this
         * presentation layer only: the scan store keeps every service, its
         * tuning keys and its direct API. */
        /* [EPG] `all_columns` also carries a guide-only service the scan store
         * does not know (an empty scan store, a first tune straight to a
         * channel): its name is empty and the UI falls back to the service id,
         * which is more honest than inventing one. */
        let columns = guide::all_columns(&snapshot.store, &snapshot.guide);
        let keep = guide::mirrored_columns(&snapshot.guide, &columns, from, to);
        let mut first = true;
        for (index, column) in columns.iter().enumerate() {
            if !keep[index] {
                continue;
            }
            if !first {
                out.push(',');
            }
            first = false;
            write_guide_service(
                &mut out,
                &snapshot.guide,
                &column.band,
                scan::Target::of_tune(&column.band, column.freq_hz).as_str(),
                column.freq_hz,
                column.service_id,
                &column.name,
                from,
                to,
            );
        }
        out.push_str("]}");
        out
    }

    /// [EPG] The event a reservation body names.
    pub(crate) fn guide_find_event(
        &self,
        band: &str,
        freq_hz: u64,
        service_id: u16,
        event_id: u16,
        start: Option<u64>,
        now: u64,
    ) -> Option<guide::Event> {
        self.locked()
            .guide
            .find_event(band, freq_hz, service_id, event_id, start, now)
    }

    /// [EPG] The scan store's name for one service, if it knows it.
    pub(crate) fn service_name(&self, band: &str, freq_hz: u64, service_id: u16) -> Option<String> {
        let snapshot = self.locked();
        for target in scan::TARGETS {
            let Some(section) = snapshot.store.section(target) else {
                continue;
            };
            for row in &section.results {
                if row.band() != band || row.freq_hz != freq_hz {
                    continue;
                }
                for service in &row.services {
                    if service.service_id == service_id {
                        return Some(service.service_name.clone());
                    }
                }
            }
        }
        None
    }

    /// The (band, freq_hz) a tune belongs to, for live guide merges.
    pub(crate) fn live_focus_band(&self) -> Option<(String, u64)> {
        let snapshot = self.locked();
        let target = snapshot.live_target?;
        let freq_hz = snapshot.live_freq_hz?;
        Some((target.band().to_string(), freq_hz))
    }

    // --------------------------------------------------------- [EPG] recording

    pub(crate) fn recordings_dir(&self) -> std::path::PathBuf {
        self.recordings_dir.clone()
    }

    /// `GET /api/recordings`.
    pub(crate) fn recordings_json(&self) -> String {
        let free = self.current_disk_free();
        let floor = recordings::disk_floor_bytes(&self.record_sink);
        let store = self
            .recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        store.to_json(free, floor)
    }

    /// `POST /api/recordings`: refuses when the disk is below the active sink floor.
    pub(crate) fn recording_reserve(
        &self,
        event: &guide::Event,
        service_name: &str,
        cm_policy: recordings::CmPolicy,
    ) -> Result<recordings::Entry, String> {
        let floor = recordings::disk_floor_bytes(&self.record_sink);
        if recordings::disk_below_floor_for(self.current_disk_free(), floor) {
            return Err("disk_low".to_string());
        }
        let now = scan::now_unix();
        let mut store = self
            .recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        let entry = store.reserve(event, service_name, cm_policy, now)?;
        let _ = store.save(&self.recordings_path);
        Ok(entry)
    }

    /// `POST /api/recordings/push/start`: registers an incoming pushed recording
    /// in `State::Recording` and starts `CMINC` when `cm_policy == Cut`.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn recording_push_start(
        &self,
        id: &str,
        band: &str,
        freq_hz: u64,
        service_id: u16,
        event_id: u16,
        title: &str,
        service_name: &str,
        cm_policy: recordings::CmPolicy,
        start: u64,
        end: u64,
    ) -> Result<(recordings::Entry, bool), String> {
        let floor = recordings::disk_floor_bytes(&self.record_sink);
        if recordings::disk_below_floor_for(self.current_disk_free(), floor) {
            return Err("disk_low".to_string());
        }
        let ts_path = self.recordings_dir.join(format!("{id}.ts"));
        let ts_str = ts_path.to_string_lossy().to_string();
        let now = scan::now_unix();
        let (entry, created) = {
            let mut store = self
                .recordings
                .lock()
                .unwrap_or_else(|poisoned| poisoned.into_inner());
            let res = store.register_push_start(
                id,
                band,
                freq_hz,
                service_id,
                event_id,
                title,
                service_name,
                cm_policy,
                &ts_str,
                start,
                end,
                now,
            )?;
            let _ = store.save(&self.recordings_path);
            res
        };
        if created && cm_policy == recordings::CmPolicy::Cut {
            self.recording_analysis(id, "running", None);
            let workdir = self.recordings_dir.join(format!(".cminc-{id}"));
            let job = crate::cminc::spawn(
                id.to_string(),
                ts_path,
                workdir,
                self.record_cmd.clone(),
            );
            let mut jobs = self
                .push_cminc
                .lock()
                .unwrap_or_else(|poisoned| poisoned.into_inner());
            jobs.insert(id.to_string(), job);
        }
        Ok((entry, created))
    }

    /// `POST /api/recordings/push/finish`: idempotently finalizes a pushed
    /// recording, stops any running `CMINC` worker, inspects actual `.ts` bytes
    /// on disk, and transitions to `Recorded` (or `Interrupted`).
    pub(crate) fn recording_push_finish(
        &self,
        id: &str,
        ok: bool,
        reason: Option<String>,
    ) -> Result<Option<recordings::Entry>, String> {
        if !recordings::valid_push_id(id) {
            return Err("bad_id".to_string());
        }
        // Quick idempotency check before touching CMINC.
        {
            let store = self
                .recordings
                .lock()
                .unwrap_or_else(|poisoned| poisoned.into_inner());
            let Some(existing) = store.find(id) else {
                return Err("not_found".to_string());
            };
            if existing.source != "push" {
                return Err("not_push".to_string());
            }
            if matches!(
                existing.state,
                recordings::State::Recorded
                    | recordings::State::Converting
                    | recordings::State::Ready
                    | recordings::State::ConversionFailed
            ) || (existing.state == recordings::State::Interrupted
                && existing.reason.is_some()
                && ok)
            {
                return Ok(None);
            }
        }
        let ts_path = self.recordings_dir.join(format!("{id}.ts"));
        let actual_bytes = std::fs::metadata(&ts_path).map(|m| m.len()).unwrap_or(0);
        let job = {
            let mut jobs = self
                .push_cminc
                .lock()
                .unwrap_or_else(|poisoned| poisoned.into_inner());
            jobs.remove(id)
        };
        if let Some(job) = job {
            if ok && actual_bytes > 0 {
                match recordings::probe_duration(&ts_path, &self.ffprobe) {
                    Ok(duration) => {
                        match job.finish(
                            duration,
                            crate::cminc::FINALIZE_GRACE + std::time::Duration::from_secs(5),
                        ) {
                            Ok(detection) => {
                                self.recording_cm(id, Some(detection.ranges), None, None);
                                self.recording_analysis(id, "done", None);
                            }
                            Err(msg) => {
                                self.recording_analysis(
                                    id,
                                    "failed",
                                    Some(format!("incremental analysis failed: {msg}")),
                                );
                            }
                        }
                    }
                    Err(err) => {
                        job.abort();
                        self.recording_analysis(
                            id,
                            "failed",
                            Some(format!("the TS duration was unavailable: {err}")),
                        );
                    }
                }
            } else {
                job.abort();
            }
        }
        let now = scan::now_unix();
        let mut store = self
            .recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        let res = store.finish_push(id, ok, actual_bytes, reason, now)?;
        let _ = store.save(&self.recordings_path);
        Ok(res)
    }

    pub(crate) fn recording_entry(&self, id: &str) -> Option<recordings::Entry> {
        self.recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .find(id)
            .cloned()
    }

    /// [RECLOCK] The recording that currently owns the tuner, if any.
    pub(crate) fn active_recording(&self) -> Option<recordings::Entry> {
        self.recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .active_recording()
            .cloned()
    }

    pub(crate) fn recording_transition(
        &self,
        id: &str,
        state: recordings::State,
        reason: Option<String>,
    ) -> Option<recordings::Entry> {
        let now = scan::now_unix();
        let mut store = self
            .recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        let entry = store.transition(id, state, reason, now).cloned();
        let _ = store.save(&self.recordings_path);
        entry
    }

    /// [CONV-RETRY] Validates state and local TS existence under the recordings
    /// lock, then flips `conversion_failed`/`interrupted` -> `recorded` and saves.
    pub(crate) fn recording_retry(
        &self,
        id: &str,
        cm_policy: Option<recordings::CmPolicy>,
    ) -> Result<recordings::Entry, (u16, &'static str, &'static str)> {
        let now = scan::now_unix();
        let mut store = self
            .recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        let Some(existing) = store.find(id) else {
            return Err((404, "not_found", "no such recording"));
        };
        if !matches!(
            existing.state,
            recordings::State::ConversionFailed | recordings::State::Interrupted
        ) {
            return store.requeue_conversion(id, cm_policy, now);
        }
        let ts_ok = existing
            .ts_path
            .as_deref()
            .and_then(|p| std::fs::symlink_metadata(p).ok())
            .is_some_and(|m| m.file_type().is_file() && m.len() > 0);
        if !ts_ok {
            return Err((
                409,
                "ts_missing",
                "the recorded TS file is missing or empty",
            ));
        }
        let entry = store.requeue_conversion(id, cm_policy, now)?;
        let _ = store.save(&self.recordings_path);
        Ok(entry)
    }

    /// [CONV-RETRY] Atomically transitions an adopted entry to `Ready`, sets
    /// `mp4_path`/`mp4_bytes`/`verify`/`cm_cut`/`cm_cut_reason`, clears `reason`,
    /// and saves once.
    pub(crate) fn recording_adopt(
        &self,
        id: &str,
        mp4_path: String,
        mp4_bytes: u64,
        cm_cut: String,
        cm_cut_reason: String,
    ) -> Option<recordings::Entry> {
        let now = scan::now_unix();
        let mut store = self
            .recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        if let Some(entry) = store.find_mut(id) {
            entry.state = recordings::State::Ready;
            entry.reason = None;
            entry.mp4_path = Some(mp4_path);
            entry.mp4_bytes = mp4_bytes;
            entry.verify = Some("ffprobe".to_string());
            entry.cm_cut = Some(cm_cut);
            entry.cm_cut_reason = Some(cm_cut_reason);
            entry.finished_at = Some(now);
        }
        store.updated_at = now;
        let _ = store.save(&self.recordings_path);
        store.find(id).cloned()
    }

    /// Updates the file locators and byte counts of one entry.
    pub(crate) fn recording_files(
        &self,
        id: &str,
        ts_path: Option<String>,
        filter: Option<String>,
        ts_bytes: Option<u64>,
        mp4_path: Option<String>,
        mp4_bytes: Option<u64>,
        verify: Option<String>,
    ) {
        let now = scan::now_unix();
        let mut store = self
            .recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        if let Some(entry) = store.find_mut(id) {
            if ts_path.is_some() {
                entry.ts_path = ts_path;
            }
            if filter.is_some() {
                entry.filter = filter;
            }
            if let Some(bytes) = ts_bytes {
                entry.ts_bytes = bytes;
            }
            if mp4_path.is_some() {
                entry.mp4_path = mp4_path;
            }
            if let Some(bytes) = mp4_bytes {
                entry.mp4_bytes = bytes;
            }
            if verify.is_some() {
                entry.verify = verify;
            }
        }
        store.updated_at = now;
        let _ = store.save(&self.recordings_path);
    }

    /// [CMCUT] Publishes the detected ranges and the cut verdict. The index is
    /// the audit record once the TS is deleted, so each decision is saved here.
    pub(crate) fn recording_cm(
        &self,
        id: &str,
        ranges: Option<Vec<recordings::CmRange>>,
        cm_cut: Option<String>,
        reason: Option<String>,
    ) {
        let now = scan::now_unix();
        let mut store = self
            .recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        if let Some(entry) = store.find_mut(id) {
            if ranges.is_some() {
                entry.cm_ranges = ranges;
            }
            if cm_cut.is_some() {
                entry.cm_cut = cm_cut;
            }
            if reason.is_some() {
                entry.cm_cut_reason = reason;
            }
        }
        store.updated_at = now;
        let _ = store.save(&self.recordings_path);
    }

    /// [CMINC] Publishes the incremental analysis state (`running`/`done`/
    /// `failed`) and the fallback reason. The ranges themselves go through
    /// [`Self::recording_cm`], so the index stays consistent.
    pub(crate) fn recording_analysis(&self, id: &str, state: &str, reason: Option<String>) {
        let now = scan::now_unix();
        let mut store = self
            .recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        if let Some(entry) = store.find_mut(id) {
            entry.cm_analysis = Some(state.to_string());
            entry.cm_analysis_reason = reason;
        }
        store.updated_at = now;
        let _ = store.save(&self.recordings_path);
    }

    pub(crate) fn recording_mark_late(&self, id: &str) {
        let now = scan::now_unix();
        let mut store = self
            .recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        if let Some(entry) = store.find_mut(id) {
            entry.late = true;
        }
        store.updated_at = now;
        let _ = store.save(&self.recordings_path);
    }

    /// [RECLOCK] True while a reservation is waiting for its window. The actor
    /// uses it to cap its idle wait so an idle tuner fires the reservation
    /// instead of sleeping until the next HTTP request.
    pub(crate) fn recording_has_pending(&self) -> bool {
        self.recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .entries
            .iter()
            .any(|entry| entry.state == recordings::State::Reserved)
    }

    pub(crate) fn recording_due(&self) -> Vec<recordings::Entry> {
        self.recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .due(scan::now_unix())
    }

    /// [T6] Returns true when any `Reserved` recording is due or starts within
    /// `lead_secs` of now.
    pub(crate) fn recording_has_within(&self, lead_secs: u64) -> bool {
        self.recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .has_reservation_within(scan::now_unix(), lead_secs)
    }

    pub(crate) fn recording_mark_ended(&self) {
        let now = scan::now_unix();
        let mut store = self
            .recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        if store.mark_ended_reservations(now) {
            let _ = store.save(&self.recordings_path);
        }
    }

    pub(crate) fn ingest_sweep_enabled(&self) -> bool {
        self.ingest_sweep
    }

    pub(crate) fn recording_recover(&self) -> Vec<recordings::Entry> {
        let now = scan::now_unix();
        let mut store = self
            .recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        let late = store.recover_with_options(now, self.ingest_sweep);
        let _ = store.save(&self.recordings_path);
        late
    }

    pub(crate) fn recording_next_conversion(&self) -> Option<recordings::Entry> {
        self.recordings
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .next_conversion()
    }

    /// Removes one entry and returns it; the caller deletes its locators.
    pub(crate) fn recording_remove(&self, id: &str) -> Option<recordings::Entry> {
        let now = scan::now_unix();
        let entry = {
            let mut store = self
                .recordings
                .lock()
                .unwrap_or_else(|poisoned| poisoned.into_inner());
            let entry = store.remove(id, now);
            let _ = store.save(&self.recordings_path);
            entry
        };
        if entry.is_some() {
            let mut tombs = self
                .tombstones
                .lock()
                .unwrap_or_else(|poisoned| poisoned.into_inner());
            let now_inst = Instant::now();
            tombs.retain(|(_, ts)| now_inst.duration_since(*ts) < std::time::Duration::from_secs(600));
            while tombs.len() >= 256 {
                tombs.pop_front();
            }
            tombs.push_back((id.to_string(), now_inst));
        }
        entry
    }

    pub(crate) fn is_tombstoned(&self, id: &str) -> bool {
        let mut tombs = self
            .tombstones
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        let now_inst = Instant::now();
        tombs.retain(|(_, ts)| now_inst.duration_since(*ts) < std::time::Duration::from_secs(600));
        tombs.iter().any(|(tid, _)| tid == id)
    }

    /// Sweeps `recordings_dir` and the recordings index for stranded push
    /// recordings: (i) stuck `Recording` with settled >0B `.ts`, (ii) stuck
    /// `Recording` >10 min old with no `.ts`, and (iii) unindexed settled >0B `.ts`.
    /// Idle passes log nothing. Returns the number of actions taken.
    pub(crate) fn ingest_sweep_once(&self, log: &crate::logging::Log) -> usize {
        let now = scan::now_unix();
        let mut actions = 0usize;

        let recording_push: Vec<(String, u64)> = {
            let store = self
                .recordings
                .lock()
                .unwrap_or_else(|poisoned| poisoned.into_inner());
            store
                .entries
                .iter()
                .filter(|e| e.source == "push" && e.state == recordings::State::Recording)
                .map(|e| (e.id.clone(), e.started_at.unwrap_or(e.created_at)))
                .collect()
        };

        for (id, started_at) in recording_push {
            let ts_path = self.recordings_dir.join(format!("{id}.ts"));
            if let Ok(meta) = std::fs::symlink_metadata(&ts_path) {
                if meta.is_file() && recordings::is_ts_settled(&ts_path, self.ingest_settle_age) {
                    if meta.len() > 0 {
                        match self.recording_push_finish(&id, true, None) {
                            Ok(Some(_)) => {
                                actions += 1;
                                log.info(&format!(
                                    "ingest sweep (i): finalized stuck push recording {} ({} bytes)",
                                    id,
                                    meta.len()
                                ));
                            }
                            Ok(None) => {}
                            Err(err) => {
                                log.error(&format!(
                                    "ingest sweep (i): finish {} failed: {}",
                                    id, err
                                ));
                            }
                        }
                    } else {
                        match self.recording_push_finish(
                            &id,
                            false,
                            Some("no TS landed on the receiver".to_string()),
                        ) {
                            Ok(Some(_)) => {
                                actions += 1;
                                log.info(&format!(
                                    "ingest sweep (ii): marked settled zero-byte push recording {} interrupted",
                                    id
                                ));
                            }
                            Ok(None) => {}
                            Err(err) => {
                                log.error(&format!(
                                    "ingest sweep (ii): finish {} failed: {}",
                                    id, err
                                ));
                            }
                        }
                    }
                }
            } else if now.saturating_sub(started_at) > 600 {
                match self.recording_push_finish(
                    &id,
                    false,
                    Some("no TS landed on the receiver".to_string()),
                ) {
                    Ok(Some(_)) => {
                        actions += 1;
                        log.info(&format!(
                            "ingest sweep (ii): marked missing push recording {} interrupted",
                            id
                        ));
                    }
                    Ok(None) => {}
                    Err(err) => {
                        log.error(&format!(
                            "ingest sweep (ii): finish {} failed: {}",
                            id, err
                        ));
                    }
                }
            }
        }

        let Ok(read_dir) = std::fs::read_dir(&self.recordings_dir) else {
            return actions;
        };
        for dir_entry in read_dir.flatten() {
            let path = dir_entry.path();
            let Some(name) = path.file_name().and_then(|n| n.to_str()) else {
                continue;
            };
            let Some(id) = name.strip_suffix(".ts") else {
                continue;
            };
            if !recordings::valid_push_id(id) {
                continue;
            }
            let Ok(meta) = std::fs::symlink_metadata(&path) else {
                continue;
            };
            if !meta.is_file() {
                continue;
            }
            if self.is_tombstoned(id) {
                continue;
            }
            {
                let store = self
                    .recordings
                    .lock()
                    .unwrap_or_else(|poisoned| poisoned.into_inner());
                if store.find(id).is_some() {
                    continue;
                }
            }
            let bytes = meta.len();
            if bytes == 0 {
                let mut logged = self
                    .zero_byte_logged
                    .lock()
                    .unwrap_or_else(|poisoned| poisoned.into_inner());
                if logged.insert(id.to_string()) {
                    log.info(&format!(
                        "ingest sweep (iii): ignoring zero-byte unindexed file {}",
                        id
                    ));
                }
                continue;
            }
            if !recordings::is_ts_settled(&path, self.ingest_settle_age) {
                continue;
            }
            if self.is_tombstoned(id) {
                continue;
            }
            let mtime_unix = meta
                .modified()
                .ok()
                .and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok())
                .map(|d| d.as_secs())
                .unwrap_or(now);
            let ts_str = path.to_string_lossy().to_string();
            let adopted = {
                let mut store = self
                    .recordings
                    .lock()
                    .unwrap_or_else(|poisoned| poisoned.into_inner());
                let entry = store.adopt_unindexed_push(id, &ts_str, bytes, mtime_unix, now);
                if entry.is_some() {
                    let _ = store.save(&self.recordings_path);
                }
                entry
            };
            if adopted.is_some() {
                actions += 1;
                log.info(&format!(
                    "ingest sweep (iii): adopted unindexed push recording {} ({} bytes)",
                    id, bytes
                ));
            }
        }
        actions
    }

    /// The PID filter for one service, when the scan store knows both its PMT
    /// and video PID. `None` means the caller records the full mux.
    pub(crate) fn recording_pids(
        &self,
        band: &str,
        freq_hz: u64,
        service_id: u16,
    ) -> Option<crate::pids::PidSet> {
        let snapshot = self.locked();
        for target in scan::TARGETS {
            let Some(section) = snapshot.store.section(target) else {
                continue;
            };
            for row in &section.results {
                if row.band() != band || row.freq_hz != freq_hz {
                    continue;
                }
                for service in &row.services {
                    if service.service_id != service_id {
                        continue;
                    }
                    /* A service-only recording needs all three elementary
                     * locators. When the scan store has not learned the audio
                     * PID, the caller records the full mux instead: a saved
                     * programme without audio is not a programme. */
                    let pmt = service.pmt_pid?;
                    let video = service.video_pid?;
                    let audio = service.audio_pid?;
                    let mut pids = vec![0u16, 0x0011, 0x0012, pmt, video, audio];
                    pids.sort_unstable();
                    pids.dedup();
                    let list = pids
                        .iter()
                        .map(|pid| pid.to_string())
                        .collect::<Vec<_>>()
                        .join(",");
                    return crate::pids::PidSet::parse(&list).ok();
                }
            }
        }
        None
    }

    /// [ENRICH] Attaches freshly written stills to the stored services and
    /// saves the store. Called from the background grab thread.
    pub(crate) fn merge_thumbs(&self, target: scan::Target, freq_hz: u64, ids: &[u16]) {
        self.with(|snapshot| {
            let dir = snapshot.store.thumbs_dir().to_path_buf();
            if let Some(section) = snapshot.store.section_mut(target) {
                for row in &mut section.results {
                    if row.freq_hz != freq_hz {
                        continue;
                    }
                    let band = row.band();
                    for service in &mut row.services {
                        if ids.contains(&service.service_id) {
                            service.attach_thumb(band, freq_hz, &dir);
                        }
                    }
                }
            }
        });
        let _ = self.save_store();
    }

    /// [ENRICH] Atomically saves the current store (the caller holds no
    /// snapshot lock while the file I/O runs; saves are serialized).
    pub(crate) fn save_store(&self) -> std::io::Result<()> {
        let _guard = self
            .save_lock
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        let path = std::path::PathBuf::from(self.scan_store_path());
        self.store_clone().save(&path)
    }

    /// [ENRICH] Reads one generated still name from the store's thumbs
    /// directory. The name is validated by `thumbs::serve`; the store never
    /// exposes a caller-supplied path.
    pub(crate) fn thumb(&self, name: &str) -> Option<Vec<u8>> {
        let dir = self.locked().store.thumbs_dir().to_path_buf();
        crate::thumbs::serve(&dir, name)
    }

    /// [FIX5] `GET /api/refresh`: the current job, or `null`.
    pub(crate) fn refresh_body(&self) -> String {
        let snapshot = self.locked();
        match snapshot.job.as_ref() {
            Some(job) if job.kind == scan::JobKind::Refresh => job.to_json(),
            _ => "null".to_string(),
        }
    }

    /// [FIX5] Publishes the live EIT view the actor read off the flowing TS.
    pub(crate) fn record_live_services(&self, services: Vec<scan::Service>) {
        self.with(|snapshot| {
            snapshot.live_services = services;
        });
    }

    /// [FIX5] Clears the live view when the stream stops.
    pub(crate) fn clear_live_services(&self) {
        self.with(|snapshot| {
            snapshot.live_services.clear();
            snapshot.live_programs.clear();
        });
    }

    /// [LATCHFIX] Records the live PAT/PMT view's PIDs (with the audio PID the
    /// scan store's service type does not carry). Called by the actor right
    /// after `record_live_services`, so both views describe the same read.
    pub(crate) fn record_live_programs(&self, programs: Vec<LiveProgram>) {
        self.with(|snapshot| {
            snapshot.live_programs = programs;
        });
    }

    pub(crate) fn live_programs_snapshot(&self) -> Vec<LiveProgram> {
        self.with(|snapshot| snapshot.live_programs.clone())
    }

    /// [LATCHFIX] The last published gate programme report, for a failed
    /// re-read: the caller keeps the previous truth instead of an empty list.
    pub(crate) fn descramble_gate_programs(&self) -> Vec<ProgramRecord> {
        self.with(|snapshot| snapshot.descramble.gate_programs.clone())
    }

    /// [LATCHFIX] The PIDs the HLS encoder must pin, or `None` while the
    /// current tune has not named a decodable programme. This is the only
    /// bridge between the descramble gate's output and the encoder spawn; see
    /// [`crate::hls::choose_pids`] for the rule. [LATCHFIX2] When descrambling
    /// is enabled the gate is authoritative, so an empty report means "wait",
    /// not "fall back to the first live programme".
    pub(crate) fn hls_selection(&self) -> Option<EncoderPids> {
        self.with(|snapshot| {
            choose_pids(
                &snapshot.descramble.gate_programs,
                &snapshot.live_programs,
                snapshot.descramble.enabled,
            )
        })
    }

    /// [FIX5] `GET /api/live`: the current stream's services and now titles.
    pub(crate) fn live_body(&self) -> String {
        let snapshot = self.locked();
        let mut out = String::with_capacity(256);
        out.push_str("{\"streaming\":");
        out.push_str(if snapshot.stream.running {
            "true"
        } else {
            "false"
        });
        out.push_str(",\"target\":");
        match snapshot.live_target {
            Some(target) => out.push_str(&scan::quote_public(target.as_str())),
            None => out.push_str("null"),
        }
        out.push_str(",\"freq_hz\":");
        match snapshot.live_freq_hz {
            Some(freq_hz) => out.push_str(&freq_hz.to_string()),
            None => out.push_str("null"),
        }
        out.push(',');
        out.push_str(&scan::services_json(&snapshot.live_services));
        out.push('}');
        out
    }

    /// [FIX5] A scan retunes the device, so the previous tune/lock record is
    /// no longer true. Clearing it also stops the periodic lock refresh from
    /// polling a frequency the device has left. The next `/api/tune` records a
    /// fresh one.
    pub(crate) fn record_scan_started(&self) {
        self.with(|snapshot| {
            snapshot.band = None;
            snapshot.freq_hz = None;
            snapshot.tune = None;
            snapshot.lock = None;
            snapshot.live_services.clear();
            snapshot.live_freq_hz = None;
        });
    }

    /// Records a job timeout; the only write done outside the actor.
    pub(crate) fn record_fault(&self, message: &str) {
        self.with(|snapshot| snapshot.stream.last_error = Some(message.to_string()));
    }

    /// A stream run started: the lifecycle fields reset (`BRIEF-STEP2-M4.md`).
    pub(crate) fn record_stream_started(&self) {
        self.with(|snapshot| {
            snapshot.stream.running = true;
            snapshot.stream.dropped_bytes = 0;
            snapshot.stream.stopped_reason = None;
            snapshot.stream.last_error = None;
            snapshot.stream_has_data = false;
        });
    }

    /// [FIX2C] One pump turn delivered bytes for the current run.
    pub(crate) fn record_stream_data(&self) {
        self.with(|snapshot| snapshot.stream_has_data = true);
    }

    /// [FIX2C] True once the current run has delivered at least one byte.
    pub(crate) fn stream_has_data(&self) -> bool {
        self.with(|snapshot| snapshot.stream_has_data)
    }

    /// A stream run ended, with its reason from the A4.3 set.
    pub(crate) fn record_stream_stopped(
        &self,
        reason: &'static str,
        dropped_bytes: u64,
        last_error: Option<String>,
    ) {
        self.with(|snapshot| {
            snapshot.stream.running = false;
            snapshot.stream.dropped_bytes = dropped_bytes;
            snapshot.stream.stopped_reason = Some(reason);
            snapshot.stream.last_error = last_error;
        });
    }

    /// Publishes the C ring's drop delta for the current run.
    pub(crate) fn record_dropped_bytes(&self, dropped_bytes: u64) {
        self.with(|snapshot| snapshot.stream.dropped_bytes = dropped_bytes);
    }

    /// Renders the frozen status JSON document.
    ///
    /// The hub's accounting is copied out first (`crate::stream::Hub::view`), so
    /// the two locks are never nested and the hub lock stays a leaf.
    #[cfg(test)]
    pub(crate) fn body(&self) -> String {
        self.body_with_hls(HlsView::disabled())
    }

    /// The status document including the [RECLOCK] tuner lock, when a
    /// recording owns the tuner. The entry is a copy taken before the snapshot
    /// lock, so the recordings mutex is never nested under it.
    pub(crate) fn body_with_hls_and_lock(
        &self,
        hls: HlsView,
        lock: Option<&recordings::Entry>,
    ) -> String {
        let clients = self.hub.view();
        self.locked().to_json(&clients, &hls, lock)
    }

    /// The same document with the HLS stage's live projection.
    ///
    /// `Api::status` passes `Hls::view`, which folds in the stage's hub client
    /// counters. The hub view is still copied out before this lock, so the two
    /// locks stay unnested.
    pub(crate) fn body_with_hls(&self, hls: HlsView) -> String {
        self.body_with_hls_and_lock(hls, None)
    }
}

impl Snapshot {
    fn to_json(
        &self,
        clients: &HubView,
        hls: &HlsView,
        recording_lock: Option<&recordings::Entry>,
    ) -> String {
        let mut out = String::with_capacity(640);
        out.push_str("{\"version\":\"");
        out.push_str(VERSION);
        out.push_str("\",\"backend\":\"");
        out.push_str(self.backend);
        out.push_str("\",\"uptime_s\":");
        let _ = write!(out, "{}", self.started.elapsed().as_secs());
        out.push_str(",\"device\":{\"opened\":");
        push_bool(&mut out, self.device.opened);
        out.push_str(",\"disconnected\":");
        push_bool(&mut out, self.device.disconnected);
        out.push_str(",\"initialised\":");
        push_bool(&mut out, self.device.initialised);
        out.push_str("},\"band\":");
        match self.band {
            Some(band) => {
                out.push('"');
                out.push_str(band.as_str());
                out.push('"');
            }
            None => out.push_str("null"),
        }
        out.push_str(",\"freq_hz\":");
        match self.freq_hz {
            Some(freq_hz) => {
                let _ = write!(out, "{freq_hz}");
            }
            None => out.push_str("null"),
        }
        out.push_str(",\"tune\":");
        match self.tune {
            Some((wire_field, wire_units)) => {
                out.push_str("{\"wire_field\":");
                let _ = write!(out, "{wire_field}");
                out.push_str(",\"wire_units\":\"");
                out.push_str(wire_units);
                out.push_str("\"}");
            }
            None => out.push_str("null"),
        }
        out.push_str(",\"lock\":");
        match &self.lock {
            Some(lock) => {
                out.push_str("{\"state\":\"");
                out.push_str(lock.state);
                out.push_str("\",\"byte\":");
                let _ = write!(out, "{}", lock.byte);
                out.push_str(",\"polls\":");
                let _ = write!(out, "{}", lock.polls);
                out.push_str(",\"age_ms\":");
                let _ = write!(out, "{}", lock.at.elapsed().as_millis());
                /* [FIX8] The raw satellite page, emitted only when the poll
                 * carried one: terrestrial lock documents are unchanged. */
                if let Some(page) = lock.page {
                    let _ = write!(out, ",\"page\":[{},{},{}]", page[0], page[1], page[2]);
                }
                out.push('}');
            }
            None => out.push_str("null"),
        }
        out.push_str(",\"stream\":{\"running\":");
        push_bool(&mut out, self.stream.running);
        out.push_str(",\"bytes\":");
        let _ = write!(out, "{}", clients.delivered_bytes);
        out.push_str(",\"packets\":");
        let _ = write!(out, "{}", clients.delivered_packets);
        out.push_str(",\"clients\":");
        let _ = write!(out, "{}", clients.clients.len());
        out.push_str(",\"dropped_bytes\":");
        let _ = write!(out, "{}", self.stream.dropped_bytes);
        out.push_str(",\"start_rerolls\":");
        let _ = write!(out, "{}", self.stream.start_rerolls);
        out.push_str(",\"stopped_reason\":");
        push_optional_string(&mut out, self.stream.stopped_reason);
        out.push_str(",\"last_error\":");
        push_optional_string(&mut out, self.stream.last_error.as_deref());
        out.push_str(",\"client_drops\":[");
        for (index, client) in clients.clients.iter().enumerate() {
            if index > 0 {
                out.push(',');
            }
            out.push_str("{\"id\":");
            let _ = write!(out, "{}", client.id);
            out.push_str(",\"dropped_packets\":");
            let _ = write!(out, "{}", client.dropped_packets);
            out.push_str(",\"dropped_bytes\":");
            let _ = write!(out, "{}", client.dropped_bytes);
            out.push('}');
        }
        out.push_str("]},\"descramble\":{\"enabled\":");
        push_bool(&mut out, self.descramble.enabled);
        out.push_str(",\"card\":\"");
        out.push_str(self.descramble.card);
        out.push_str("\",\"keys\":\"");
        out.push_str(self.descramble.keys);
        out.push_str("\",\"state\":\"");
        out.push_str(self.descramble.state);
        out.push_str("\",\"psi\":\"");
        out.push_str(self.descramble.psi);
        out.push_str("\",\"backend\":\"");
        out.push_str(&json_escape(&self.descramble.backend));
        out.push_str("\",\"transform\":\"");
        out.push_str(&json_escape(&self.descramble.transform));
        out.push_str("\",\"programs\":");
        let _ = write!(out, "{}", self.descramble.programs);
        // [LATCHFIX2] The per-programme table the operator needs to see why a
        // programme was or was not certified: PIDs, emitted totals, the
        // sliding window and the start-code evidence. This is the same record
        // `choose_pids` reads, so the status explains the spawn decision.
        out.push_str(",\"programmes\":[");
        for (index, record) in self.descramble.gate_programs.iter().enumerate() {
            if index > 0 {
                out.push(',');
            }
            out.push_str("{\"program\":");
            let _ = write!(out, "{}", record.program_number);
            out.push_str(",\"video_pid\":");
            let _ = write!(out, "{}", record.video_pid);
            out.push_str(",\"audio_pid\":");
            let _ = write!(out, "{}", record.audio_pid);
            out.push_str(",\"total\":");
            let _ = write!(out, "{}", record.total_packets);
            out.push_str(",\"undecrypted\":");
            let _ = write!(out, "{}", record.undecrypted_packets);
            out.push_str(",\"unpurchased\":");
            let _ = write!(out, "{}", record.ecm_unpurchased);
            out.push_str(",\"decodable\":");
            push_bool(&mut out, record.flags & PROGRAM_DECODABLE != 0);
            out.push_str(",\"window\":");
            let _ = write!(out, "{}", record.window_packets);
            out.push_str(",\"window_undecrypted\":");
            let _ = write!(out, "{}", record.window_undecrypted);
            out.push_str(",\"video_clean\":");
            let _ = write!(out, "{}", record.video_clean);
            out.push_str(",\"audio_clean\":");
            let _ = write!(out, "{}", record.audio_clean);
            out.push_str(",\"video_headers\":");
            let _ = write!(out, "{}", record.video_headers);
            out.push_str(",\"audio_headers\":");
            let _ = write!(out, "{}", record.audio_headers);
            out.push_str(",\"audio_window\":");
            let _ = write!(out, "{}", record.audio_window_packets);
            out.push_str(",\"audio_window_undecrypted\":");
            let _ = write!(out, "{}", record.audio_window_undecrypted);
            out.push('}');
        }
        out.push(']');
        out.push_str(",\"input_bytes\":");
        let _ = write!(out, "{}", self.descramble.input_bytes);
        out.push_str(",\"output_bytes\":");
        let _ = write!(out, "{}", self.descramble.output_bytes);
        out.push_str(",\"undecrypted_packets\":");
        let _ = write!(out, "{}", self.descramble.undecrypted);
        out.push_str(",\"ecm_unpurchased\":");
        let _ = write!(out, "{}", self.descramble.ecm_unpurchased);
        /* Retained diagnostic fields for `/api/status` compatibility. */
        out.push_str(",\"rearm_incomplete\":");
        let _ = write!(out, "{}", self.descramble.rearm_incomplete);
        out.push_str(",\"psi_ecm_len\":");
        let _ = write!(out, "{}", self.descramble.psi_ecm_len);
        out.push_str(",\"last_error\":");
        push_optional_string(&mut out, self.descramble.last_error.as_deref());
        /* Output validation object next to the decoder status fields. */
        out.push_str("},\"validation\":{\"state\":\"");
        out.push_str(self.descramble.validation);
        out.push_str("\",\"video_pid\":");
        let _ = write!(out, "{}", self.descramble.video_pid);
        out.push_str(",\"seq_headers\":");
        let _ = write!(out, "{}", self.descramble.seq_headers);
        out.push_str(",\"video_pes\":");
        let _ = write!(out, "{}", self.descramble.video_pes);
        out.push_str(",\"video_packets\":");
        let _ = write!(out, "{}", self.descramble.video_packets);
        out.push_str(",\"failures\":");
        let _ = write!(out, "{}", self.descramble.validation_failures);
        out.push_str(",\"recoveries\":");
        let _ = write!(out, "{}", self.descramble.recoveries);
        out.push_str(",\"reason\":");
        push_optional_string(&mut out, self.descramble.validation_reason.as_deref());
        /* [HLSOPT] The operator's switch is the compact top-level `hls`
         * string the brief and the deploy probe key on. Today's stage object
         * is kept, unchanged, under `hls_stage` (the key `hls` was already
         * taken by that object, and an on-mode server must keep reporting
         * every field it reported before). */
        out.push_str("},\"hls\":\"");
        out.push_str(if hls.enabled { "on" } else { "off" });
        out.push_str("\",\"hls_stage\":{\"state\":\"");
        out.push_str(hls.state);
        out.push_str("\",\"encoder\":\"");
        out.push_str(hls.encoder);
        out.push_str("\",\"encoder_setting\":\"");
        out.push_str(hls.encoder_setting.as_str());
        out.push_str("\",\"encoder_active\":");
        match hls.encoder_active {
            Some(active) => {
                out.push('"');
                out.push_str(active.as_str());
                out.push('"');
            }
            None => out.push_str("null"),
        }
        out.push_str(",\"encoder_fell_back\":");
        push_bool(&mut out, hls.encoder_fell_back);
        // [LATCHFIX] What the current/last run's map pinned.
        let _ = write!(out, ",\"program\":{}", hls.program);
        let _ = write!(out, ",\"video_pid\":{}", hls.video_pid);
        let _ = write!(out, ",\"audio_pid\":{}", hls.audio_pid);
        out.push_str(",\"segments\":");
        let _ = write!(out, "{}", hls.segments);
        out.push_str(",\"segments_total\":");
        let _ = write!(out, "{}", hls.segments_total);
        out.push_str(",\"dropped_bytes\":");
        let _ = write!(out, "{}", hls.dropped_bytes);
        out.push_str(",\"input_bytes\":");
        let _ = write!(out, "{}", hls.input_bytes);
        out.push_str(",\"last_error\":");
        push_optional_string(&mut out, hls.last_error.as_deref());
        out.push_str("},\"profiles\":");
        out.push_str(PROFILES_JSON);
        out.push_str(",\"limits\":{\"max_clients\":");
        let _ = write!(out, "{}", self.limits.max_clients);
        out.push_str(",\"ring_bytes\":");
        let _ = write!(out, "{}", self.limits.ring_bytes);
        out.push_str(",\"read_chunk\":");
        let _ = write!(out, "{}", self.limits.read_chunk);
        out.push('}');
        /* [RECLOCK] The tuner lock is part of status, not only the recordings
         * list: the 8100 page reads one document per poll to decide whether a
         * channel row is tappable. */
        out.push_str(",\"recording_lock\":");
        match recording_lock {
            Some(entry) => {
                out.push_str("{\"id\":");
                out.push_str(&crate::scan::quote_public(&entry.id));
                out.push_str(",\"title\":");
                out.push_str(&crate::scan::quote_public(&entry.title));
                out.push_str(",\"end\":");
                let _ = write!(out, "{}", entry.end);
                out.push_str(",\"state\":");
                out.push_str(&crate::scan::quote_public(entry.state.as_str()));
                out.push('}');
            }
            None => out.push_str("null"),
        }
        out.push_str(",\"guide_cadence\":{\"enabled\":");
        push_bool(&mut out, self.guide_cadence.enabled);
        out.push_str(",\"interval_secs\":");
        let _ = write!(out, "{}", self.guide_cadence.interval_secs);
        out.push_str(",\"lead_secs\":");
        let _ = write!(out, "{}", self.guide_cadence.lead_secs);
        out.push_str(",\"running\":");
        push_bool(&mut out, self.guide_cadence.running);
        out.push_str(",\"last_auto_refresh\":");
        match self.guide_cadence.last_auto_refresh {
            Some(ts) => {
                let _ = write!(out, "{ts}");
            }
            None => out.push_str("null"),
        }
        out.push_str(",\"next_eligible_at\":");
        match self.guide_cadence.next_eligible_at {
            Some(ts) => {
                let _ = write!(out, "{ts}");
            }
            None => out.push_str("null"),
        }
        out.push_str(",\"last_outcome\":");
        push_optional_string(&mut out, self.guide_cadence.last_outcome.as_deref());
        out.push_str(",\"last_preempt_reason\":");
        push_optional_string(&mut out, self.guide_cadence.last_preempt_reason.as_deref());
        out.push('}');
        out.push('}');
        out
    }
}

fn push_bool(out: &mut String, value: bool) {
    out.push_str(if value { "true" } else { "false" });
}

fn push_optional_string(out: &mut String, value: Option<&str>) {
    match value {
        Some(text) => {
            out.push('"');
            out.push_str(&json_escape(text));
            out.push('"');
        }
        None => out.push_str("null"),
    }
}

/// Escapes one string for a JSON string literal.
pub(crate) fn json_escape(text: &str) -> String {
    let mut escaped = String::with_capacity(text.len());
    for character in text.chars() {
        match character {
            '"' => escaped.push_str("\\\""),
            '\\' => escaped.push_str("\\\\"),
            '\n' => escaped.push_str("\\n"),
            '\r' => escaped.push_str("\\r"),
            '\t' => escaped.push_str("\\t"),
            '\u{08}' => escaped.push_str("\\b"),
            '\u{0c}' => escaped.push_str("\\f"),
            control if control.is_ascii_control() => {
                let _ = write!(escaped, "\\u{:04x}", control as u32);
            }
            other => escaped.push(other),
        }
    }
    escaped
}

pub(crate) fn spawn_ingest_sweep(shared: &Arc<Shared>, log: &crate::logging::Log) {
    let shared = Arc::clone(shared);
    let log = log.clone();
    let _ = std::thread::Builder::new()
        .name("xit-ingest-sweep".to_string())
        .spawn(move || loop {
            std::thread::sleep(shared.ingest_sweep_interval);
            shared.ingest_sweep_once(&log);
        });
}

#[cfg(test)]
mod tests {
    use super::{DescrambleRecord, ProgramRecord, Shared, PROGRAM_DECODABLE, PROGRAM_WINDOW_READY};
    use crate::hls::{EncoderPids, LiveProgram};
    use crate::stream::Hub;
    use std::sync::Arc;

    fn shared() -> Shared {
        Shared::new(
            "fake",
            4,
            65_536,
            65_536,
            Arc::new(Hub::new(65_536)),
            crate::scan::Store::new(),
            "/tmp/xit-test-store.json".to_string(),
            crate::guide::Store::new(),
            "/tmp/xit-test-guide.json".to_string(),
            crate::recordings::Store::new(),
            std::path::PathBuf::from("/tmp/xit-test-recordings"),
        )
    }

    /// [AUDIOPID] The recorder asks for the service PID filter with the scan
    /// store's PMT/video/audio triple. This pins both halves of the gate the
    /// brief cares about: a store service with all three PIDs yields a filter
    /// that keeps the audio PID, while a service whose audio PID is still
    /// missing falls back to the full mux (`None`) instead of recording a
    /// silent programme.
    #[test]
    fn the_recorder_pid_filter_engages_only_when_audio_is_known() {
        use crate::scan::{Lock, Row, Section, Service, Target};

        fn service(id: u16, audio: Option<u16>) -> Service {
            Service {
                service_id: id,
                service_name: "TBS1".to_string(),
                provider_name: None,
                now_title: None,
                now_start: None,
                now_end: None,
                now_desc: None,
                now_desc_long: None,
                pmt_pid: Some(0x0100),
                video_pid: Some(0x0111),
                audio_pid: audio,
                thumb: None,
                on_this_ts: false,
                home_tsid: None,
                original_network_id: None,
                home_known: false,
            }
        }

        let shared = shared();
        let mut section = Section::default();
        section.results.push(Row {
            target: Target::Terrestrial,
            plan_index: 0,
            label: "ch13".to_string(),
            channel: 13,
            freq_hz: 473_142_000,
            wire_field: None,
            lock: Lock::Locked,
            agc: Some(3),
            acquire_ms: Some(12),
            tsid: Some(0x4011),
            error: None,
            services: vec![service(0x0400, Some(0x0112)), service(0x0401, None)],
            lock_page: None,
        });
        shared.store_replace(Target::Terrestrial, section);

        let filter = shared
            .recording_pids("isdb-t", 473_142_000, 0x0400)
            .expect("the three-PID service must take the service filter");
        assert!(filter.contains(0x0000), "PAT/PSI must stay in the filter");
        assert!(filter.contains(0x0011), "SDT must stay in the filter");
        assert!(filter.contains(0x0012), "EIT must stay in the filter");
        assert!(filter.contains(0x0100), "the PMT must stay in the filter");
        assert!(filter.contains(0x0111), "video must stay in the filter");
        assert!(
            filter.contains(0x0112),
            "the audio PID is the point: without it the recording is silent"
        );
        assert!(!filter.contains(0x0113), "an unrelated PID is not selected");

        assert!(
            shared
                .recording_pids("isdb-t", 473_142_000, 0x0401)
                .is_none(),
            "a service without an audio PID must fall back to the full mux"
        );
    }

    /// [LATCHFIX] The actor's two published views (the gate's per-programme
    /// report and the live PAT programme loop) become the encoder PIDs.
    /// [LATCHFIX2] The gate's `ProgramRecord.flags` is the verdict, and the
    /// record carries its own PIDs; the live list is only the disabled-gate
    /// fallback. The first PAT programme is undecoded on this multiplex; the
    /// first one the gate certifies is 1448.
    #[test]
    fn the_gates_report_becomes_the_encoder_pids() {
        fn record(
            program: u32,
            video: u32,
            audio: u32,
            decodable: bool,
            total: u64,
            undecrypted: u64,
            unpurchased: u32,
        ) -> ProgramRecord {
            ProgramRecord {
                program_number: program,
                flags: if decodable {
                    PROGRAM_DECODABLE | PROGRAM_WINDOW_READY
                } else {
                    0
                },
                video_pid: video,
                audio_pid: audio,
                total_packets: total,
                undecrypted_packets: undecrypted,
                ecm_unpurchased: unpurchased,
                window_packets: 64,
                window_undecrypted: if decodable { 0 } else { 64 },
                video_clean: if decodable { 48 } else { 0 },
                audio_clean: if decodable { 12 } else { 0 },
                video_headers: if decodable { 2 } else { 0 },
                audio_headers: if decodable { 10 } else { 0 },
                audio_window_packets: 8,
                audio_window_undecrypted: if decodable { 0 } else { 8 },
            }
        }

        let shared = shared();
        shared.record_live_programs(vec![
            LiveProgram {
                service_id: 1064,
                video_pid: 0x111,
                audio_pid: 0x112,
            },
            LiveProgram {
                service_id: 1448,
                video_pid: 0x181,
                audio_pid: 0x182,
            },
        ]);
        let mut status = DescrambleRecord {
            enabled: true,
            card: 0,
            keys: 1,
            state: 2,
            psi: 1,
            programs: 2,
            input_bytes: 0,
            output_bytes: 0,
            undecrypted: 18_000,
            ecm_unpurchased: 4,
            gate_programs: vec![
                record(1064, 0x111, 0x112, false, 20_000, 18_000, 4),
                record(1448, 0x181, 0x182, true, 2_000, 0, 0),
            ],
            last_error_code: 0,
            card_backend: "fake".to_string(),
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
        };
        shared.record_descramble(status.clone());
        assert_eq!(
            shared.hls_selection(),
            Some(EncoderPids {
                program: 1448,
                video: 0x181,
                audio: 0x182
            })
        );

        // The gate is responsible but has not named a programme yet: wait for
        // the criterion, never fall back to the live PAT's first entry.
        status.gate_programs = Vec::new();
        shared.record_descramble(status.clone());
        assert_eq!(shared.hls_selection(), None);

        // A decodable record whose PMT names no video PID cannot be pinned.
        status.gate_programs = vec![record(1448, 0, 0, true, 2_000, 0, 0)];
        shared.record_descramble(status.clone());
        assert_eq!(shared.hls_selection(), None);

        // Descrambling is disabled: the stream is clear, and the first live
        // programme with a video PID is the honest choice (the legacy path).
        status.enabled = false;
        status.gate_programs = Vec::new();
        shared.record_descramble(status);
        assert_eq!(
            shared.hls_selection(),
            Some(EncoderPids {
                program: 1064,
                video: 0x111,
                audio: 0x112
            })
        );
    }

    /// [LATCHFIX2] `/api/status` must expose the per-programme table that
    /// explains the spawn decision: the operator was blind to the gate's
    /// per-programme accounting during the LATCHFIX bench failure.
    #[test]
    fn the_status_table_names_every_programme_evidence() {
        let shared = shared();
        shared.record_descramble(DescrambleRecord {
            enabled: true,
            card: 0,
            keys: 1,
            state: 2,
            psi: 1,
            programs: 2,
            input_bytes: 0,
            output_bytes: 0,
            undecrypted: 18_000,
            ecm_unpurchased: 4,
            gate_programs: vec![
                ProgramRecord {
                    program_number: 1064,
                    flags: 0,
                    video_pid: 0x111,
                    audio_pid: 0x112,
                    total_packets: 20_000,
                    undecrypted_packets: 18_000,
                    ecm_unpurchased: 4,
                    window_packets: 64,
                    window_undecrypted: 64,
                    video_clean: 0,
                    audio_clean: 0,
                    video_headers: 0,
                    audio_headers: 0,
                    audio_window_packets: 8,
                    audio_window_undecrypted: 8,
                },
                ProgramRecord {
                    program_number: 1448,
                    flags: PROGRAM_DECODABLE | PROGRAM_WINDOW_READY,
                    video_pid: 0x181,
                    audio_pid: 0x182,
                    total_packets: 180,
                    undecrypted_packets: 16,
                    ecm_unpurchased: 0,
                    window_packets: 64,
                    window_undecrypted: 0,
                    video_clean: 50,
                    audio_clean: 14,
                    video_headers: 2,
                    audio_headers: 10,
                    audio_window_packets: 8,
                    audio_window_undecrypted: 0,
                },
            ],
            last_error_code: 0,
            card_backend: "fake".to_string(),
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
            /* Nonzero so the assertion below proves the server
             * renders the diagnostics, not just the struct default. */
            rearm_incomplete: 7,
            psi_ecm_len: 183,
        });
        let body = shared.body();
        assert!(
            body.contains(r#""rearm_incomplete":7,"psi_ecm_len":183,"#),
            "the re-arm diagnostics reach the descramble object: {body}"
        );
        assert!(
            body.contains(
                "\"programmes\":[{\"program\":1064,\"video_pid\":273,\"audio_pid\":274,\
                 \"total\":20000,\"undecrypted\":18000,\"unpurchased\":4,\
                 \"decodable\":false,\"window\":64,\"window_undecrypted\":64,\
                 \"video_clean\":0,\"audio_clean\":0,\"video_headers\":0,\
                 \"audio_headers\":0,\"audio_window\":8,\
                 \"audio_window_undecrypted\":8}"
            ),
            "{body}"
        );
        assert!(
            body.contains(
                "{\"program\":1448,\"video_pid\":385,\"audio_pid\":386,\
                 \"total\":180,\"undecrypted\":16,\"unpurchased\":0,\
                 \"decodable\":true,\"window\":64,\"window_undecrypted\":0,\
                 \"video_clean\":50,\"audio_clean\":14,\"video_headers\":2,\
                 \"audio_headers\":10,\"audio_window\":8,\
                 \"audio_window_undecrypted\":0}"
            ),
            "{body}"
        );
    }

    /// FIX2B: the periodic measurement-block refresh is allowed only while the
    /// cached lock is `sync` (0x02) or `locked` (0x03); `acquiring`, `no_signal`
    /// and the no-record state must leave the device alone after the tune.
    #[test]
    fn lock_is_live_only_for_sync_or_locked() {
        let shared = shared();
        assert!(!shared.lock_is_live(), "no record yet");
        shared.record_lock(0x10, "no_signal", None);
        assert!(!shared.lock_is_live(), "no_signal is not live");
        shared.refresh_lock(0x00, "acquiring", None);
        assert!(!shared.lock_is_live(), "acquiring is not live");
        shared.refresh_lock(0x02, "sync", None);
        assert!(shared.lock_is_live(), "sync is live");
        shared.refresh_lock(0x03, "locked", None);
        assert!(shared.lock_is_live(), "locked is live");
        shared.record_lock(0x10, "no_signal", None);
        assert!(!shared.lock_is_live(), "a later no_signal clears live");
    }

    /// A degraded output validator produces a degraded state in `/api/status`.
    #[test]
    fn a_degraded_output_is_a_degraded_descramble_state() {
        use super::{DescrambleRecord, Shared};
        use crate::stream::Hub;
        use std::sync::Arc;

        let shared = Shared::new(
            "fake",
            4,
            65_536,
            65_536,
            Arc::new(Hub::new(65_536)),
            crate::scan::Store::new(),
            "/tmp/xit-test-store.json".to_string(),
            crate::guide::Store::new(),
            "/tmp/xit-test-guide.json".to_string(),
            crate::recordings::Store::new(),
            std::path::PathBuf::from("/tmp/xit-test-recordings"),
        );
        shared.record_descramble(DescrambleRecord {
            enabled: true,
            card: 0,
            keys: 1,
            state: 4,
            psi: 1,
            programs: 4,
            input_bytes: 8_388_608,
            output_bytes: 8_389_360,
            undecrypted: 0,
            ecm_unpurchased: 0,
            gate_programs: Vec::new(),
            last_error_code: 0,
            card_backend: "script".to_string(),
            transform: "rc4-percall".to_string(),
            last_error: String::new(),
            validation: 3,
            video_pid: 0x0111,
            seq_headers: 8,
            video_pes: 646,
            video_packets: 42_435,
            validation_failures: 1,
            recoveries: 0,
            validation_reason: "no MPEG-2 sequence header in 17299 video packets".to_string(),
            rearm_incomplete: 0,
            psi_ecm_len: 0,
        });
        let body = shared.body();
        assert!(
            body.contains(
                r#""descramble":{"enabled":true,"card":"ok","keys":"ok","state":"degraded""#
            ),
            "the state word is degraded, not running: {body}"
        );
        assert!(
            body.contains(r#""validation":{"state":"degraded","video_pid":273"#),
            "the validator's own object is present: {body}"
        );
        assert!(
            body.contains(r#""reason":"no MPEG-2 sequence header"#),
            "the reason travels with the status: {body}"
        );
        assert!(shared.descramble_degraded());
    }

    /// A tune clears the previous channel's decoder gate verdict.
    #[test]
    fn a_tune_resets_the_descramble_verdict() {
        use super::{Band, DescrambleRecord, Shared};
        use crate::stream::Hub;
        use std::sync::Arc;

        let shared = Shared::new(
            "fake",
            4,
            65_536,
            65_536,
            Arc::new(Hub::new(65_536)),
            crate::scan::Store::new(),
            "/tmp/xit-test-store.json".to_string(),
            crate::guide::Store::new(),
            "/tmp/xit-test-guide.json".to_string(),
            crate::recordings::Store::new(),
            std::path::PathBuf::from("/tmp/xit-test-recordings"),
        );
        shared.record_descramble(DescrambleRecord {
            enabled: true,
            card: 0,
            keys: 1,
            state: 2,
            psi: 1,
            programs: 4,
            input_bytes: 8_388_608,
            output_bytes: 8_389_360,
            undecrypted: 0,
            ecm_unpurchased: 0,
            gate_programs: Vec::new(),
            last_error_code: 0,
            card_backend: "script".to_string(),
            transform: "rc4-percall".to_string(),
            last_error: String::new(),
            validation: 1,
            video_pid: 0x0111,
            seq_headers: 8,
            video_pes: 646,
            video_packets: 42_435,
            validation_failures: 0,
            recoveries: 0,
            validation_reason: String::new(),
            rearm_incomplete: 0,
            psi_ecm_len: 0,
        });
        let before = shared.body();
        assert!(
            before.contains(r#""keys":"ok","state":"running""#),
            "the pre-tune record is green: {before}"
        );

        shared.record_tune(Band::Terrestrial, 545_142_000, 545_142);
        let after = shared.body();
        assert!(
            after.contains(r#""keys":"waiting","state":"waiting_psi""#),
            "the tune drops the old green verdict: {after}"
        );
        assert!(
            after.contains(r#""validation":{"state":"pending","video_pid":0"#),
            "the validator is pending until the new stream proves itself: {after}"
        );
    }

    /// [FIX8] A satellite lock record carries the raw 3-byte page into
    /// `/api/status`; a terrestrial record keeps the pre-FIX8 document (no
    /// `page` member at all).
    #[test]
    fn a_satellite_lock_page_reaches_the_status_document() {
        let shared = shared();
        shared.record_lock(0x03, "locked", Some([0x35, 0x00, 0x7c]));
        let body = shared.body();
        assert!(
            body.contains("\"page\":[53,0,124]"),
            "the raw satellite page is in the status document: {body}"
        );

        shared.refresh_lock(0x03, "locked", None);
        let body = shared.body();
        assert!(
            !body.contains("\"page\""),
            "a terrestrial record has no page member: {body}"
        );
    }

    #[test]
    fn tcp_sink_uses_64mib_floor_while_local_keeps_10gib_floor() {
        let now = crate::scan::now_unix();
        let event = crate::guide::Event {
            band: "isdb-t".to_string(),
            freq_hz: 515_142_000,
            onid: 4,
            tsid: 32740,
            service_id: 23608,
            event_id: 42,
            start: now + 600,
            duration: 600,
            version: 0,
            table_id: 0,
            title: "Test Show".to_string(),
            desc: String::new(),
            desc_long: String::new(),
            genre: None,
        };

        // 1. Local sink: 256 MiB free -> refused with disk_low, floor_bytes == 10 GiB.
        let local_shared = shared();
        local_shared.set_disk_free_override(Some(256 * 1024 * 1024));
        let local_json = local_shared.recordings_json();
        assert!(
            local_json.contains("\"floor_bytes\":10737418240"),
            "local floor_bytes must be 10 GiB: {local_json}"
        );
        let err = local_shared
            .recording_reserve(&event, "TOKYO MX1", crate::recordings::CmPolicy::Cut)
            .unwrap_err();
        assert_eq!(err, "disk_low");

        // 2. TCP sink: 256 MiB free -> accepted, floor_bytes == 64 MiB.
        let tcp_shared = shared().with_record_sink(crate::recordings::SinkSpec::Tcp {
            host: "127.0.0.1".to_string(),
            port: 9100,
        });
        tcp_shared.set_disk_free_override(Some(256 * 1024 * 1024));
        let tcp_json = tcp_shared.recordings_json();
        assert!(
            tcp_json.contains("\"floor_bytes\":67108864"),
            "tcp floor_bytes must be 64 MiB: {tcp_json}"
        );
        let entry = tcp_shared
            .recording_reserve(&event, "TOKYO MX1", crate::recordings::CmPolicy::Cut)
            .expect("256 MiB free must succeed under TCP sink 64 MiB floor");
        assert_eq!(entry.service_id, 23608);

        // 3. TCP sink: 32 MiB free -> refused with disk_low.
        tcp_shared.set_disk_free_override(Some(32 * 1024 * 1024));
        let err_32 = tcp_shared
            .recording_reserve(
                &crate::guide::Event {
                    event_id: 43,
                    start: now + 1800,
                    duration: 600,
                    ..event
                },
                "TOKYO MX1",
                crate::recordings::CmPolicy::Cut,
            )
            .unwrap_err();
        assert_eq!(err_32, "disk_low");
    }

    #[test]
    fn push_start_respects_worker_disk_floor() {
        let now = crate::scan::now_unix();
        let s = shared();
        s.set_disk_free_override(Some(256 * 1024 * 1024));
        let err = s
            .recording_push_start(
                "push-low-disk-1",
                "isdb-t",
                515_142_000,
                23608,
                1,
                "Show",
                "MX1",
                crate::recordings::CmPolicy::Keep,
                now,
                now + 600,
            )
            .unwrap_err();
        assert_eq!(err, "disk_low");
        assert!(s.recording_entry("push-low-disk-1").is_none());
    }

    #[test]
    fn ingest_sweep_cases_and_invariants() {
        let dir = std::env::temp_dir().join(format!(
            "xit-sweep-unit-{}-{}",
            std::process::id(),
            crate::scan::now_unix()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let guide_path = dir.join("xit-guide.json");
        let rec_dir = dir.join("recordings");
        std::fs::create_dir_all(&rec_dir).unwrap();

        let now = crate::scan::now_unix();
        let mut store = crate::recordings::Store::new();
        // Case (i): stuck push Recording with settled >0B file.
        store
            .register_push_start(
                "case1-stuck",
                "isdb-t",
                515_142_000,
                23608,
                1,
                "Case 1",
                "MX1",
                crate::recordings::CmPolicy::Keep,
                rec_dir.join("case1-stuck.ts").to_str().unwrap(),
                now - 60,
                now + 540,
                now - 60,
            )
            .unwrap();
        std::fs::write(rec_dir.join("case1-stuck.ts"), vec![0x47u8; 188 * 4]).unwrap();

        // Case (ii): stuck push Recording >10min old with no .ts.
        store
            .register_push_start(
                "case2-missing",
                "isdb-t",
                515_142_000,
                23608,
                2,
                "Case 2",
                "MX1",
                crate::recordings::CmPolicy::Keep,
                rec_dir.join("case2-missing.ts").to_str().unwrap(),
                now - 700,
                now - 100,
                now - 700,
            )
            .unwrap();

        // Non-Recording states that must NEVER be touched:
        for (id, st) in [
            ("stay-interrupted", crate::recordings::State::Interrupted),
            ("stay-recorded", crate::recordings::State::Recorded),
            ("stay-converting", crate::recordings::State::Converting),
            ("stay-ready", crate::recordings::State::Ready),
            ("stay-convfail", crate::recordings::State::ConversionFailed),
        ] {
            store
                .register_push_start(
                    id,
                    "isdb-t",
                    515_142_000,
                    23608,
                    3,
                    id,
                    "MX1",
                    crate::recordings::CmPolicy::Keep,
                    rec_dir.join(format!("{id}.ts")).to_str().unwrap(),
                    now - 1000,
                    now - 400,
                    now - 1000,
                )
                .unwrap();
            let e = store.find_mut(id).unwrap();
            e.state = st;
            e.reason = Some("keep-me".to_string());
        }

        // Case (iii): unindexed reservation-pattern >0B file.
        std::fs::write(rec_dir.join("1700000100-5c38-0111.ts"), vec![0x47u8; 188 * 3]).unwrap();
        // Zero-byte unindexed file: must be skipped.
        std::fs::write(rec_dir.join("zero-byte.ts"), b"").unwrap();
        // Unsettled by held writer lock: must be skipped.
        let locked_path = rec_dir.join("locked-live.ts");
        std::fs::write(&locked_path, vec![0x47u8; 188 * 2]).unwrap();
        let lock_file = std::fs::File::options()
            .read(true)
            .write(true)
            .open(&locked_path)
            .unwrap();
        lock_file.try_lock().unwrap();

        // Tombstoned id: removed from index while .ts remains on disk -> must NOT be re-adopted.
        store
            .register_push_start(
                "tomb-1",
                "isdb-t",
                515_142_000,
                23608,
                4,
                "Tomb",
                "MX1",
                crate::recordings::CmPolicy::Keep,
                rec_dir.join("tomb-1.ts").to_str().unwrap(),
                now - 100,
                now + 500,
                now - 100,
            )
            .unwrap();
        std::fs::write(rec_dir.join("tomb-1.ts"), vec![0x47u8; 188 * 2]).unwrap();

        let shared_inst = Shared::new(
            "fake",
            4,
            1024 * 1024,
            16384,
            Arc::new(crate::stream::Hub::new(1024 * 1024)),
            crate::scan::Store::new(),
            dir.join("scan.json").to_string_lossy().into_owned(),
            crate::guide::Store::new(),
            guide_path.to_string_lossy().into_owned(),
            store,
            rec_dir.clone(),
        )
        .with_ingest_sweep(true)
        .with_ingest_sweep_timings(
            std::time::Duration::from_secs(0),
            std::time::Duration::from_secs(60),
        );
        assert!(shared_inst.recording_remove("tomb-1").is_some());

        let log = crate::logging::Log::open(None, crate::logging::Level::Info).unwrap();
        let list_files = || {
            let mut v: Vec<String> = std::fs::read_dir(&rec_dir)
                .unwrap()
                .flatten()
                .map(|e| e.file_name().to_string_lossy().into_owned())
                .filter(|n| !n.starts_with("xit-recordings.json"))
                .collect();
            v.sort();
            v
        };
        let before_files = list_files();

        // Pass 1: acts on case (i), (ii), (iii) = 3 actions.
        let actions1 = shared_inst.ingest_sweep_once(&log);
        assert_eq!(actions1, 3, "expected 3 sweep actions on pass 1");
        // Pass 2: idempotent (0 actions).
        let actions2 = shared_inst.ingest_sweep_once(&log);
        assert_eq!(actions2, 0, "second pass must be idempotent");
        assert_eq!(list_files(), before_files, "sweep must never delete/rename files");

        assert_eq!(
            shared_inst.recording_entry("case1-stuck").unwrap().state,
            crate::recordings::State::Recorded
        );
        let c2 = shared_inst.recording_entry("case2-missing").unwrap();
        assert_eq!(c2.state, crate::recordings::State::Interrupted);
        assert_eq!(c2.reason.as_deref(), Some("no TS landed on the receiver"));

        let c3 = shared_inst.recording_entry("1700000100-5c38-0111").unwrap();
        assert_eq!(c3.state, crate::recordings::State::Recorded);
        assert_eq!(c3.source, "push");
        assert_eq!(c3.service_id, 0x5c38);
        assert_eq!(c3.event_id, 0x0111);
        assert_eq!(c3.start, 1700000100);
        assert!(!c3.title.is_empty());

        assert!(shared_inst.recording_entry("zero-byte").is_none());
        assert!(shared_inst.recording_entry("locked-live").is_none());
        assert!(shared_inst.recording_entry("tomb-1").is_none());
        for (id, st) in [
            ("stay-interrupted", crate::recordings::State::Interrupted),
            ("stay-recorded", crate::recordings::State::Recorded),
            ("stay-converting", crate::recordings::State::Converting),
            ("stay-ready", crate::recordings::State::Ready),
            ("stay-convfail", crate::recordings::State::ConversionFailed),
        ] {
            let e = shared_inst.recording_entry(id).unwrap();
            assert_eq!(e.state, st);
            assert_eq!(e.reason.as_deref(), Some("keep-me"));
        }
        drop(lock_file);

        // Fresh mtime test: with 30s settle_age, newly written file is skipped.
        std::fs::write(rec_dir.join("fresh-unsettled.ts"), vec![0x47u8; 188 * 2]).unwrap();
        let fresh_shared = shared_inst.with_ingest_sweep_timings(
            std::time::Duration::from_secs(30),
            std::time::Duration::from_secs(60),
        );
        assert_eq!(fresh_shared.ingest_sweep_once(&log), 0);
        assert!(fresh_shared.recording_entry("fresh-unsettled").is_none());

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn ingest_sweep_settled_zero_byte_recording_becomes_interrupted() {
        let dir = std::env::temp_dir().join(format!(
            "xit-sweep-zero-{}-{}",
            std::process::id(),
            crate::scan::now_unix()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let guide_path = dir.join("xit-guide.json");
        let rec_dir = dir.join("recordings");
        std::fs::create_dir_all(&rec_dir).unwrap();

        let now = crate::scan::now_unix();
        let mut store = crate::recordings::Store::new();
        for id in ["zero-settled", "zero-locked", "zero-fresh"] {
            store
                .register_push_start(
                    id,
                    "isdb-t",
                    515_142_000,
                    23608,
                    1,
                    id,
                    "MX1",
                    crate::recordings::CmPolicy::Keep,
                    rec_dir.join(format!("{id}.ts")).to_str().unwrap(),
                    now - 60,
                    now + 540,
                    now - 60,
                )
                .unwrap();
            std::fs::write(rec_dir.join(format!("{id}.ts")), b"").unwrap();
        }

        let lock_file = std::fs::File::options()
            .read(true)
            .write(true)
            .open(rec_dir.join("zero-locked.ts"))
            .unwrap();
        lock_file.try_lock().unwrap();

        let shared_inst = Shared::new(
            "fake",
            4,
            1024 * 1024,
            16384,
            Arc::new(crate::stream::Hub::new(1024 * 1024)),
            crate::scan::Store::new(),
            dir.join("scan.json").to_string_lossy().into_owned(),
            crate::guide::Store::new(),
            guide_path.to_string_lossy().into_owned(),
            store,
            rec_dir.clone(),
        )
        .with_ingest_sweep(true)
        .with_ingest_sweep_timings(
            std::time::Duration::from_secs(30),
            std::time::Duration::from_secs(60),
        );
        let log = crate::logging::Log::open(None, crate::logging::Level::Info).unwrap();

        // With 30s settle_age, all 3 fresh 0-byte files are unsettled and left Recording.
        assert_eq!(shared_inst.ingest_sweep_once(&log), 0);
        assert_eq!(
            shared_inst.recording_entry("zero-settled").unwrap().state,
            crate::recordings::State::Recording
        );

        // With 0s settle_age, zero-settled becomes Interrupted("no TS landed on the receiver"),
        // while zero-locked (writer lock held) stays Recording.
        let settled_inst = shared_inst.with_ingest_sweep_timings(
            std::time::Duration::from_secs(0),
            std::time::Duration::from_secs(60),
        );
        // Remove zero-fresh so only zero-settled and zero-locked are tested under 0s settle_age.
        let _ = std::fs::remove_file(rec_dir.join("zero-fresh.ts"));
        assert_eq!(settled_inst.ingest_sweep_once(&log), 1);
        let e = settled_inst.recording_entry("zero-settled").unwrap();
        assert_eq!(e.state, crate::recordings::State::Interrupted);
        assert_eq!(e.reason.as_deref(), Some("no TS landed on the receiver"));
        assert_eq!(
            settled_inst.recording_entry("zero-locked").unwrap().state,
            crate::recordings::State::Recording
        );
        // Idempotent on second pass.
        assert_eq!(settled_inst.ingest_sweep_once(&log), 0);

        drop(lock_file);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn status_json_includes_guide_cadence_telemetry() {
        let dir = std::env::temp_dir().join(format!("xit-t6-state-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let rec_dir = dir.join("rec");
        std::fs::create_dir_all(&rec_dir).unwrap();

        let shared = Shared::new(
            "fake",
            4,
            1024 * 1024,
            16384,
            Arc::new(crate::stream::Hub::new(1024 * 1024)),
            crate::scan::Store::new(),
            dir.join("scan.json").to_string_lossy().into_owned(),
            crate::guide::Store::new(),
            dir.join("guide.json").to_string_lossy().into_owned(),
            crate::recordings::Store::new(),
            rec_dir,
        );
        shared.set_guide_cadence_config(21_600, 900);
        shared.set_guide_last_auto_refresh(1_700_000_000);
        shared.update_guide_cadence(|c| {
            c.running = true;
            c.last_outcome = Some("ok".to_string());
            c.last_preempt_reason = Some("viewer".to_string());
        });

        let body = shared.body_with_hls_and_lock(super::HlsView::disabled(), None);
        let parsed = crate::json::parse(&body).expect("status json parses");
        let gc = parsed.get("guide_cadence").expect("guide_cadence present");
        assert_eq!(gc.get("enabled"), Some(&crate::json::Value::Bool(true)));
        assert_eq!(gc.get("interval_secs").and_then(crate::json::Value::as_u64), Some(21_600));
        assert_eq!(gc.get("lead_secs").and_then(crate::json::Value::as_u64), Some(900));
        assert_eq!(gc.get("running"), Some(&crate::json::Value::Bool(true)));
        assert_eq!(
            gc.get("last_auto_refresh").and_then(crate::json::Value::as_u64),
            Some(1_700_000_000)
        );
        assert_eq!(
            gc.get("next_eligible_at").and_then(crate::json::Value::as_u64),
            Some(1_700_021_600)
        );
        assert_eq!(gc.get("last_outcome").and_then(crate::json::Value::as_str), Some("ok"));
        assert_eq!(
            gc.get("last_preempt_reason").and_then(crate::json::Value::as_str),
            Some("viewer")
        );

        let _ = std::fs::remove_dir_all(&dir);
    }
}
