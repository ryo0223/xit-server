//! [EPG] Timer recordings: the reservation/recording state machine, the
//! persisted index, the TS writer and the MP4 conversion stage.
//!
//! # The two boundaries this module keeps
//!
//! 1. **Storage is an index entry plus file locators** (EPG addendum 2). The
//!    list/play/delete API reads `ts_path`/`mp4_path`, never a path it derived
//!    from the id, so a future ESP32 push can register an entry whose bytes
//!    this process never wrote. [`Store::register_pushed`] is that additive
//!    step: give it a completed file locator and it appends a `ready` entry.
//! 2. **Capture is a zero-risk byte copy** (addendum 3). The recorder writes
//!    the TS the hub already delivers; conversion is a separate, single-slot,
//!    low-priority background job. A failed conversion keeps the TS.
//!
//! # Tuner conflict policy (v1, operator-configurable)
//!
//! - tuner idle at air time: tune and record;
//! - a stream is running on the same mux: record from that stream (fan-out);
//! - a stream is running on a different mux: live viewing wins, the recording
//!   is marked `conflict` and never yanks the tuner;
//! - a viewer stop/tune during a recording ends it as `interrupted`.
//!
//! The actor owns the decisions; this module owns the states and their JSON.

use crate::guide;
use crate::json::{self, Value};
use std::fs;
use std::io::Write as _;
use std::net::{Shutdown, TcpStream, ToSocketAddrs};
use std::os::raw::{c_char, c_int, c_void};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

/// The index document version.
pub const STORE_VERSION: u64 = 1;
/// The hard stop: recording never runs past end + this (brief: 120 s).
pub const OVERRUN_SECS: u64 = 120;
/// The disk floor: below this many free bytes no new reservation is accepted
/// and a running recording stops as `disk_full`. 10 GiB is the brief's order.
pub const DISK_FLOOR_BYTES: u64 = 10 * 1024 * 1024 * 1024;
/// State-store floor when `--record-sink tcp://...` streams TS bytes off-box:
/// protects local JSON store saves without requiring 10 GiB of TS headroom.
pub const TCP_STATE_FLOOR_BYTES: u64 = 64 * 1024 * 1024;
/// A recording is "late" when it starts more than this after its event start.
/// A normal actor tick starts it within a second; a restart in the middle of a
/// window is the case the brief asks to mark.
pub const LATE_AFTER_SECS: u64 = 5;
/// A converted MP4 smaller than this is not a plausible saved programme.
pub const MIN_MP4_BYTES: u64 = 64 * 1024;
/// One conversion's hard deadline.
pub const CONVERSION_TIMEOUT_SECS: u64 = 4 * 3600;

const RECORDER_CHUNK: usize = 192 * 1024;

/// One recording's lifecycle. `recording`/`converting` are live; everything
/// else is a terminal state the list must show with its reason.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum State {
    Reserved,
    Recording,
    /// TS capture finished; the MP4 conversion has not started yet.
    Recorded,
    Converting,
    /// MP4 verified; the TS is deleted.
    Ready,
    Conflict,
    Missed,
    Interrupted,
    DiskFull,
    ConversionFailed,
}

impl State {
    pub fn as_str(self) -> &'static str {
        match self {
            State::Reserved => "reserved",
            State::Recording => "recording",
            State::Recorded => "recorded",
            State::Converting => "converting",
            State::Ready => "ready",
            State::Conflict => "conflict",
            State::Missed => "missed",
            State::Interrupted => "interrupted",
            State::DiskFull => "disk_full",
            State::ConversionFailed => "conversion_failed",
        }
    }

    pub fn from_str(text: &str) -> Option<Self> {
        Some(match text {
            "reserved" => State::Reserved,
            "recording" => State::Recording,
            "recorded" => State::Recorded,
            "converting" => State::Converting,
            "ready" => State::Ready,
            "conflict" => State::Conflict,
            "missed" => State::Missed,
            "interrupted" => State::Interrupted,
            "disk_full" => State::DiskFull,
            "conversion_failed" => State::ConversionFailed,
            _ => return None,
        })
    }

    /// True for a state that will not change without another request.
    pub fn is_terminal(self) -> bool {
        !matches!(self, State::Reserved | State::Recording | State::Recorded)
    }

    /// The playable file the state offers, in preference order.
    pub fn playable(self) -> bool {
        matches!(
            self,
            State::Recorded | State::Ready | State::ConversionFailed
        )
    }
}

/// [CMINC] What the user chose for one recording: cut the detected commercial
/// ranges out of the saved MP4 (today's behaviour) or keep the programme
/// complete. The policy is stored with the reservation so the conversion stage
/// never has to guess.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum CmPolicy {
    Cut,
    Keep,
}

impl CmPolicy {
    pub fn as_str(self) -> &'static str {
        match self {
            CmPolicy::Cut => "cut",
            CmPolicy::Keep => "keep",
        }
    }

    pub fn from_str(text: &str) -> Option<Self> {
        Some(match text {
            "cut" => CmPolicy::Cut,
            "keep" => CmPolicy::Keep,
            _ => return None,
        })
    }
}

impl Default for CmPolicy {
    fn default() -> Self {
        CmPolicy::Cut
    }
}

/// One detected commercial range, in milliseconds from the start of the TS.
/// Milliseconds keep the index exact and `Eq`; the JSON renders seconds.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct CmRange {
    pub start_ms: u64,
    pub end_ms: u64,
}

#[cfg(test)]
impl CmRange {
    pub fn start_s(self) -> f64 {
        self.start_ms as f64 / 1000.0
    }

    pub fn end_s(self) -> f64 {
        self.end_ms as f64 / 1000.0
    }
}

/// One reservation/recording. `ts_path`/`mp4_path` are the file locators the
/// API serves and deletes; nothing derives them from `id` again.
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct Entry {
    pub id: String,
    pub band: String,
    pub freq_hz: u64,
    pub service_id: u16,
    pub event_id: u16,
    pub title: String,
    pub service_name: String,
    pub start: u64,
    pub end: u64,
    pub state: State,
    pub reason: Option<String>,
    pub ts_path: Option<String>,
    pub mp4_path: Option<String>,
    pub ts_bytes: u64,
    pub mp4_bytes: u64,
    pub created_at: u64,
    pub started_at: Option<u64>,
    pub finished_at: Option<u64>,
    pub late: bool,
    /// "service" (PID-filtered) or "mux" (full transport stream); `None`
    /// before capture starts.
    pub filter: Option<String>,
    /// "capture" for bytes this server recorded; a future push uses "push".
    pub source: String,
    /// How the MP4 was verified ("ffprobe" / "structure"), when ready.
    pub verify: Option<String>,
    /// [CMCUT] Detected commercial ranges, seconds from the TS start. `None`
    /// until detection ran; `Some([])` means detection ran and found none.
    pub cm_ranges: Option<Vec<CmRange>>,
    /// [CMCUT] "applied" when the saved MP4 excludes the ranges, "skipped"
    /// when the full programme was converted instead, `null` before then.
    pub cm_cut: Option<String>,
    /// [CMCUT] Why the cut was skipped (detector failure, no ranges, a failed
    /// cut encode, or a duration check the cut did not pass).
    pub cm_cut_reason: Option<String>,
    /// [CMINC] The user's per-recording choice: cut CMs (default) or keep the
    /// programme complete. Old index entries without the field load as `Cut`.
    pub cm_policy: CmPolicy,
    /// [CMINC] Incremental analysis state: `running` while the recording is
    /// live, `done` when its ranges were finalized before conversion, `failed`
    /// when the batch detector took over (`None` when no analysis ran, e.g.
    /// a `keep` recording or a legacy entry).
    pub cm_analysis: Option<String>,
    /// [CMINC] Why incremental analysis fell back to batch detection.
    pub cm_analysis_reason: Option<String>,
}

impl Entry {
    /// The file a Play action should serve: MP4 when verified, else the TS.
    pub fn play_path(&self) -> Option<(&'static str, &str)> {
        if self.state == State::Ready {
            if let Some(path) = self.mp4_path.as_deref() {
                return Some(("mp4", path));
            }
        }
        self.ts_path.as_deref().map(|path| ("ts", path))
    }

    fn same_reservation(
        &self,
        band: &str,
        freq_hz: u64,
        service_id: u16,
        event_id: u16,
        start: u64,
    ) -> bool {
        self.band == band
            && self.freq_hz == freq_hz
            && self.service_id == service_id
            && self.event_id == event_id
            && self.start == start
    }
}

/// The persisted recordings index.
#[derive(Clone, Debug, Default)]
pub struct Store {
    pub entries: Vec<Entry>,
    pub updated_at: u64,
}

impl Store {
    pub fn new() -> Self {
        Self::default()
    }

    /// Creates a reservation. Refuses an event that already ended, an event
    /// outside the stored guide, and the same event reserved twice.
    pub fn reserve(
        &mut self,
        event: &guide::Event,
        service_name: &str,
        cm_policy: CmPolicy,
        now: u64,
    ) -> Result<Entry, String> {
        if event.end() <= now {
            return Err("event_ended".to_string());
        }
        if self.entries.iter().any(|entry| {
            entry.same_reservation(
                &event.band,
                event.freq_hz,
                event.service_id,
                event.event_id,
                event.start,
            )
        }) {
            return Err("already_reserved".to_string());
        }
        let id = format!(
            "{}-{:04x}-{:04x}",
            event.start, event.service_id, event.event_id
        );
        let entry = Entry {
            id,
            band: event.band.clone(),
            freq_hz: event.freq_hz,
            service_id: event.service_id,
            event_id: event.event_id,
            title: event.title.clone(),
            service_name: service_name.to_string(),
            start: event.start,
            end: event.end(),
            state: State::Reserved,
            reason: None,
            ts_path: None,
            mp4_path: None,
            ts_bytes: 0,
            mp4_bytes: 0,
            created_at: now,
            started_at: None,
            finished_at: None,
            late: false,
            filter: None,
            source: "capture".to_string(),
            verify: None,
            cm_ranges: None,
            cm_cut: None,
            cm_cut_reason: None,
            cm_policy,
            cm_analysis: None,
            cm_analysis_reason: None,
        };
        self.entries.push(entry.clone());
        self.updated_at = now;
        Ok(entry)
    }

    pub fn find(&self, id: &str) -> Option<&Entry> {
        self.entries.iter().find(|entry| entry.id == id)
    }

    pub fn find_mut(&mut self, id: &str) -> Option<&mut Entry> {
        self.entries.iter_mut().find(|entry| entry.id == id)
    }

    /// [RECLOCK] The one entry that currently holds the tuner, if any.
    /// `recording` is the lock state the brief names; `converting` is not a
    /// tuner user.
    pub fn active_recording(&self) -> Option<&Entry> {
        self.entries
            .iter()
            .find(|entry| entry.state == State::Recording)
    }

    /// Removes an entry and returns it, so the caller can delete its locators.
    pub fn remove(&mut self, id: &str, now: u64) -> Option<Entry> {
        let index = self.entries.iter().position(|entry| entry.id == id)?;
        let entry = self.entries.remove(index);
        self.updated_at = now;
        Some(entry)
    }

    /// Applies one state change. `None` when the id is unknown.
    pub fn transition(
        &mut self,
        id: &str,
        state: State,
        reason: Option<String>,
        now: u64,
    ) -> Option<&Entry> {
        {
            let entry = self.find_mut(id)?;
            entry.state = state;
            if reason.is_some() {
                entry.reason = reason;
            }
            if state == State::Recording && entry.started_at.is_none() {
                entry.started_at = Some(now);
            }
            if state.is_terminal() {
                entry.finished_at = Some(now);
            }
        }
        self.updated_at = now;
        self.find(id)
    }

    /// [CONV-RETRY] Re-queues a `conversion_failed` or `interrupted` entry for
    /// conversion via the single `recorded` slot. Leaves locators and CM ranges
    /// untouched; updates `finished_at = Some(now)` so it queues behind older
    /// `recorded` entries.
    pub fn requeue_conversion(
        &mut self,
        id: &str,
        cm_policy: Option<CmPolicy>,
        now: u64,
    ) -> Result<Entry, (u16, &'static str, &'static str)> {
        let Some(entry) = self.find_mut(id) else {
            return Err((404, "not_found", "no such recording"));
        };
        match entry.state {
            State::ConversionFailed | State::Interrupted => {}
            State::Ready => {
                return Err((409, "already_ready", "the recording is already converted"))
            }
            State::Recording => {
                return Err((409, "recording_active", "the recording is still in progress"))
            }
            State::Converting => {
                return Err((409, "conversion_active", "conversion is already running"))
            }
            State::Recorded => {
                return Err((409, "already_queued", "conversion is already queued"))
            }
            State::Reserved | State::Conflict | State::Missed | State::DiskFull => {
                return Err((
                    409,
                    "not_retryable",
                    "only failed or interrupted recordings can be retried",
                ))
            }
        }
        entry.state = State::Recorded;
        entry.reason = None;
        entry.finished_at = Some(now);
        if let Some(policy) = cm_policy {
            entry.cm_policy = policy;
        }
        let cloned = entry.clone();
        self.updated_at = now;
        Ok(cloned)
    }

    /// The reservations whose window is now live (`start <= now < end`).
    pub fn due(&self, now: u64) -> Vec<Entry> {
        let mut due: Vec<Entry> = self
            .entries
            .iter()
            .filter(|entry| entry.state == State::Reserved && entry.start <= now && now < entry.end)
            .cloned()
            .collect();
        due.sort_by_key(|entry| entry.start);
        due
    }

    /// [T6] Returns true when any `Reserved` entry is currently due or starts
    /// within `lead_secs` of `now` (`start <= now + lead_secs && now < end`).
    pub fn has_reservation_within(&self, now: u64, lead_secs: u64) -> bool {
        let horizon = now.saturating_add(lead_secs);
        self.entries.iter().any(|entry| {
            entry.state == State::Reserved && entry.start <= horizon && now < entry.end
        })
    }

    /// Marks every reservation whose window already ended as `missed`.
    pub fn mark_ended_reservations(&mut self, now: u64) -> bool {
        let mut changed = false;
        for entry in &mut self.entries {
            if entry.state == State::Reserved && entry.end <= now {
                entry.state = State::Missed;
                entry.reason = Some("the reservation's window ended before it fired".to_string());
                entry.finished_at = Some(now);
                changed = true;
            }
        }
        if changed {
            self.updated_at = now;
        }
        changed
    }

    /// The next TS awaiting conversion (oldest first).
    pub fn next_conversion(&self) -> Option<Entry> {
        let mut candidates: Vec<&Entry> = self
            .entries
            .iter()
            .filter(|entry| entry.state == State::Recorded)
            .collect();
        candidates.sort_by_key(|entry| (entry.finished_at.unwrap_or(0), entry.start));
        candidates.first().map(|entry| (*entry).clone())
    }

    /// Boot recovery (brief: reservations survive a restart). Live windows are
    /// returned so the actor can start them immediately, marked late.
    pub fn recover(&mut self, now: u64) -> Vec<Entry> {
        self.recover_with_options(now, false)
    }

    /// Boot recovery with optional `--ingest-sweep` behaviour: when
    /// `preserve_push` is true, `source == "push"` entries in `Recording`
    /// stay `Recording` so `ts-recv`'s EOF notify or the sweep can finalize
    /// them (while `cm_analysis: "running"` still flips to `"failed"`).
    pub fn recover_with_options(&mut self, now: u64, preserve_push: bool) -> Vec<Entry> {
        let mut late = Vec::new();
        for entry in &mut self.entries {
            match entry.state {
                State::Recording => {
                    if preserve_push && entry.source == "push" {
                        if entry.cm_analysis.as_deref() == Some("running") {
                            entry.cm_analysis = Some("failed".to_string());
                            entry.cm_analysis_reason = Some(
                                "server restarted while the incremental analysis was running"
                                    .to_string(),
                            );
                        }
                        continue;
                    }
                    entry.state = State::Interrupted;
                    entry.reason = Some("server restarted while recording".to_string());
                    entry.finished_at = Some(now);
                    /* [CMINC] A restarted worker cannot finalize; say so now so
                     * the index never keeps a stale `running` state. */
                    if entry.cm_analysis.as_deref() == Some("running") {
                        entry.cm_analysis = Some("failed".to_string());
                        entry.cm_analysis_reason = Some(
                            "server restarted while the incremental analysis was running"
                                .to_string(),
                        );
                    }
                }
                State::Recorded => {
                    /* [CMINC] The TS is complete but its incremental analysis
                     * did not finalize before the restart: batch detection is
                     * the fallback when conversion picks this entry up. */
                    if entry.cm_analysis.as_deref() == Some("running") {
                        entry.cm_analysis = Some("failed".to_string());
                        entry.cm_analysis_reason = Some(
                            "server restarted before the incremental analysis finalized"
                                .to_string(),
                        );
                    }
                }
                State::Converting => {
                    /* The TS is kept: a conversion that lost its process must
                     * never lose the programme (addendum 3). */
                    entry.state = State::ConversionFailed;
                    entry.reason = Some("server restarted during conversion".to_string());
                    entry.finished_at = Some(now);
                }
                State::Reserved => {
                    if entry.end <= now {
                        entry.state = State::Missed;
                        entry.reason =
                            Some("the window ended while the server was down".to_string());
                        entry.finished_at = Some(now);
                    } else if entry.start <= now {
                        entry.late = true;
                        late.push(entry.clone());
                    }
                }
                _ => {}
            }
        }
        self.updated_at = now;
        late
    }

    /// The addendum-2 ingest seam: register a completed file another process
    /// produced. It is exactly the same index entry as a local recording, so
    /// list/play/delete need no new branch. Returns an error on a duplicate id.
    pub fn register_pushed(
        &mut self,
        id: &str,
        title: &str,
        service_name: &str,
        ts_path: Option<&str>,
        mp4_path: Option<&str>,
        start: u64,
        end: u64,
        now: u64,
    ) -> Result<(), String> {
        if self.find(id).is_some() {
            return Err("already_registered".to_string());
        }
        let path_of = |path: Option<&str>| path.map(str::to_string);
        self.entries.push(Entry {
            id: id.to_string(),
            band: "external".to_string(),
            freq_hz: 0,
            service_id: 0,
            event_id: 0,
            title: title.to_string(),
            service_name: service_name.to_string(),
            start,
            end,
            state: State::Ready,
            reason: None,
            ts_path: path_of(ts_path),
            mp4_path: path_of(mp4_path),
            ts_bytes: 0,
            mp4_bytes: 0,
            created_at: now,
            started_at: None,
            finished_at: Some(now),
            late: false,
            filter: None,
            source: "push".to_string(),
            verify: Some("external".to_string()),
            cm_ranges: Some(Vec::new()),
            cm_cut: None,
            cm_cut_reason: None,
            cm_policy: CmPolicy::Cut,
            cm_analysis: None,
            cm_analysis_reason: None,
        });
        self.updated_at = now;
        Ok(())
    }

    /// Registers an in-flight pushed recording (`State::Recording`, `source: "push"`).
    /// Idempotent when `id` is already in `State::Recording` with `source == "push"`,
    /// returning `Ok((entry, false))`; returns `Err("already_registered")` otherwise.
    #[allow(clippy::too_many_arguments)]
    pub fn register_push_start(
        &mut self,
        id: &str,
        band: &str,
        freq_hz: u64,
        service_id: u16,
        event_id: u16,
        title: &str,
        service_name: &str,
        cm_policy: CmPolicy,
        ts_path: &str,
        start: u64,
        end: u64,
        now: u64,
    ) -> Result<(Entry, bool), String> {
        if !valid_push_id(id) {
            return Err("bad_id".to_string());
        }
        if let Some(existing) = self.find(id) {
            if existing.state == State::Recording && existing.source == "push" {
                return Ok((existing.clone(), false));
            }
            return Err("already_registered".to_string());
        }
        let entry = Entry {
            id: id.to_string(),
            band: band.to_string(),
            freq_hz,
            service_id,
            event_id,
            title: title.to_string(),
            service_name: service_name.to_string(),
            start,
            end,
            state: State::Recording,
            reason: None,
            ts_path: Some(ts_path.to_string()),
            mp4_path: None,
            ts_bytes: 0,
            mp4_bytes: 0,
            created_at: now,
            started_at: Some(now),
            finished_at: None,
            late: false,
            filter: None,
            source: "push".to_string(),
            verify: None,
            cm_ranges: None,
            cm_cut: None,
            cm_cut_reason: None,
            cm_policy,
            cm_analysis: None,
            cm_analysis_reason: None,
        };
        self.entries.push(entry.clone());
        self.updated_at = now;
        Ok((entry, true))
    }

    /// Finalizes a pushed recording idempotently. Returns `Ok(None)` if already
    /// in a post-recording state (`Recorded`, `Converting`, `Ready`, `ConversionFailed`).
    pub fn finish_push(
        &mut self,
        id: &str,
        ok: bool,
        actual_ts_bytes: u64,
        reason: Option<String>,
        now: u64,
    ) -> Result<Option<Entry>, String> {
        let Some(entry) = self.find_mut(id) else {
            return Err("not_found".to_string());
        };
        if entry.source != "push" {
            return Err("not_push".to_string());
        }
        if matches!(
            entry.state,
            State::Recorded | State::Converting | State::Ready | State::ConversionFailed
        ) || (entry.state == State::Interrupted && entry.reason.is_some() && ok)
        {
            return Ok(None);
        }
        entry.ts_bytes = actual_ts_bytes;
        entry.finished_at = Some(now);
        if ok && actual_ts_bytes > 0 {
            entry.state = State::Recorded;
            entry.reason = None;
        } else {
            entry.state = State::Interrupted;
            entry.reason = reason.or_else(|| Some("push recording interrupted".to_string()));
        }
        let updated = entry.clone();
        self.updated_at = now;
        Ok(Some(updated))
    }

    /// Adopts an unindexed `.ts` file found by the ingest sweep as `Recorded`.
    pub fn adopt_unindexed_push(
        &mut self,
        id: &str,
        ts_path: &str,
        ts_bytes: u64,
        mtime_unix: u64,
        now: u64,
    ) -> Option<Entry> {
        if !valid_push_id(id) || self.find(id).is_some() || ts_bytes == 0 {
            return None;
        }
        let (start, service_id, event_id) = parse_reservation_id(id).unwrap_or((mtime_unix, 0, 0));
        let reason = "adopted by the ingest sweep without push/start metadata".to_string();
        let entry = Entry {
            id: id.to_string(),
            band: "external".to_string(),
            freq_hz: 0,
            service_id,
            event_id,
            title: format!("Recovered recording {id}"),
            service_name: String::new(),
            start,
            end: mtime_unix.max(start),
            state: State::Recorded,
            reason: Some(reason.clone()),
            ts_path: Some(ts_path.to_string()),
            mp4_path: None,
            ts_bytes,
            mp4_bytes: 0,
            created_at: now,
            started_at: Some(start),
            finished_at: Some(mtime_unix),
            late: false,
            filter: None,
            source: "push".to_string(),
            verify: None,
            cm_ranges: None,
            cm_cut: None,
            cm_cut_reason: None,
            cm_policy: CmPolicy::Cut,
            cm_analysis: Some("failed".to_string()),
            cm_analysis_reason: Some(reason),
        };
        self.entries.push(entry.clone());
        self.updated_at = now;
        Some(entry)
    }

    /// The `GET /api/recordings` list body.
    pub fn to_json(&self, disk_free: Option<u64>, floor_bytes: u64) -> String {
        let mut out = String::with_capacity(2048);
        out.push_str("{\"version\":");
        out.push_str(&STORE_VERSION.to_string());
        out.push_str(",\"updated_at\":");
        out.push_str(&self.updated_at.to_string());
        out.push_str(",\"disk\":{\"free_bytes\":");
        match disk_free {
            Some(bytes) => out.push_str(&bytes.to_string()),
            None => out.push_str("null"),
        }
        out.push_str(",\"floor_bytes\":");
        out.push_str(&floor_bytes.to_string());
        out.push_str("},\"recordings\":[");
        for (index, entry) in self.entries.iter().enumerate() {
            if index != 0 {
                out.push(',');
            }
            entry_json_into(&mut out, entry);
        }
        out.push_str("]}");
        out
    }

    pub fn load(path: &Path) -> Result<Store, String> {
        if !path.exists() {
            return Ok(Store::new());
        }
        let text = fs::read_to_string(path).map_err(|error| format!("read: {error}"))?;
        let value = json::parse_relaxed(&text)?;
        let version = value
            .get("version")
            .and_then(Value::as_u64)
            .ok_or_else(|| "corrupt recordings index: no version".to_string())?;
        if version != STORE_VERSION {
            return Err(format!("unsupported recordings index version {version}"));
        }
        let mut store = Store {
            updated_at: value.get("updated_at").and_then(Value::as_u64).unwrap_or(0),
            entries: Vec::new(),
        };
        if let Some(entries) = value.get("recordings").and_then(Value::as_array) {
            for item in entries {
                store.entries.push(parse_entry(item)?);
            }
        }
        Ok(store)
    }

    /// Atomic save: sibling tmp file, sync, rename (the scan store's rule).
    pub fn save(&self, path: &Path) -> std::io::Result<()> {
        if let Some(parent) = path.parent() {
            if !parent.as_os_str().is_empty() {
                let _ = fs::create_dir_all(parent);
            }
        }
        let tmp = path.with_file_name(format!(
            "{}.tmp",
            path.file_name()
                .and_then(|name| name.to_str())
                .unwrap_or("xit-recordings.json")
        ));
        {
            let mut file = fs::File::create(&tmp)?;
            file.write_all(self.to_json(None, DISK_FLOOR_BYTES).as_bytes())?;
            file.sync_all()?;
        }
        match fs::rename(&tmp, path) {
            Ok(()) => Ok(()),
            Err(error) => {
                let _ = fs::remove_file(&tmp);
                Err(error)
            }
        }
    }
}

/// One entry as a standalone JSON object (the POST response, the list body).
pub fn entry_json(entry: &Entry) -> String {
    let mut out = String::with_capacity(512);
    entry_json_into(&mut out, entry);
    out
}

/// Renders milliseconds as JSON seconds with at most three decimals.
fn push_seconds(out: &mut String, millis: u64) {
    let whole = millis / 1000;
    let fraction = millis % 1000;
    out.push_str(&whole.to_string());
    if fraction != 0 {
        let mut text = format!("{fraction:03}");
        while text.ends_with('0') {
            text.pop();
        }
        out.push('.');
        out.push_str(&text);
    }
}

fn entry_json_into(out: &mut String, entry: &Entry) {
    let opt_text = |out: &mut String, value: &Option<String>| match value {
        Some(text) => out.push_str(&crate::scan::quote_public(text)),
        None => out.push_str("null"),
    };
    let opt_number = |out: &mut String, value: Option<u64>| match value {
        Some(number) => out.push_str(&number.to_string()),
        None => out.push_str("null"),
    };
    out.push_str("{\"id\":");
    out.push_str(&crate::scan::quote_public(&entry.id));
    out.push_str(",\"band\":");
    out.push_str(&crate::scan::quote_public(&entry.band));
    out.push_str(",\"freq_hz\":");
    out.push_str(&entry.freq_hz.to_string());
    out.push_str(",\"service_id\":");
    out.push_str(&entry.service_id.to_string());
    out.push_str(",\"event_id\":");
    out.push_str(&entry.event_id.to_string());
    out.push_str(",\"title\":");
    out.push_str(&crate::scan::quote_public(&entry.title));
    out.push_str(",\"service_name\":");
    out.push_str(&crate::scan::quote_public(&entry.service_name));
    out.push_str(",\"start\":");
    out.push_str(&entry.start.to_string());
    out.push_str(",\"end\":");
    out.push_str(&entry.end.to_string());
    out.push_str(",\"state\":");
    out.push_str(&crate::scan::quote_public(entry.state.as_str()));
    out.push_str(",\"reason\":");
    opt_text(out, &entry.reason);
    out.push_str(",\"ts_path\":");
    opt_text(out, &entry.ts_path);
    out.push_str(",\"mp4_path\":");
    opt_text(out, &entry.mp4_path);
    out.push_str(",\"ts_bytes\":");
    out.push_str(&entry.ts_bytes.to_string());
    out.push_str(",\"mp4_bytes\":");
    out.push_str(&entry.mp4_bytes.to_string());
    out.push_str(",\"created_at\":");
    out.push_str(&entry.created_at.to_string());
    out.push_str(",\"started_at\":");
    opt_number(out, entry.started_at);
    out.push_str(",\"finished_at\":");
    opt_number(out, entry.finished_at);
    out.push_str(",\"late\":");
    out.push_str(if entry.late { "true" } else { "false" });
    out.push_str(",\"filter\":");
    opt_text(out, &entry.filter);
    out.push_str(",\"source\":");
    out.push_str(&crate::scan::quote_public(&entry.source));
    out.push_str(",\"verify\":");
    opt_text(out, &entry.verify);
    out.push_str(",\"cm_ranges\":");
    match &entry.cm_ranges {
        Some(ranges) => {
            out.push('[');
            for (index, range) in ranges.iter().enumerate() {
                if index != 0 {
                    out.push(',');
                }
                out.push('[');
                push_seconds(out, range.start_ms);
                out.push(',');
                push_seconds(out, range.end_ms);
                out.push(']');
            }
            out.push(']');
        }
        None => out.push_str("null"),
    }
    out.push_str(",\"cm_cut\":");
    opt_text(out, &entry.cm_cut);
    out.push_str(",\"cm_cut_reason\":");
    opt_text(out, &entry.cm_cut_reason);
    out.push_str(",\"cm_policy\":");
    out.push_str(&crate::scan::quote_public(entry.cm_policy.as_str()));
    out.push_str(",\"cm_analysis\":");
    opt_text(out, &entry.cm_analysis);
    out.push_str(",\"cm_analysis_reason\":");
    opt_text(out, &entry.cm_analysis_reason);
    out.push_str(",\"play_url\":");
    match entry.play_path() {
        Some((kind, _)) => {
            out.push_str(&crate::scan::quote_public(&format!(
                "/recordings/{}.{}",
                entry.id, kind
            )));
        }
        None => out.push_str("null"),
    }
    out.push('}');
}

fn parse_entry(value: &Value) -> Result<Entry, String> {
    let text = |name: &str| -> Result<String, String> {
        value
            .get(name)
            .and_then(Value::as_str)
            .map(str::to_string)
            .ok_or_else(|| format!("corrupt recordings index: no {name}"))
    };
    let number = |name: &str| -> Result<u64, String> {
        value
            .get(name)
            .and_then(Value::as_u64)
            .ok_or_else(|| format!("corrupt recordings index: no {name}"))
    };
    let opt_text = |name: &str| value.get(name).and_then(Value::as_str).map(str::to_string);
    let opt_number = |name: &str| value.get(name).and_then(Value::as_u64);
    let cm_ranges = match value.get("cm_ranges") {
        None | Some(Value::Null) => None,
        Some(Value::Array(items)) => {
            let mut ranges = Vec::with_capacity(items.len());
            for item in items {
                let pair = item
                    .as_array()
                    .ok_or_else(|| "corrupt recordings index: cm_ranges item".to_string())?;
                if pair.len() != 2 {
                    return Err("corrupt recordings index: cm_ranges pair".to_string());
                }
                let start = pair[0]
                    .as_f64()
                    .ok_or_else(|| "corrupt recordings index: cm start".to_string())?;
                let end = pair[1]
                    .as_f64()
                    .ok_or_else(|| "corrupt recordings index: cm end".to_string())?;
                if !(start >= 0.0 && end > start) {
                    return Err("corrupt recordings index: cm range order".to_string());
                }
                ranges.push(CmRange {
                    start_ms: (start * 1000.0).round() as u64,
                    end_ms: (end * 1000.0).round() as u64,
                });
            }
            Some(ranges)
        }
        Some(_) => return Err("corrupt recordings index: cm_ranges".to_string()),
    };
    let state = value
        .get("state")
        .and_then(Value::as_str)
        .and_then(State::from_str)
        .ok_or_else(|| "corrupt recordings index: bad state".to_string())?;
    Ok(Entry {
        id: text("id")?,
        band: text("band")?,
        freq_hz: number("freq_hz")?,
        service_id: number("service_id")? as u16,
        event_id: number("event_id")? as u16,
        title: text("title")?,
        service_name: text("service_name")?,
        start: number("start")?,
        end: number("end")?,
        state,
        reason: opt_text("reason"),
        ts_path: opt_text("ts_path"),
        mp4_path: opt_text("mp4_path"),
        ts_bytes: number("ts_bytes").unwrap_or(0),
        mp4_bytes: number("mp4_bytes").unwrap_or(0),
        created_at: number("created_at")?,
        started_at: opt_number("started_at"),
        finished_at: opt_number("finished_at"),
        late: value
            .get("late")
            .and_then(|late| match late {
                Value::Bool(flag) => Some(*flag),
                _ => None,
            })
            .unwrap_or(false),
        filter: opt_text("filter"),
        source: opt_text("source").unwrap_or_else(|| "capture".to_string()),
        verify: opt_text("verify"),
        cm_ranges,
        cm_cut: opt_text("cm_cut"),
        cm_cut_reason: opt_text("cm_cut_reason"),
        cm_policy: value
            .get("cm_policy")
            .and_then(Value::as_str)
            .and_then(CmPolicy::from_str)
            .unwrap_or_default(),
        cm_analysis: opt_text("cm_analysis"),
        cm_analysis_reason: opt_text("cm_analysis_reason"),
    })
}

/// Why a recorder thread stopped.
#[derive(Clone, Debug, Eq, PartialEq)]
pub enum Outcome {
    /// The window (or the overrun guard) ended normally.
    Completed,
    /// The disk floor was hit; the partial file is kept.
    DiskFull,
    /// The hub run ended underneath us: a viewer stop/tune.
    StreamEnded,
    /// The file could not be written; partial bytes, if any, are kept.
    Failed(String),
}

/// [PIPORT] Where the live TS bytes go. `Local` is the existing behaviour
/// (a file under `--recordings-dir`); `Tcp` streams them to the X390 receiver
/// so nothing is buffered on the Pi's SD card.
#[derive(Clone, Debug, Eq, PartialEq)]
pub enum SinkSpec {
    Local,
    Tcp { host: String, port: u16 },
}

impl SinkSpec {
    /// Parses `local` or `tcp://HOST:PORT`.
    pub fn parse(text: &str) -> Result<Self, String> {
        let text = text.trim();
        if text == "local" {
            return Ok(Self::Local);
        }
        let rest = text.strip_prefix("tcp://").ok_or_else(|| {
            format!("recording sink must be \"local\" or tcp://HOST:PORT (got {text:?})")
        })?;
        let (host, port) = rest
            .rsplit_once(':')
            .ok_or_else(|| format!("recording sink tcp:// needs HOST:PORT (got {text:?})"))?;
        let host = host.trim_start_matches('[').trim_end_matches(']');
        if host.is_empty() || host.contains('/') {
            return Err(format!("recording sink tcp:// needs a host (got {text:?})"));
        }
        let port: u16 = port
            .parse()
            .map_err(|_| format!("recording sink tcp:// port must be 1..=65535 (got {text:?})"))?;
        if port == 0 {
            return Err(format!(
                "recording sink tcp:// port must be 1..=65535 (got {text:?})"
            ));
        }
        Ok(Self::Tcp {
            host: host.to_string(),
            port,
        })
    }

    pub fn is_local(&self) -> bool {
        matches!(self, Self::Local)
    }

    pub fn describe(&self) -> String {
        match self {
            Self::Local => "local".to_string(),
            Self::Tcp { host, port } => format!("tcp://{host}:{port}"),
        }
    }

    /// The `ts_path` the index advertises. A TCP sink names the X390-side file,
    /// because that is where the bytes land (phase 3 syncs the two indexes).
    pub fn locator(&self, id: &str, local_path: &Path) -> String {
        match self {
            Self::Local => local_path.to_string_lossy().into_owned(),
            Self::Tcp { host, port } => format!("tcp://{host}:{port}/{id}.ts"),
        }
    }
}

const SINK_CONNECT_TIMEOUT: Duration = Duration::from_secs(5);
const SINK_WRITE_TIMEOUT: Duration = Duration::from_secs(10);

#[derive(Debug)]
enum SinkKind {
    Local(fs::File),
    Tcp(TcpStream),
}

/// The opened destination for one recorder. A TCP sink is opened before any
/// local file exists, so an unreachable X390 fails the recording instead of
/// silently writing to the Pi.
#[derive(Debug)]
struct Sink {
    kind: SinkKind,
}

impl Sink {
    fn open(spec: &SinkSpec, id: &str, path: &Path) -> Result<Self, String> {
        match spec {
            SinkSpec::Local => fs::File::create(path)
                .map(|file| Self {
                    kind: SinkKind::Local(file),
                })
                .map_err(|error| format!("cannot create {}: {error}", path.display())),
            SinkSpec::Tcp { host, port } => {
                let address = format!("{host}:{port}");
                let mut resolved = (host.as_str(), *port).to_socket_addrs().map_err(|error| {
                    format!("recording sink tcp://{address}: cannot resolve: {error}")
                })?;
                let socket = resolved.next().ok_or_else(|| {
                    format!("recording sink tcp://{address}: no address resolved")
                })?;
                let mut stream = TcpStream::connect_timeout(&socket, SINK_CONNECT_TIMEOUT)
                    .map_err(|error| {
                        format!("recording sink tcp://{address} unreachable: {error}")
                    })?;
                let _ = stream.set_nodelay(true);
                stream
                    .set_write_timeout(Some(SINK_WRITE_TIMEOUT))
                    .map_err(|error| {
                        format!("recording sink tcp://{address}: cannot set timeout: {error}")
                    })?;
                stream
                    .write_all(format!("XIT-TS/1 {id}\n").as_bytes())
                    .map_err(|error| {
                        format!("recording sink tcp://{address}: handshake failed: {error}")
                    })?;
                Ok(Self {
                    kind: SinkKind::Tcp(stream),
                })
            }
        }
    }

    fn write_all(&mut self, data: &[u8]) -> std::io::Result<()> {
        match &mut self.kind {
            SinkKind::Local(file) => file.write_all(data),
            SinkKind::Tcp(stream) => stream.write_all(data),
        }
    }

    fn finish(&mut self) -> std::io::Result<()> {
        match &mut self.kind {
            SinkKind::Local(file) => {
                file.flush()?;
                file.sync_all()
            }
            SinkKind::Tcp(stream) => {
                stream.flush()?;
                match stream.shutdown(Shutdown::Write) {
                    Ok(()) => Ok(()),
                    Err(error) if error.kind() == std::io::ErrorKind::NotConnected => Ok(()),
                    Err(error) => Err(error),
                }
            }
        }
    }
}

/// One live recorder. The actor polls `outcome` and `join`.
pub struct Recorder {
    pub id: String,
    pub path: PathBuf,
    pub token: crate::stream::ClientToken,
    pub stop: Arc<AtomicBool>,
    pub outcome: Arc<Mutex<Option<Outcome>>>,
    pub join: Option<JoinHandle<()>>,
    pub owns_stream: bool,
    pub end: u64,
    pub filter: String,
    /// [PIPORT] The configured destination and the last TS byte count.
    pub sink: SinkSpec,
    pub bytes: Arc<Mutex<u64>>,
}

impl Recorder {
    pub fn finished(&self) -> bool {
        self.join.as_ref().map_or(true, JoinHandle::is_finished)
    }

    pub fn take_outcome(&self) -> Option<Outcome> {
        self.outcome
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .clone()
    }
}

/// Starts the writer thread. It drains its own hub queue, writes whole packets
/// to the configured sink, checks the disk every two seconds (local sink only),
/// stops at `end + OVERRUN_SECS`, and records the last byte count in `bytes`.
#[allow(clippy::too_many_arguments)]
pub fn spawn_recorder(
    id: String,
    hub: Arc<crate::stream::Hub>,
    token: crate::stream::ClientToken,
    sink: SinkSpec,
    path: PathBuf,
    end: u64,
    dir: PathBuf,
    stop: Arc<AtomicBool>,
    outcome: Arc<Mutex<Option<Outcome>>>,
    bytes: Arc<Mutex<u64>>,
) -> JoinHandle<()> {
    let thread_outcome = Arc::clone(&outcome);
    thread::Builder::new()
        .name("xit-record".to_string())
        .spawn(move || {
            let result = write_recording(&hub, token, &sink, &id, &path, end, &dir, &stop, &bytes);
            let _ = hub.unregister(token);
            let _ = thread_outcome.lock().map(|mut slot| *slot = Some(result));
        })
        .unwrap_or_else(|error| {
            let _ = outcome.lock().map(|mut slot| {
                *slot = Some(Outcome::Failed(format!("cannot start the writer: {error}")))
            });
            thread::spawn(|| {})
        })
}

#[allow(clippy::too_many_arguments)]
fn write_recording(
    hub: &crate::stream::Hub,
    token: crate::stream::ClientToken,
    sink_spec: &SinkSpec,
    id: &str,
    path: &Path,
    end: u64,
    dir: &Path,
    stop: &AtomicBool,
    bytes: &Mutex<u64>,
) -> Outcome {
    /* [PIPORT] The sink is opened before any local file exists. A TCP sink
     * therefore fails here, loudly, when the X390 is unreachable; it never
     * falls back to the Pi's SD card. */
    let mut sink = match Sink::open(sink_spec, id, path) {
        Ok(sink) => sink,
        Err(message) => return Outcome::Failed(message),
    };
    let mut buffer = vec![0u8; RECORDER_CHUNK];
    let hard_stop = end.saturating_add(OVERRUN_SECS);
    let mut written: u64 = 0;
    let mut next_disk_check = Instant::now();
    loop {
        if stop.load(Ordering::Relaxed) {
            return finish_recording(&mut sink, bytes, written, Outcome::Completed);
        }
        let now = crate::scan::now_unix();
        /* The window end is the normal stop; end + 120 s is only the overrun
         * guard (a stalled socket or clock jump must not run forever). */
        if now >= end || now >= hard_stop {
            return finish_recording(&mut sink, bytes, written, Outcome::Completed);
        }
        if sink_spec.is_local() && Instant::now() >= next_disk_check {
            next_disk_check = Instant::now() + Duration::from_secs(2);
            if let Some(free) = free_bytes(dir) {
                if free < DISK_FLOOR_BYTES {
                    return finish_recording(&mut sink, bytes, written, Outcome::DiskFull);
                }
            }
        }
        match hub.wait_data_timeout(token, &mut buffer, Duration::from_millis(500)) {
            crate::stream::Wait::Data(count) => {
                if let Err(error) = sink.write_all(&buffer[..count]) {
                    let _ = sink.finish();
                    return Outcome::Failed(format!(
                        "write to the {} recording sink failed: {error}",
                        sink_spec.describe()
                    ));
                }
                written += count as u64;
                let _ = bytes.lock().map(|mut slot| *slot = written);
            }
            crate::stream::Wait::End => {
                let outcome = if stop.load(Ordering::Relaxed) {
                    Outcome::Completed
                } else {
                    Outcome::StreamEnded
                };
                return finish_recording(&mut sink, bytes, written, outcome);
            }
            crate::stream::Wait::Idle => {}
        }
    }
}

/// Flushes the sink and reports a failed final write instead of pretending the
/// recording completed.
fn finish_recording(
    sink: &mut Sink,
    bytes: &Mutex<u64>,
    written: u64,
    outcome: Outcome,
) -> Outcome {
    let _ = bytes.lock().map(|mut slot| *slot = written);
    match sink.finish() {
        Ok(()) => outcome,
        Err(error) => Outcome::Failed(format!("final recording write failed: {error}")),
    }
}

/// [EPG] The recordings index lives beside the guide store (brief: "a
/// recordings index JSON beside the guide store").
pub fn index_path_beside(guide_store: &Path) -> PathBuf {
    guide_store
        .parent()
        .filter(|parent| !parent.as_os_str().is_empty())
        .unwrap_or_else(|| Path::new("."))
        .join("xit-recordings.json")
}

/// Free bytes at `path` (statvfs on Linux). `None` when the platform or the
/// path cannot answer; the caller then allows the action and says so.
pub fn free_bytes(path: &Path) -> Option<u64> {
    #[cfg(target_os = "linux")]
    {
        use std::ffi::CString;

        extern "C" {
            fn statvfs(path: *const c_char, buf: *mut c_void) -> c_int;
        }
        let text = CString::new(path.to_str()?).ok()?;
        /* The first five fields of struct statvfs on 64-bit Linux are all
         * unsigned long: f_bsize, f_frsize, f_blocks, f_bfree, f_bavail.
         * Reading them by offset avoids mirroring six differently-sized
         * trailing fields; the buffer is larger than the struct. */
        let mut raw = [0u64; 32];
        let rc = unsafe { statvfs(text.as_ptr(), raw.as_mut_ptr().cast()) };
        if rc != 0 {
            return None;
        }
        let frsize = if raw[1] != 0 { raw[1] } else { raw[0] };
        Some(raw[4].saturating_mul(frsize))
    }
    #[cfg(not(target_os = "linux"))]
    {
        let _ = path;
        None
    }
}

/// Active disk floor for `sink`: 10 GiB for local TS capture, 64 MiB for TCP
/// sink (which writes zero TS bytes to the local disk).
pub fn disk_floor_bytes(sink: &SinkSpec) -> u64 {
    match sink {
        SinkSpec::Local => DISK_FLOOR_BYTES,
        SinkSpec::Tcp { .. } => TCP_STATE_FLOOR_BYTES,
    }
}

/// True when `free` is known to be below `floor`.
pub fn disk_below_floor_for(free: Option<u64>, floor: u64) -> bool {
    matches!(free, Some(bytes) if bytes < floor)
}

/// True when the reservation/recording must be refused/stopped under `DISK_FLOOR_BYTES`.
pub fn disk_below_floor(free: Option<u64>) -> bool {
    disk_below_floor_for(free, DISK_FLOOR_BYTES)
}

/// Validates a recording id (`[A-Za-z0-9._-]{1,120}`, not `.` or `..`), matching `ts_recv.c`.
pub fn valid_push_id(id: &str) -> bool {
    if id.is_empty() || id.len() > 120 || id == "." || id == ".." {
        return false;
    }
    id.bytes()
        .all(|b| b.is_ascii_alphanumeric() || b == b'.' || b == b'_' || b == b'-')
}

/// Parses `<start>-<service_id_hex4>-<event_id_hex4>` if `id` matches the reservation pattern.
pub fn parse_reservation_id(id: &str) -> Option<(u64, u16, u16)> {
    let mut parts = id.split('-');
    let start_s = parts.next()?;
    let sid_s = parts.next()?;
    let eid_s = parts.next()?;
    if parts.next().is_some()
        || start_s.is_empty()
        || !start_s.bytes().all(|b| b.is_ascii_digit())
        || sid_s.len() != 4
        || eid_s.len() != 4
        || !sid_s
            .bytes()
            .all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
        || !eid_s
            .bytes()
            .all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
    {
        return None;
    }
    let start = start_s.parse::<u64>().ok()?;
    let sid = u16::from_str_radix(sid_s, 16).ok()?;
    let eid = u16::from_str_radix(eid_s, 16).ok()?;
    Some((start, sid, eid))
}

/// Returns true when `path` is a regular file (not a symlink), its mtime is
/// at least `settle_age` old, and `try_lock_shared` succeeds (no ts-recv writer lock).
/// Note: relies on Rust `std::fs::File::try_lock_shared` mapping to `flock(2)`
/// `LOCK_SH|LOCK_NB` on Unix, which a future `std` could change.
pub fn is_ts_settled(path: &Path, settle_age: Duration) -> bool {
    let Ok(meta) = fs::symlink_metadata(path) else {
        return false;
    };
    if !meta.is_file() {
        return false;
    }
    let Ok(modified) = meta.modified() else {
        return false;
    };
    let Ok(age) = std::time::SystemTime::now().duration_since(modified) else {
        return false;
    };
    if age < settle_age {
        return false;
    }
    let Ok(file) = fs::File::open(path) else {
        return false;
    };
    file.try_lock_shared().is_ok()
}

/// Parses `--record-api http://HOST:PORT` (strips trailing `/`).
pub fn parse_record_api(raw: &str) -> Result<String, String> {
    let trimmed = raw.trim().trim_end_matches('/');
    let Some(rest) = trimmed.strip_prefix("http://") else {
        return Err(format!(
            "invalid --record-api `{raw}` (expected http://HOST:PORT)"
        ));
    };
    if rest.is_empty() || rest.contains('/') {
        return Err(format!(
            "invalid --record-api `{raw}` (expected http://HOST:PORT)"
        ));
    }
    let (host, port_str) = rest
        .rsplit_once(':')
        .ok_or_else(|| format!("invalid --record-api `{raw}` (expected http://HOST:PORT)"))?;
    if host.is_empty() || port_str.parse::<u16>().map_or(true, |p| p == 0) {
        return Err(format!(
            "invalid --record-api `{raw}` (expected http://HOST:PORT)"
        ));
    }
    Ok(trimmed.to_string())
}

fn post_push_json(api_base: &str, path: &str, body: &str) -> Result<(), String> {
    let hostport = api_base
        .strip_prefix("http://")
        .ok_or_else(|| "invalid record-api scheme".to_string())?;
    let addrs: Vec<std::net::SocketAddr> = std::net::ToSocketAddrs::to_socket_addrs(hostport)
        .map_err(|e| format!("resolve {hostport}: {e}"))?
        .collect();
    let addr = addrs
        .into_iter()
        .next()
        .ok_or_else(|| format!("no address for {hostport}"))?;
    let mut stream = std::net::TcpStream::connect_timeout(&addr, Duration::from_secs(5))
        .map_err(|e| format!("connect {hostport}: {e}"))?;
    let _ = stream.set_read_timeout(Some(Duration::from_secs(5)));
    let _ = stream.set_write_timeout(Some(Duration::from_secs(5)));
    let req = format!(
        "POST {path} HTTP/1.1\r\nHost: {hostport}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
        body.len()
    );
    stream
        .write_all(req.as_bytes())
        .map_err(|e| format!("write {path}: {e}"))?;
    let mut buf = [0u8; 256];
    let n = std::io::Read::read(&mut stream, &mut buf)
        .map_err(|e| format!("read {path}: {e}"))?;
    let head = String::from_utf8_lossy(&buf[..n]);
    if !head.starts_with("HTTP/1.1 200") && !head.starts_with("HTTP/1.1 201") {
        return Err(format!(
            "{path} returned {}",
            head.lines().next().unwrap_or("empty")
        ));
    }
    Ok(())
}

/// Notifies X390 `xit-server` that a TCP-sink recording has started.
pub fn notify_push_start(api_base: &str, entry: &Entry) -> Result<(), String> {
    let body = format!(
        "{{\"id\":\"{}\",\"band\":\"{}\",\"freq_hz\":{},\"service_id\":{},\"event_id\":{},\"title\":\"{}\",\"service_name\":\"{}\",\"cm_policy\":\"{}\",\"start\":{},\"end\":{}}}",
        crate::state::json_escape(&entry.id),
        crate::state::json_escape(&entry.band),
        entry.freq_hz,
        entry.service_id,
        entry.event_id,
        crate::state::json_escape(&entry.title),
        crate::state::json_escape(&entry.service_name),
        entry.cm_policy.as_str(),
        entry.start,
        entry.end
    );
    post_push_json(api_base, "/api/recordings/push/start", &body)
}

/// Notifies X390 `xit-server` that a TCP-sink recording has finished.
pub fn notify_push_finish(
    api_base: &str,
    id: &str,
    ok: bool,
    ts_bytes: u64,
    reason: Option<&str>,
) -> Result<(), String> {
    let mut body = format!(
        "{{\"id\":\"{}\",\"ok\":{},\"ts_bytes\":{}",
        crate::state::json_escape(id),
        ok,
        ts_bytes
    );
    if let Some(r) = reason {
        body.push_str(&format!(",\"reason\":\"{}\"", crate::state::json_escape(r)));
    }
    body.push('}');
    post_push_json(api_base, "/api/recordings/push/finish", &body)
}

/// Verifies a converted MP4. `ffprobe` is tried first (duration > 0, a video
/// stream, non-trivial size); when the binary cannot start, the structural
/// check (ftyp + moov + size) is the honest fallback and its name is returned.
pub fn verify_mp4(path: &Path, ffprobe: &str) -> Result<String, String> {
    let metadata = fs::metadata(path).map_err(|error| format!("no MP4: {error}"))?;
    if metadata.len() < MIN_MP4_BYTES {
        return Err(format!(
            "MP4 is only {} bytes (floor {MIN_MP4_BYTES})",
            metadata.len()
        ));
    }
    match probe_mp4(path, ffprobe) {
        Ok(_duration) => Ok("ffprobe".to_string()),
        Err(ProbeError::Unavailable) => {
            structural_mp4(path)?;
            Ok("structure".to_string())
        }
        Err(ProbeError::Bad(message)) => Err(message),
    }
}

/// [CMCUT] The tolerance on the cut MP4's duration against the programme time
/// actually left after the detected ranges. It covers one frame of rounding per
/// join plus the container's own first/last-frame accounting on a broadcast
/// recording; it is not a quality measure.
pub const CM_DURATION_TOLERANCE_S: f64 = 2.0;

/// [CMCUT] The stricter verification used before deleting a TS after a cut:
/// `ffprobe` must be available, the MP4 must have ftyp + moov, and its duration
/// must match the expected programme duration within
/// [`CM_DURATION_TOLERANCE_S`]. The structural-only fallback is deliberately
/// not accepted here: it cannot prove that the cut kept the programme.
pub fn verify_cut_mp4(
    path: &Path,
    ffprobe: &str,
    expected_s: f64,
) -> Result<(String, f64), String> {
    let metadata = fs::metadata(path).map_err(|error| format!("no MP4: {error}"))?;
    if metadata.len() < MIN_MP4_BYTES {
        return Err(format!(
            "MP4 is only {} bytes (floor {MIN_MP4_BYTES})",
            metadata.len()
        ));
    }
    structural_mp4(path)?;
    let duration =
        match probe_mp4(path, ffprobe) {
            Ok(duration) => duration,
            Err(ProbeError::Unavailable) => return Err(
                "ffprobe is unavailable; a cut MP4 cannot be duration-checked, so the TS is kept"
                    .to_string(),
            ),
            Err(ProbeError::Bad(message)) => return Err(message),
        };
    let delta = (duration - expected_s).abs();
    if delta > CM_DURATION_TOLERANCE_S {
        return Err(format!(
            "cut MP4 duration {duration:.3} s is {delta:.3} s from the expected {expected_s:.3} s \
             (tolerance {CM_DURATION_TOLERANCE_S:.1} s)"
        ));
    }
    Ok(("ffprobe".to_string(), duration))
}

/// [CONV-RETRY] Verifies an existing MP4 before adopting it in place of a
/// conversion: size >= `MIN_MP4_BYTES`, `ftyp`+`moov` in the first MiB,
/// `ffprobe` available with duration > 0 and a video stream, and duration
/// within `CM_DURATION_TOLERANCE_S` of one of `expected_durations`.
/// Returns `(duration_s, matched_index)` on success.
pub fn verify_adopted_mp4(
    path: &Path,
    ffprobe: &str,
    expected_durations: &[f64],
) -> Result<(f64, usize), String> {
    let metadata = fs::metadata(path).map_err(|error| format!("no MP4: {error}"))?;
    if metadata.len() < MIN_MP4_BYTES {
        return Err(format!(
            "MP4 is only {} bytes (floor {MIN_MP4_BYTES})",
            metadata.len()
        ));
    }
    structural_mp4(path)?;
    let duration = match probe_mp4(path, ffprobe) {
        Ok(duration) => duration,
        Err(ProbeError::Unavailable) => {
            return Err("ffprobe is unavailable; an existing MP4 cannot be verified".to_string())
        }
        Err(ProbeError::Bad(message)) => return Err(message),
    };
    if let Some((idx, _)) = expected_durations
        .iter()
        .enumerate()
        .find(|(_, expected)| (duration - *expected).abs() <= CM_DURATION_TOLERANCE_S)
    {
        Ok((duration, idx))
    } else {
        let expected_list = expected_durations
            .iter()
            .map(|d| format!("{d:.3} s"))
            .collect::<Vec<_>>()
            .join(" or ");
        Err(format!(
            "MP4 duration {duration:.3} s is outside {CM_DURATION_TOLERANCE_S:.1} s of {expected_list}"
        ))
    }
}

/// [CMCUT] The TS duration at conversion time, used to compute the expected
/// cut length. `ffprobe` must be able to read the recording.
pub fn probe_duration(path: &Path, ffprobe: &str) -> Result<f64, String> {
    let output = std::process::Command::new(ffprobe)
        .args([
            "-v",
            "error",
            "-show_entries",
            "format=duration",
            "-of",
            "json",
        ])
        .arg(path)
        .output()
        .map_err(|error| format!("cannot run ffprobe: {error}"))?;
    if !output.status.success() {
        return Err(format!(
            "ffprobe rejected the recording: {}",
            String::from_utf8_lossy(&output.stderr).trim()
        ));
    }
    let value = json::parse(&String::from_utf8_lossy(&output.stdout))
        .map_err(|error| format!("ffprobe output: {error}"))?;
    let duration = value
        .get("format")
        .and_then(|format| format.get("duration"))
        .and_then(Value::as_str)
        .and_then(|text| text.parse::<f64>().ok())
        .filter(|duration| *duration > 0.0)
        .ok_or_else(|| "ffprobe: no positive duration".to_string())?;
    Ok(duration)
}

enum ProbeError {
    Unavailable,
    Bad(String),
}

fn probe_mp4(path: &Path, ffprobe: &str) -> Result<f64, ProbeError> {
    let output = std::process::Command::new(ffprobe)
        .args([
            "-v",
            "error",
            "-probesize",
            "5000000",
            "-analyzeduration",
            "5000000",
            "-print_format",
            "json",
            "-show_format",
            "-show_streams",
        ])
        .arg(path)
        .output();
    let output = match output {
        Ok(output) => output,
        Err(_) => return Err(ProbeError::Unavailable),
    };
    if !output.status.success() {
        return Err(ProbeError::Bad(format!(
            "ffprobe rejected the MP4: {}",
            String::from_utf8_lossy(&output.stderr).trim()
        )));
    }
    let text = String::from_utf8_lossy(&output.stdout);
    let value =
        json::parse(&text).map_err(|error| ProbeError::Bad(format!("ffprobe output: {error}")))?;
    let duration = value
        .get("format")
        .and_then(|format| format.get("duration"))
        .and_then(Value::as_str)
        .and_then(|text| text.parse::<f64>().ok())
        .unwrap_or(0.0);
    if duration <= 0.0 {
        return Err(ProbeError::Bad("ffprobe: no duration".to_string()));
    }
    let streams = value
        .get("streams")
        .and_then(Value::as_array)
        .ok_or_else(|| ProbeError::Bad("ffprobe: no streams".to_string()))?;
    let has_video = streams
        .iter()
        .any(|stream| stream.get("codec_type").and_then(Value::as_str) == Some("video"));
    if !has_video {
        return Err(ProbeError::Bad("ffprobe: no video stream".to_string()));
    }
    Ok(duration)
}

fn structural_mp4(path: &Path) -> Result<(), String> {
    use std::io::Read as _;

    /* A saved programme can be gigabytes: inspect a bounded prefix, never the
     * whole file. A faststart MP4 (the conversion's -movflags) has ftyp and
     * moov at the front; a file that keeps moov at the end has no ffprobe and
     * no structural proof here, which is an honest verification failure. */
    let mut file = fs::File::open(path).map_err(|error| format!("cannot read MP4: {error}"))?;
    let mut bytes = Vec::with_capacity(1024 * 1024);
    let mut prefix = (&mut file).take(1024 * 1024);
    prefix
        .read_to_end(&mut bytes)
        .map_err(|error| format!("cannot read MP4: {error}"))?;
    if bytes.len() < 8 || &bytes[4..8] != b"ftyp" {
        return Err("MP4 has no ftyp box".to_string());
    }
    if !bytes.windows(4).any(|window| window == b"moov") {
        return Err("MP4 has no moov box in its first MiB".to_string());
    }
    Ok(())
}

/// The output arguments for the VAAPI conversion. The prefix names the encoder
/// command (default `ffmpeg ...`); these arguments follow it.
///
/// [CMCUT] The bench VAAPI stack (iHD on `/dev/dri/card0`) exposes CQP only:
/// `-b:v 12M` fails with "Driver does not support any RC mode compatible with
/// selected options (supported modes: CQP)". The recording path therefore uses
/// `-qp 24`, the same rate-control mode as the working HLS chain (`-qp 22`).
/// 24 is chosen for 1080i MPEG-2 broadcast: QP 22 is a live-latency setting,
/// 24 spends fewer bits on the noise-heavy tuner picture while staying well
/// inside the visible-blocking range for this source. See the report.
pub const VAAPI_QP: &str = "24";

pub fn conversion_args(ts: &Path, mp4: &Path) -> Vec<std::ffi::OsString> {
    let mut args: Vec<std::ffi::OsString> = Vec::new();
    for word in ["-y", "-i"] {
        args.push(word.into());
    }
    args.push(ts.as_os_str().to_os_string());
    for word in [
        "-map",
        "0:v:0",
        "-map",
        "0:a:0?",
        "-vf",
        "format=nv12,hwupload",
        "-c:v",
        "h264_vaapi",
        "-qp",
        VAAPI_QP,
        "-c:a",
        "aac",
        "-b:a",
        "192k",
        "-movflags",
        "+faststart",
    ] {
        args.push(word.into());
    }
    args.push(mp4.as_os_str().to_os_string());
    args
}

/// [CMCUT] The conversion arguments for a cut: each programme segment is
/// trimmed, audio and video are concatenated in one filter graph (one encode
/// generation, CMDET1's join method), and the result uses exactly the same
/// VAAPI/AAC settings as the full conversion.
pub fn conversion_args_cut(
    ts: &Path,
    mp4: &Path,
    segments: &[(f64, f64)],
) -> Vec<std::ffi::OsString> {
    let mut filter = String::new();
    for (index, (start, end)) in segments.iter().enumerate() {
        filter.push_str(&format!(
            "[0:v]trim=start={start:.3}:end={end:.3},setpts=PTS-STARTPTS[v{index}];\
             [0:a]atrim=start={start:.3}:end={end:.3},asetpts=PTS-STARTPTS[a{index}];"
        ));
    }
    for index in 0..segments.len() {
        filter.push_str(&format!("[v{index}][a{index}]"));
    }
    filter.push_str(&format!(
        "concat=n={}:v=1:a=1[vcat][acat];[vcat]format=nv12,hwupload[vout]",
        segments.len()
    ));
    let mut args: Vec<std::ffi::OsString> = Vec::new();
    for word in ["-y", "-i"] {
        args.push(word.into());
    }
    args.push(ts.as_os_str().to_os_string());
    for word in [
        "-filter_complex",
        filter.as_str(),
        "-map",
        "[vout]",
        "-map",
        "[acat]",
        "-c:v",
        "h264_vaapi",
        "-qp",
        VAAPI_QP,
        "-c:a",
        "aac",
        "-b:a",
        "192k",
        "-movflags",
        "+faststart",
    ] {
        args.push(word.into());
    }
    args.push(mp4.as_os_str().to_os_string());
    args
}

/// The sibling `ffprobe` of an encoder path when the command is an absolute
/// path; otherwise plain `ffprobe` from PATH.
pub fn ffprobe_for(command: &str) -> String {
    let first = command.split_whitespace().next().unwrap_or("ffmpeg");
    let path = Path::new(first);
    if path.is_absolute() {
        if let Some(parent) = path.parent() {
            let candidate = parent.join("ffprobe");
            if candidate.is_file() {
                return candidate.to_string_lossy().into_owned();
            }
        }
    }
    "ffprobe".to_string()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn guide_event(start: u64, duration: u64) -> guide::Event {
        guide::Event {
            band: "isdb-t".to_string(),
            freq_hz: 473_142_000,
            onid: 4,
            tsid: 32740,
            service_id: 0x0400,
            event_id: 7,
            start,
            duration,
            version: 0,
            table_id: 0,
            title: "Programme".to_string(),
            desc: String::new(),
            desc_long: String::new(),
            genre: None,
        }
    }

    #[test]
    fn a_reservation_refuses_an_ended_event_and_a_duplicate() {
        let mut store = Store::new();
        let now = 1_800_000_000;
        assert_eq!(
            store
                .reserve(&guide_event(now - 600, 60), "S", CmPolicy::Cut, now)
                .unwrap_err(),
            "event_ended"
        );
        store
            .reserve(&guide_event(now + 60, 600), "S", CmPolicy::Cut, now)
            .unwrap();
        assert_eq!(
            store
                .reserve(&guide_event(now + 60, 600), "S", CmPolicy::Cut, now)
                .unwrap_err(),
            "already_reserved"
        );
        assert_eq!(store.entries.len(), 1);
    }

    #[test]
    fn due_and_missed_follow_the_window() {
        let mut store = Store::new();
        let now = 1_800_000_000;
        store
            .reserve(&guide_event(now + 10, 60), "S", CmPolicy::Cut, now)
            .unwrap();
        let id = store
            .reserve(&guide_event(now + 100, 60), "S", CmPolicy::Cut, now)
            .unwrap()
            .id;
        /* A reservation made while the event was in the future, whose window
         * has since passed (the actor was busy): the store marks it missed. */
        if let Some(entry) = store.find_mut(&id) {
            entry.start = now - 100;
            entry.end = now - 40;
        }
        assert!(store.due(now).is_empty());
        assert!(store.due(now + 20).len() == 1);
        store.mark_ended_reservations(now);
        assert_eq!(store.entries[1].state, State::Missed);
    }

    #[test]
    fn boot_recovery_marks_dead_states_and_returns_live_windows_late() {
        let mut store = Store::new();
        let now = 1_800_000_000;
        store
            .reserve(&guide_event(now + 1000, 600), "S", CmPolicy::Cut, now)
            .unwrap();
        store
            .reserve(&guide_event(now + 2000, 600), "S", CmPolicy::Cut, now)
            .unwrap();
        store
            .reserve(&guide_event(now + 3000, 600), "S", CmPolicy::Cut, now)
            .unwrap();
        store.transition(&store.entries[0].id.clone(), State::Recording, None, now);
        store.entries[0].cm_analysis = Some("running".to_string());
        store.transition(&store.entries[1].id.clone(), State::Converting, None, now);
        if let Some(entry) = store.find_mut(&store.entries[2].id.clone()) {
            entry.start = now - 7200;
            entry.end = now - 7140;
        }
        let late = store.recover(now);
        assert!(late.is_empty());
        assert_eq!(store.entries[0].state, State::Interrupted);
        assert_eq!(store.entries[0].cm_analysis.as_deref(), Some("failed"));
        assert_eq!(store.entries[1].state, State::ConversionFailed);
        assert_eq!(store.entries[2].state, State::Missed);
        assert!(store.entries[1].ts_path.is_none()); // kept, not deleted here

        let mut store = Store::new();
        let id = store
            .reserve(&guide_event(now + 100, 3600), "S", CmPolicy::Cut, now)
            .unwrap()
            .id;
        if let Some(entry) = store.find_mut(&id) {
            entry.start = now - 100;
            entry.end = now + 3500;
        }
        let late = store.recover(now);
        assert_eq!(late.len(), 1);
        assert!(store.entries[0].late);
        assert_eq!(store.entries[0].state, State::Reserved);
    }

    #[test]
    fn the_playable_locator_prefers_the_verified_mp4() {
        let mut store = Store::new();
        let now = 1_800_000_000;
        let id = store
            .reserve(&guide_event(now + 60, 600), "S", CmPolicy::Cut, now)
            .unwrap()
            .id;
        {
            let entry = store.find_mut(&id).unwrap();
            entry.ts_path = Some("/r/a.ts".to_string());
            entry.mp4_path = Some("/r/a.mp4".to_string());
        }
        let entry = store.find(&id).unwrap();
        assert_eq!(entry.play_path(), Some(("ts", "/r/a.ts")));
        store.transition(&id, State::Ready, None, now);
        let entry = store.find(&id).unwrap();
        assert_eq!(entry.play_path(), Some(("mp4", "/r/a.mp4")));
    }

    #[test]
    fn the_index_round_trips_and_the_disk_guard_is_a_comparison() {
        let path = std::env::temp_dir().join(format!(
            "xit-recordings-test-{}-{}.json",
            std::process::id(),
            crate::scan::now_unix()
        ));
        let mut store = Store::new();
        let now = 1_800_000_000;
        store
            .reserve(&guide_event(now + 60, 600), "S", CmPolicy::Cut, now)
            .unwrap();
        store.save(&path).unwrap();
        let loaded = Store::load(&path).unwrap();
        let _ = fs::remove_file(&path);
        assert_eq!(loaded.entries.len(), 1);
        assert_eq!(loaded.entries[0].state, State::Reserved);
        assert!(disk_below_floor(Some(DISK_FLOOR_BYTES - 1)));
        assert!(!disk_below_floor(Some(DISK_FLOOR_BYTES)));
        assert!(!disk_below_floor(None));
        assert_eq!(disk_floor_bytes(&SinkSpec::Local), DISK_FLOOR_BYTES);
        assert_eq!(
            disk_floor_bytes(&SinkSpec::Tcp {
                host: "127.0.0.1".to_string(),
                port: 9100
            }),
            TCP_STATE_FLOOR_BYTES
        );
        assert!(disk_below_floor_for(
            Some(TCP_STATE_FLOOR_BYTES - 1),
            TCP_STATE_FLOOR_BYTES
        ));
        assert!(!disk_below_floor_for(
            Some(TCP_STATE_FLOOR_BYTES),
            TCP_STATE_FLOOR_BYTES
        ));
        assert!(!disk_below_floor_for(None, TCP_STATE_FLOOR_BYTES));
    }

    /// [CMINC] Old index entries predate `cm_policy`; loading one must mean
    /// today's behaviour (cut), never an implicit keep.
    #[test]
    fn legacy_index_entries_load_as_cut() {
        let path = std::env::temp_dir().join(format!(
            "xit-recordings-legacy-{}-{}.json",
            std::process::id(),
            crate::scan::now_unix()
        ));
        let mut store = Store::new();
        let now = 1_800_000_000;
        let id = store
            .reserve(&guide_event(now + 60, 600), "S", CmPolicy::Keep, now)
            .unwrap()
            .id;
        store.save(&path).unwrap();
        /* Rewrite the file the way a pre-CMINC index would have written it:
         * no cm_policy, no incremental analysis fields. */
        let text = fs::read_to_string(&path).unwrap();
        let legacy = text
            .replace(",\"cm_policy\":\"keep\"", "")
            .replace(",\"cm_analysis\":null", "")
            .replace(",\"cm_analysis_reason\":null", "");
        assert!(!legacy.contains("cm_policy"), "{legacy}");
        fs::write(&path, legacy).unwrap();
        let loaded = Store::load(&path).unwrap();
        let _ = fs::remove_file(&path);
        let entry = loaded.find(&id).unwrap();
        assert_eq!(entry.cm_policy, CmPolicy::Cut);
        assert_eq!(entry.cm_analysis, None);
    }

    /// [CMINC] The per-recording choice survives the index round trip.
    #[test]
    fn cm_policy_round_trips_in_the_index() {
        let path = std::env::temp_dir().join(format!(
            "xit-recordings-policy-{}-{}.json",
            std::process::id(),
            crate::scan::now_unix()
        ));
        let mut store = Store::new();
        let now = 1_800_000_000;
        let keep = store
            .reserve(&guide_event(now + 60, 600), "S", CmPolicy::Keep, now)
            .unwrap()
            .id;
        let cut = store
            .reserve(&guide_event(now + 700, 600), "S", CmPolicy::Cut, now)
            .unwrap()
            .id;
        store.save(&path).unwrap();
        let text = fs::read_to_string(&path).unwrap();
        let loaded = Store::load(&path).unwrap();
        let _ = fs::remove_file(&path);
        assert!(text.contains("\"cm_policy\":\"keep\""), "{text}");
        assert!(text.contains("\"cm_policy\":\"cut\""), "{text}");
        assert_eq!(loaded.find(&keep).unwrap().cm_policy, CmPolicy::Keep);
        assert_eq!(loaded.find(&cut).unwrap().cm_policy, CmPolicy::Cut);
    }

    #[test]
    fn a_pushed_file_is_an_ordinary_ready_entry() {
        let mut store = Store::new();
        let now = 1_800_000_000;
        store
            .register_pushed(
                "edge-1",
                "Edge programme",
                "Edge service",
                None,
                Some("/recordings/edge-1.mp4"),
                now - 600,
                now,
                now,
            )
            .unwrap();
        let entry = store.find("edge-1").unwrap();
        assert_eq!(entry.state, State::Ready);
        assert_eq!(entry.source, "push");
        assert_eq!(entry.play_path(), Some(("mp4", "/recordings/edge-1.mp4")));
    }

    #[test]
    fn the_conversion_arguments_are_h264_vaapi_cqp_plus_aac() {
        let args = conversion_args(Path::new("/r/a.ts"), Path::new("/r/a.mp4"));
        let text: Vec<String> = args
            .iter()
            .map(|arg| arg.to_string_lossy().into_owned())
            .collect();
        assert_eq!(text[0], "-y");
        assert_eq!(text[1], "-i");
        assert_eq!(text[2], "/r/a.ts");
        assert!(text.iter().any(|arg| arg == "h264_vaapi"));
        assert!(text.iter().any(|arg| arg == "aac"));
        /* The bench driver is CQP-only: -b:v 12M was the live failure. */
        assert!(text.iter().any(|arg| arg == "-qp"));
        assert_eq!(
            text[text.iter().position(|arg| arg == "-qp").unwrap() + 1],
            "24"
        );
        assert!(!text.iter().any(|arg| arg == "-b:v"));
        assert_eq!(text.last().unwrap(), "/r/a.mp4");
    }

    #[test]
    fn the_cut_arguments_trim_programme_segments_and_concat() {
        let segments = [(0.0, 456.917), (520.0, 561.186)];
        let args = conversion_args_cut(Path::new("/r/a.ts"), Path::new("/r/a.mp4"), &segments);
        let text: Vec<String> = args
            .iter()
            .map(|arg| arg.to_string_lossy().into_owned())
            .collect();
        let filter = &text[text
            .iter()
            .position(|arg| arg == "-filter_complex")
            .unwrap()
            + 1];
        assert!(filter.contains("trim=start=0.000:end=456.917"));
        assert!(filter.contains("trim=start=520.000:end=561.186"));
        assert!(filter.contains("concat=n=2:v=1:a=1"));
        assert!(text.iter().any(|arg| arg == "[vout]"));
        assert!(text.iter().any(|arg| arg == "h264_vaapi"));
        assert!(text.iter().any(|arg| arg == "-qp"));
        assert!(!text.iter().any(|arg| arg == "-b:v"));
    }

    #[test]
    fn cm_ranges_round_trip_in_seconds_through_the_index() {
        let path = std::env::temp_dir().join(format!(
            "xit-recordings-cm-test-{}-{}.json",
            std::process::id(),
            crate::scan::now_unix()
        ));
        let mut store = Store::new();
        let now = 1_800_000_000;
        let id = store
            .reserve(&guide_event(now + 60, 600), "S", CmPolicy::Cut, now)
            .unwrap()
            .id;
        store.find_mut(&id).unwrap().cm_ranges = Some(vec![
            CmRange {
                start_ms: 456_917,
                end_ms: 561_186,
            },
            CmRange {
                start_ms: 1_000,
                end_ms: 2_500,
            },
        ]);
        store.find_mut(&id).unwrap().cm_cut = Some("applied".to_string());
        store.save(&path).unwrap();
        let text = fs::read_to_string(&path).unwrap();
        let loaded = Store::load(&path).unwrap();
        let _ = fs::remove_file(&path);
        assert!(
            text.contains("\"cm_ranges\":[[456.917,561.186],[1,2.5]]"),
            "{text}"
        );
        let entry = loaded.find(&id).unwrap();
        assert_eq!(entry.cm_ranges.as_ref().unwrap()[0].start_ms, 456_917);
        assert_eq!(entry.cm_cut.as_deref(), Some("applied"));
    }

    #[test]
    fn the_index_lives_beside_the_guide_store() {
        assert_eq!(
            index_path_beside(Path::new("/srv/xit/xit-guide.json")),
            PathBuf::from("/srv/xit/xit-recordings.json")
        );
        assert_eq!(
            index_path_beside(Path::new("xit-guide.json")),
            PathBuf::from("./xit-recordings.json")
        );
    }

    #[test]
    fn the_structural_mp4_check_accepts_ftyp_and_moov() {
        let path = std::env::temp_dir().join(format!(
            "xit-mp4-test-{}-{}.mp4",
            std::process::id(),
            crate::scan::now_unix()
        ));
        let mut bytes = vec![0u8; MIN_MP4_BYTES as usize];
        bytes[4..8].copy_from_slice(b"ftyp");
        bytes[64..68].copy_from_slice(b"moov");
        fs::write(&path, &bytes).unwrap();
        let verified = verify_mp4(&path, "definitely-not-ffprobe-xyz");
        let _ = fs::remove_file(&path);
        assert_eq!(verified.unwrap(), "structure");
    }

    fn sink_temp_dir(label: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!(
            "xit-sink-{label}-{}-{}",
            std::process::id(),
            crate::scan::now_unix()
        ));
        fs::create_dir_all(&dir).unwrap();
        dir
    }

    #[test]
    fn the_recording_sink_spec_is_local_or_tcp_only() {
        assert_eq!(SinkSpec::parse("local").unwrap(), SinkSpec::Local);
        assert_eq!(
            SinkSpec::parse("tcp://192.0.2.10:9100").unwrap(),
            SinkSpec::Tcp {
                host: "192.0.2.10".to_string(),
                port: 9100
            }
        );
        assert_eq!(
            SinkSpec::parse("tcp://[::1]:9100").unwrap(),
            SinkSpec::Tcp {
                host: "::1".to_string(),
                port: 9100
            }
        );
        assert!(SinkSpec::parse("").is_err());
        assert!(SinkSpec::parse("tcp://host").is_err());
        assert!(SinkSpec::parse("tcp://:9100").is_err());
        assert!(SinkSpec::parse("tcp://host:0").is_err());
        assert!(SinkSpec::parse("udp://host:9100").is_err());
        assert_eq!(
            SinkSpec::Tcp {
                host: "x390.lan".to_string(),
                port: 9100
            }
            .locator("42-0400-0001", Path::new("/ignored")),
            "tcp://x390.lan:9100/42-0400-0001.ts"
        );
    }

    #[test]
    fn a_local_sink_writes_the_recording_file_byte_for_byte() {
        let dir = sink_temp_dir("local");
        let path = dir.join("id.ts");
        let payload: Vec<u8> = (0..=255u8).cycle().take(188 * 4).collect();
        let mut sink = Sink::open(&SinkSpec::Local, "id", &path).unwrap();
        sink.write_all(&payload).unwrap();
        sink.finish().unwrap();
        assert_eq!(fs::read(&path).unwrap(), payload);
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_tcp_sink_sends_the_handshake_then_the_raw_ts() {
        use std::io::Read as _;
        use std::net::TcpListener;

        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let address = listener.local_addr().unwrap();
        let payload: Vec<u8> = (0..=255u8).cycle().take(188 * 3).collect();
        let expected = payload.clone();
        let peer = thread::spawn(move || {
            let (mut stream, _) = listener.accept().unwrap();
            let mut handshake = Vec::new();
            loop {
                let mut byte = [0u8; 1];
                stream.read_exact(&mut byte).unwrap();
                handshake.push(byte[0]);
                if byte[0] == b'\n' {
                    break;
                }
            }
            let mut body = Vec::new();
            stream.read_to_end(&mut body).unwrap();
            (handshake, body)
        });
        let spec = SinkSpec::Tcp {
            host: "127.0.0.1".to_string(),
            port: address.port(),
        };
        let mut sink = Sink::open(&spec, "1700000000-0400-0007", Path::new("/unused")).unwrap();
        sink.write_all(&payload).unwrap();
        sink.finish().unwrap();
        let (handshake, body) = peer.join().unwrap();
        assert_eq!(handshake, b"XIT-TS/1 1700000000-0400-0007\n");
        assert_eq!(body, expected);
    }

    #[test]
    fn an_unreachable_tcp_sink_fails_before_any_local_file_exists() {
        use std::net::TcpListener;

        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        drop(listener);
        let dir = sink_temp_dir("dead");
        let path = dir.join("never.ts");
        let spec = SinkSpec::Tcp {
            host: "127.0.0.1".to_string(),
            port,
        };
        let error = Sink::open(&spec, "id", &path).unwrap_err();
        assert!(error.contains("unreachable"), "{error}");
        assert!(!path.exists());
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn recover_with_preserve_push_keeps_push_recording_and_interrupts_capture() {
        let now = 1_700_000_500;
        let mut store = Store::new();
        let cap_ev = guide_event(now - 60, 600);
        let cap_id = store.reserve(&cap_ev, "S", CmPolicy::Cut, now - 120).unwrap().id;
        store.transition(&cap_id, State::Recording, None, now - 60);

        let ts_path = std::env::temp_dir().join(format!("push-live-1-{}.ts", std::process::id()));
        let ts_path = ts_path.to_str().unwrap();
        let (push_entry, _) = store
            .register_push_start(
                "push-live-1",
                "isdb-t",
                515_142_000,
                23608,
                1,
                "Live Push",
                "MX1",
                CmPolicy::Cut,
                &ts_path,
                now - 60,
                now + 540,
                now - 60,
            )
            .unwrap();
        assert_eq!(push_entry.state, State::Recording);
        store.find_mut("push-live-1").unwrap().cm_analysis = Some("running".to_string());

        // With preserve_push = true (--ingest-sweep on): push stays Recording, cm_analysis -> failed; capture -> Interrupted.
        let mut on_store = store.clone();
        on_store.recover_with_options(now, true);
        let p = on_store.find("push-live-1").unwrap();
        assert_eq!(p.state, State::Recording);
        assert_eq!(p.cm_analysis.as_deref(), Some("failed"));
        let c = on_store.find(&cap_id).unwrap();
        assert_eq!(c.state, State::Interrupted);

        // With preserve_push = false (--ingest-sweep off): both become Interrupted.
        let mut off_store = store;
        off_store.recover_with_options(now, false);
        assert_eq!(off_store.find("push-live-1").unwrap().state, State::Interrupted);
        assert_eq!(off_store.find(&cap_id).unwrap().state, State::Interrupted);
    }

    #[test]
    fn requeue_conversion_checks_all_states_and_preserves_locators() {
        let now = 1_700_001_000;
        let mut store = Store::new();
        let make_entry = |id: &str, state: State| Entry {
            id: id.to_string(),
            band: "isdb-t".to_string(),
            freq_hz: 527_142_000,
            service_id: 1048,
            event_id: 101,
            title: id.to_string(),
            service_name: "MX1".to_string(),
            start: now - 1000,
            end: now - 100,
            state,
            reason: Some("old reason".to_string()),
            ts_path: Some(format!("/tmp/{id}.ts")),
            mp4_path: Some(format!("/tmp/{id}.mp4")),
            ts_bytes: 1234,
            mp4_bytes: 0,
            created_at: now - 2000,
            started_at: Some(now - 1000),
            finished_at: Some(now - 100),
            late: false,
            filter: None,
            source: "push".to_string(),
            verify: None,
            cm_ranges: Some(vec![CmRange { start_ms: 10_000, end_ms: 20_000 }]),
            cm_cut: None,
            cm_cut_reason: None,
            cm_policy: CmPolicy::Cut,
            cm_analysis: Some("done".to_string()),
            cm_analysis_reason: None,
        };
        let states = [
            ("e-ready", State::Ready, Err((409, "already_ready"))),
            ("e-rec", State::Recording, Err((409, "recording_active"))),
            ("e-conv", State::Converting, Err((409, "conversion_active"))),
            ("e-queued", State::Recorded, Err((409, "already_queued"))),
            ("e-res", State::Reserved, Err((409, "not_retryable"))),
            ("e-conf", State::Conflict, Err((409, "not_retryable"))),
            ("e-miss", State::Missed, Err((409, "not_retryable"))),
            ("e-full", State::DiskFull, Err((409, "not_retryable"))),
            ("e-fail", State::ConversionFailed, Ok(())),
            ("e-intr", State::Interrupted, Ok(())),
        ];
        for (id, st, _) in &states {
            store.entries.push(make_entry(id, *st));
        }
        let initial_len = store.entries.len();

        assert_eq!(
            store.requeue_conversion("no-such-id", None, now).map_err(|(s, c, _)| (s, c)),
            Err((404, "not_found"))
        );

        for (id, _, expected) in &states {
            let res = store.requeue_conversion(id, None, now).map(|_| ()).map_err(|(s, c, _)| (s, c));
            assert_eq!(res, *expected, "state check for {id}");
        }
        assert_eq!(store.entries.len(), initial_len);

        // Check e-fail fields and second call -> already_queued.
        let e_fail = store.find("e-fail").unwrap();
        assert_eq!(e_fail.state, State::Recorded);
        assert_eq!(e_fail.reason, None);
        assert_eq!(e_fail.finished_at, Some(now));
        assert_eq!(e_fail.cm_policy, CmPolicy::Cut);
        assert_eq!(e_fail.ts_path.as_deref(), Some("/tmp/e-fail.ts"));
        assert_eq!(e_fail.mp4_path.as_deref(), Some("/tmp/e-fail.mp4"));
        assert!(e_fail.cm_ranges.is_some());
        assert_eq!(e_fail.cm_analysis.as_deref(), Some("done"));

        assert_eq!(
            store.requeue_conversion("e-fail", None, now + 1).map_err(|(s, c, _)| (s, c)),
            Err((409, "already_queued"))
        );

        // Policy override on e-intr -> keep.
        let mut store2 = Store::new();
        store2.entries.push(make_entry("e-intr2", State::Interrupted));
        let updated = store2.requeue_conversion("e-intr2", Some(CmPolicy::Keep), now + 5).unwrap();
        assert_eq!(updated.cm_policy, CmPolicy::Keep);
        assert_eq!(updated.state, State::Recorded);
        assert_eq!(updated.finished_at, Some(now + 5));
        assert_eq!(updated.reason, None);
    }

    #[test]
    fn verify_adopted_mp4_covers_full_cut_mismatch_bad_and_unavailable() {
        let dir = std::env::temp_dir().join(format!("xit-adopt-unit-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();

        let good_mp4 = dir.join("good.mp4");
        let mut bytes = vec![0u8; MIN_MP4_BYTES as usize + 1024];
        bytes[4..8].copy_from_slice(b"ftyp");
        bytes[64..68].copy_from_slice(b"moov");
        fs::write(&good_mp4, &bytes).unwrap();

        let no_moov = dir.join("no-moov.mp4");
        let mut bad_bytes = vec![0u8; MIN_MP4_BYTES as usize + 1024];
        bad_bytes[4..8].copy_from_slice(b"ftyp");
        fs::write(&no_moov, &bad_bytes).unwrap();

        let probe_ok = dir.join("ffprobe-ok.sh");
        fs::write(
            &probe_ok,
            "#!/bin/sh\necho '{\"format\":{\"duration\":\"20.0\"},\"streams\":[{\"codec_type\":\"video\"}]}'\n",
        )
        .unwrap();
        let probe_fail = dir.join("ffprobe-fail.sh");
        fs::write(&probe_fail, "#!/bin/sh\necho 'invalid moov' >&2\nexit 1\n").unwrap();
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt as _;
            fs::set_permissions(&probe_ok, fs::Permissions::from_mode(0o755)).unwrap();
            fs::set_permissions(&probe_fail, fs::Permissions::from_mode(0o755)).unwrap();
        }

        // 1. Full-duration match
        let res_full = verify_adopted_mp4(&good_mp4, probe_ok.to_str().unwrap(), &[20.5]).unwrap();
        assert_eq!(res_full.1, 0);

        // 2. Cut-length match (index 1)
        let res_cut = verify_adopted_mp4(&good_mp4, probe_ok.to_str().unwrap(), &[35.0, 19.5]).unwrap();
        assert_eq!(res_cut.1, 1);

        // 3. Duration mismatch
        let err_mismatch = verify_adopted_mp4(&good_mp4, probe_ok.to_str().unwrap(), &[99.0]).unwrap_err();
        assert!(err_mismatch.contains("outside"), "{err_mismatch}");

        // 4. No moov / ffprobe rejects
        assert!(verify_adopted_mp4(&no_moov, probe_ok.to_str().unwrap(), &[20.0]).is_err());
        assert!(verify_adopted_mp4(&good_mp4, probe_fail.to_str().unwrap(), &[20.0]).is_err());

        // 5. ffprobe unavailable
        let err_unavail = verify_adopted_mp4(&good_mp4, "/nonexistent/ffprobe-missing", &[20.0]).unwrap_err();
        assert!(err_unavail.contains("unavailable"), "{err_unavail}");

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn has_reservation_within_respects_lead_window_and_state() {
        let mut store = Store::new();
        let make = |id: &str, start: u64, end: u64, state: State| Entry {
            id: id.to_string(),
            band: "terrestrial".to_string(),
            freq_hz: 527_142_857,
            service_id: 1024,
            service_name: "NHK".to_string(),
            event_id: 1,
            title: "News".to_string(),
            start,
            end,
            state,
            reason: None,
            ts_path: None,
            mp4_path: None,
            ts_bytes: 0,
            mp4_bytes: 0,
            created_at: 1000,
            started_at: None,
            finished_at: None,
            late: false,
            filter: None,
            source: "capture".to_string(),
            verify: None,
            cm_ranges: None,
            cm_cut: None,
            cm_cut_reason: None,
            cm_policy: CmPolicy::Keep,
            cm_analysis: None,
            cm_analysis_reason: None,
        };
        // Reserved outside 900s lead window at now=1000 (starts at 1901).
        store.entries.push(make("far", 1901, 2500, State::Reserved));
        assert!(!store.has_reservation_within(1000, 900));

        // Terminal states inside lead window do not block cadence.
        store.entries.push(make("done", 1200, 1800, State::Ready));
        store.entries.push(make("missed", 1200, 1800, State::Missed));
        assert!(!store.has_reservation_within(1000, 900));

        // Reserved at exact boundary (1000 + 900 = 1900) blocks.
        store.entries.push(make("edge", 1900, 2200, State::Reserved));
        assert!(store.has_reservation_within(1000, 900));
    }
}
