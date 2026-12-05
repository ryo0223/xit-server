//! The three-target scan store, its async job state and its JSON (FIX5).
//!
//! # Targets
//!
//! Terrestrial (ISDB-T channels 13..52), BS (the 12 BS transponders) and CS110
//! (the 12 CS transponders). BS and CS share the ISDB-S tuning path but are
//! walked and stored as separate sets. `Target::ALL` is the fixed UI order.
//!
//! # Persistence (Amendment 3)
//!
//! The store is a JSON file (`--scan-store`, default `./xit-scan-results.json`)
//! with one section per target, the same shape as the runner's `--scan-out`
//! document plus `scanned_at` / `listings_refreshed_at` (Unix seconds). It is
//! written atomically (tmp + rename) after each completed target, so an
//! interrupted `target=all` keeps the targets that already finished. A fresh
//! scan of a target replaces only that target's section; a refresh keeps the
//! stored frequency set and only updates names/titles. A corrupt file is a log
//! line and an empty store, never a startup failure.
//!
//! # Rows and services (Amendment 2)
//!
//! A row is one plan entry: the lock/AGC/acquire facts plus the `services[]`
//! the capture parsed (service_id, service_name, provider_name, now_title).
//! A locked row with no parseable tables keeps an empty list, which is not an
//! error. Satellite rows carry their plan tag and band ("bs"/"isdb-s"), the
//! transponder label ("BS-01"), the 24-bit wire field and, when the stream's
//! PAT/SDT named it, the TSID.
//!
//! # Job state
//!
//! `queued -> running -> done | error`. A refresh is `queued` while a stream is
//! actively consumed (Amendment 6's tuner-contention rule); the actor moves it
//! to `running` when the tuner is free. A scan never queues behind a stream: it
//! stops it first (the FIX4 sequencing).

use crate::json::{self, Value};
use std::collections::HashMap;
use std::fs;
use std::io::Write as _;
use std::path::Path;
use std::time::{SystemTime, UNIX_EPOCH};

/// The store document version.
pub const STORE_VERSION: u64 = 1;

/// The fixed target order (terrestrial -> BS -> CS) used by scan-all, the
/// background refresh order and the UI tabs.
pub const TARGETS: [Target; 3] = [Target::Terrestrial, Target::Bs, Target::Cs];

/// The freshness window of Amendment 6: an access-triggered refresh runs only
/// for a target whose listings are older than this.
pub const FRESHNESS_WINDOW_SECS: u64 = 30 * 60;

/// Unix seconds, or 0 if the clock is before the epoch.
pub fn now_unix() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|duration| duration.as_secs())
        .unwrap_or(0)
}

/// One scan target.
#[derive(Clone, Copy, Debug, Eq, PartialEq, Ord, PartialOrd, Hash)]
pub enum Target {
    Terrestrial,
    Bs,
    Cs,
}

impl Target {
    /// The API/JSON spelling.
    pub fn as_str(self) -> &'static str {
        match self {
            Target::Terrestrial => "terrestrial",
            Target::Bs => "bs",
            Target::Cs => "cs",
        }
    }

    /// The ISDB band a tune of this target uses.
    pub fn band(self) -> &'static str {
        match self {
            Target::Terrestrial => "isdb-t",
            Target::Bs | Target::Cs => "isdb-s",
        }
    }

    pub fn from_str(text: &str) -> Option<Self> {
        match text {
            "terrestrial" => Some(Target::Terrestrial),
            "bs" => Some(Target::Bs),
            "cs" => Some(Target::Cs),
            _ => None,
        }
    }

    /// The plan size, from the C table (one definition, no Rust copy).
    pub fn plan_count(self) -> u32 {
        let target = match self {
            Target::Terrestrial => xit_sys::SCAN_TARGET_TERRESTRIAL,
            Target::Bs => xit_sys::SCAN_TARGET_BS,
            Target::Cs => xit_sys::SCAN_TARGET_CS,
        };
        xit_sys::scan_target_plan_count(target).unwrap_or(0)
    }

    /// The ABI target code.
    pub fn code(self) -> u32 {
        match self {
            Target::Terrestrial => xit_sys::SCAN_TARGET_TERRESTRIAL,
            Target::Bs => xit_sys::SCAN_TARGET_BS,
            Target::Cs => xit_sys::SCAN_TARGET_CS,
        }
    }

    /// The plan index of `freq_hz`, when the frequency is one of this target's
    /// plan entries. Used to derive a target from a raw tune and to validate a
    /// stored row before a refresh tunes it.
    pub fn plan_index_of(self, freq_hz: u64) -> Option<u32> {
        for index in 0..self.plan_count() {
            if let Ok(entry) = xit_sys::scan_target_plan(self.code(), index) {
                if entry.freq_hz == freq_hz {
                    return Some(index);
                }
            }
        }
        None
    }

    /// The target of a tune: an exact plan-frequency match first (so a BS and a
    /// CS transponder are distinguishable on the shared ISDB-S band), then the
    /// band fallback (terrestrial -> terrestrial, satellite -> BS).
    pub fn of_tune(band: &str, freq_hz: u64) -> Target {
        for target in [Target::Bs, Target::Cs] {
            if target.plan_index_of(freq_hz).is_some() {
                return target;
            }
        }
        if band == "isdb-t" {
            Target::Terrestrial
        } else {
            Target::Bs
        }
    }
}

/// One entry's lock outcome. `Stale` exists only in the store: it is a
/// previously locked frequency that a refresh could not lock again; it is kept
/// (the UI may grey it) and never produced by a full scan.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Lock {
    NoSignal,
    Locked,
    Error,
    Stale,
}

impl Lock {
    pub fn as_str(self) -> &'static str {
        match self {
            Lock::NoSignal => "no_signal",
            Lock::Locked => "locked",
            Lock::Error => "error",
            Lock::Stale => "stale",
        }
    }

    /// Maps the ABI's `XIT_FFI_SCAN_LOCK_*` value. An unknown value is an error
    /// row, never a fabricated lock.
    pub fn from_abi(value: u32) -> Self {
        match value {
            xit_sys::SCAN_LOCK_LOCKED => Lock::Locked,
            xit_sys::SCAN_LOCK_ERROR => Lock::Error,
            _ => Lock::NoSignal,
        }
    }

    /// True for the rows a refresh may tune: exactly the rows stored as
    /// `locked`. A `stale` row (a previous refresh could not lock it) is kept
    /// and shown greyed, but only a full scan can replace or recover it, as
    /// Amendment 4 specifies.
    pub fn refreshable(self) -> bool {
        matches!(self, Lock::Locked)
    }
}

/// The per-row error detail of an error row.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct RowError {
    pub step: &'static str,
    pub status: i32,
    pub device_status: u8,
}

/// One service on a frequency.
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct Service {
    pub service_id: u16,
    pub service_name: String,
    pub provider_name: Option<String>,
    /// [ENRICH] The present event's title (EIT p/f table 0x4E).
    pub now_title: Option<String>,
    /// [ENRICH] The present event's start and end in epoch seconds.
    pub now_start: Option<u64>,
    pub now_end: Option<u64>,
    /// [ENRICH2] The present event's short description (0x4D text) and its
    /// best-effort long description (0x4E item text).
    pub now_desc: Option<String>,
    pub now_desc_long: Option<String>,
    /// [ENRICH] The service's PMT, main video and first audio PID, from the
    /// PAT/PMT. [EPG] the audio PID lets the recorder keep a playable service
    /// instead of the whole mux.
    pub pmt_pid: Option<u16>,
    pub video_pid: Option<u16>,
    pub audio_pid: Option<u16>,
    /// [ENRICH] The `/thumbs/...` URL when a still exists for this service.
    /// Derived from the service key (band/frequency/id), never trusted from
    /// the stored JSON.
    pub thumb: Option<String>,
    /// [GHOSTDEDUP] True when the capture proved the service belongs to the
    /// transponder it was captured on (SDT actual, or the PAT programme loop
    /// when the device framing hid the table id). False means this is an
    /// SDT-other mention: it must be keyed by `home_tsid`, never by the
    /// visited frequency.
    pub on_this_ts: bool,
    /// [GHOSTDEDUP] The service's home transport_stream_id from the SDT
    /// section. None when the vendor's opaque prefix hid the header.
    pub home_tsid: Option<u16>,
    /// [GHOSTDEDUP] The home original_network_id, same provenance.
    pub original_network_id: Option<u16>,
    /// [GHOSTDEDUP] True when `home_tsid` came from the SDT header.
    pub home_known: bool,
}

impl Service {
    /// Converts the ABI's fixed records; empty provider/title strings become
    /// `None`, and a record with neither a name nor a title is dropped.
    pub fn from_records(records: &[xit_sys::ServiceRecord]) -> Vec<Service> {
        let mut services = Vec::with_capacity(records.len());
        for record in records {
            let name = record.name();
            let provider = record.provider();
            let title = record.title();
            let desc = record.desc();
            let desc_long = record.desc_long();
            /* [ENRICH] A record that carries only a present-event window is
             * still worth keeping: the UI renders null names/titles. */
            if name.is_empty() && title.is_empty() && record.have_now == 0 {
                continue;
            }
            let now = record.now_event();
            services.push(Service {
                service_id: record.service_id,
                service_name: name,
                provider_name: (!provider.is_empty()).then_some(provider),
                now_title: (!title.is_empty()).then_some(title),
                now_start: now.map(|(start, _)| start),
                now_end: now.map(|(_, end)| end),
                now_desc: (!desc.is_empty()).then_some(desc),
                now_desc_long: (!desc_long.is_empty()).then_some(desc_long),
                pmt_pid: (record.pmt_pid != 0).then_some(record.pmt_pid),
                video_pid: (record.video_pid != 0).then_some(record.video_pid),
                audio_pid: (record.audio_pid != 0).then_some(record.audio_pid),
                thumb: None,
                on_this_ts: record.on_this_ts != 0,
                home_tsid: record.home_tsid(),
                original_network_id: record.original_network_id(),
                home_known: record.home_known != 0,
            });
        }
        services
    }

    /// [ENRICH] Points `thumb` at the stored still for this service when one
    /// exists. This is the only way a thumb URL is produced: the name comes
    /// from the service key (band, frequency, service id), not from JSON.
    pub fn attach_thumb(&mut self, band: &str, freq_hz: u64, dir: &Path) {
        if crate::thumbs::file_for(dir, band, freq_hz, self.service_id).is_file() {
            self.thumb = Some(crate::thumbs::url_for(band, freq_hz, self.service_id));
        } else {
            self.thumb = None;
        }
    }

    /// [ENRICH] Merges one fresh EIT view: title and present-event window move
    /// only when the new record actually carried them. Returns true when the
    /// stored service changed.
    ///
    /// [ENRICH2] The descriptions belong to the event, so a changed window
    /// replaces both of them wholesale (including back to null when the new
    /// event carries no description). Within the same event a non-empty
    /// description still updates the row.
    pub fn merge_now(&mut self, fresh: &Service) -> bool {
        let mut changed = false;
        let window_changed = fresh.now_start.is_some()
            && (self.now_start != fresh.now_start || self.now_end != fresh.now_end);
        if let Some(title) = fresh.now_title.as_deref() {
            if self.now_title.as_deref() != Some(title) {
                self.now_title = Some(title.to_string());
                changed = true;
            }
        }
        if window_changed {
            self.now_start = fresh.now_start;
            self.now_end = fresh.now_end;
            self.now_desc = fresh.now_desc.clone();
            self.now_desc_long = fresh.now_desc_long.clone();
            changed = true;
        } else {
            if fresh.now_desc.is_some() && self.now_desc != fresh.now_desc {
                self.now_desc = fresh.now_desc.clone();
                changed = true;
            }
            if fresh.now_desc_long.is_some() && self.now_desc_long != fresh.now_desc_long {
                self.now_desc_long = fresh.now_desc_long.clone();
                changed = true;
            }
        }
        if fresh.video_pid.is_some() && self.video_pid != fresh.video_pid {
            self.video_pid = fresh.video_pid;
            changed = true;
        }
        /* [AUDIOPID] The recorder's service filter needs the audio PID too, so
         * a later live/refresh record fills it exactly like the video PID. */
        if fresh.audio_pid.is_some() && self.audio_pid != fresh.audio_pid {
            self.audio_pid = fresh.audio_pid;
            changed = true;
        }
        if fresh.pmt_pid.is_some() && self.pmt_pid != fresh.pmt_pid {
            self.pmt_pid = fresh.pmt_pid;
            changed = true;
        }
        changed
    }
}

/// One plan entry's result.
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct Row {
    pub target: Target,
    pub plan_index: u32,
    pub label: String,
    pub channel: u32,
    pub freq_hz: u64,
    pub wire_field: Option<u32>,
    pub lock: Lock,
    pub agc: Option<u8>,
    pub acquire_ms: Option<u32>,
    pub tsid: Option<u16>,
    pub error: Option<RowError>,
    pub services: Vec<Service>,
    /// [FIX8] The raw 3-byte ISDB-S acquisition page (last poll, locked or
    /// not). `None` for a terrestrial row and for a satellite row whose
    /// acquisition never completed a poll.
    pub lock_page: Option<[u8; 3]>,
}

impl Row {
    /// Builds a row from one `scan_entry` sample and its plan entry.
    pub fn from_sample(
        target: Target,
        plan_index: u32,
        entry: &xit_sys::PlanEntry,
        sample: &xit_sys::ScanChannel,
    ) -> Self {
        let lock = Lock::from_abi(sample.lock);
        Self {
            target,
            plan_index,
            label: entry.label.clone(),
            channel: entry.channel,
            freq_hz: entry.freq_hz,
            wire_field: (target != Target::Terrestrial).then_some(entry.wire_field),
            lock,
            agc: sample.agc,
            acquire_ms: sample.acquire_ms,
            tsid: None,
            error: (lock == Lock::Error).then_some(RowError {
                step: error_step_name(sample.error_step),
                status: sample.error_status,
                device_status: sample.error_device_status as u8,
            }),
            services: Vec::new(),
            lock_page: sample.lock_page,
        }
    }

    /// The band string of the row.
    pub fn band(&self) -> &'static str {
        self.target.band()
    }
}

/// The map from the ABI's `XIT_FFI_SCAN_STEP_*` to the JSON step name.
pub fn error_step_name(step: u32) -> &'static str {
    match step {
        xit_sys::SCAN_STEP_TUNE => "tune",
        xit_sys::SCAN_STEP_ACQUIRE => "acquire",
        xit_sys::SCAN_STEP_STATUS_BLOCK => "status_block",
        _ => "none",
    }
}

/// One target's stored section.
#[derive(Clone, Debug, Default)]
pub struct Section {
    pub results: Vec<Row>,
    /// When the last full scan of this target completed (Unix seconds).
    pub scanned_at: Option<u64>,
    /// When the last listings refresh of this target completed.
    pub listings_refreshed_at: Option<u64>,
}

impl Section {
    /// The indices a refresh may tune: exactly the stored `locked` set. A
    /// `no_signal`, `error` or `stale` row is never tuned by a refresh.
    pub fn refreshable_indices(&self) -> Vec<usize> {
        self.results
            .iter()
            .enumerate()
            .filter(|(_, row)| row.lock.refreshable())
            .map(|(index, _)| index)
            .collect()
    }
}

/// [GHOSTDEDUP] What one placement or migration pass changed. Counts are
/// observability, not heuristics: `moved` services left a visited-frequency
/// row for their home row, `unplaced` mentions carried no recoverable home
/// identity and were dropped, `collapsed` duplicate store entries were merged,
/// and `changed` says whether a caller must save.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub struct GhostStats {
    pub moved: usize,
    pub unplaced: usize,
    pub collapsed: usize,
    pub changed: bool,
}

/// [GHOSTDEDUP] Merges one placed service into a row's list by service id.
fn push_service(services: &mut Vec<Service>, service: Service) {
    if let Some(stored) = services
        .iter_mut()
        .find(|stored| stored.service_id == service.service_id)
    {
        let _ = stored.merge_now(&service);
    } else {
        services.push(service);
    }
}

/// [GHOSTDEDUP] tsid -> (plan index, freq_hz) for a satellite target, through
/// the curated table that already owns this mapping (`xit_tune_tsid.c`). A
/// terrestrial target has no table: its rows' own TSIDs are the only map.
fn plan_tsid_map(target: Target) -> HashMap<u16, (u32, u64)> {
    let mut map = HashMap::new();
    if target == Target::Terrestrial {
        return map;
    }
    for index in 0..target.plan_count() {
        if let Some(tsid) = xit_sys::scan_plan_tsid(target.code(), index) {
            if let Ok(entry) = xit_sys::scan_target_plan(target.code(), index) {
                map.entry(tsid).or_insert((index, entry.freq_hz));
            }
        }
    }
    map
}

/// [GHOSTDEDUP] Finds (or creates) the row for one home TSID. A home
/// transponder the scan never locked still gets a `no_signal` placeholder row,
/// so a service that only ever appeared in SDT-other stays listed exactly once
/// at its own frequency instead of vanishing or squatting on a visited one.
fn ensure_home_row(
    rows: &mut Vec<Row>,
    row_of_tsid: &mut HashMap<u16, usize>,
    plan: &HashMap<u16, (u32, u64)>,
    target: Target,
    tsid: u16,
) -> Option<usize> {
    if let Some(&index) = row_of_tsid.get(&tsid) {
        return Some(index);
    }
    let &(plan_index, freq_hz) = plan.get(&tsid)?;
    let entry = xit_sys::scan_target_plan(target.code(), plan_index).ok()?;
    rows.push(Row {
        target,
        plan_index,
        label: entry.label,
        channel: entry.channel,
        freq_hz,
        wire_field: (target != Target::Terrestrial).then_some(entry.wire_field),
        lock: Lock::NoSignal,
        agc: None,
        acquire_ms: None,
        tsid: Some(tsid),
        error: None,
        services: Vec::new(),
        lock_page: None,
    });
    let index = rows.len() - 1;
    row_of_tsid.insert(tsid, index);
    Some(index)
}

/// [GHOSTDEDUP] The home evidence score of one stored service. The home TS's
/// PAT/PMT names its PIDs and its own EIT names the present event; a ghost
/// mention (SDT-other) has neither, because neither table describes another
/// TS's service. Ties keep the earlier scan-store row, which is the channel
/// list's own order.
fn home_score(service: &Service) -> u32 {
    let mut score = 0u32;
    if service.pmt_pid.is_some() {
        score += 8;
    }
    if service.video_pid.is_some() {
        score += 4;
    }
    if service.now_title.is_some() {
        score += 2;
    }
    if service.now_start.is_some() {
        score += 2;
    }
    if service.audio_pid.is_some() {
        score += 1;
    }
    score
}

impl Section {
    /// [GHOSTDEDUP] Places every captured service by its home identity. A
    /// service the capture proved is on this TS (`on_this_ts`) stays; an
    /// SDT-other mention moves to the row of its `home_tsid`, creating a
    /// `no_signal` row when that transponder was never captured. A mention
    /// with no recoverable home (the vendor's opaque prefix) is dropped and
    /// counted rather than stored as a ghost.
    pub fn place_services(&mut self, target: Target) -> GhostStats {
        let plan = plan_tsid_map(target);
        let mut stats = GhostStats::default();
        let mut row_of_tsid: HashMap<u16, usize> = self
            .results
            .iter()
            .enumerate()
            .filter_map(|(index, row)| row.tsid.map(|tsid| (tsid, index)))
            .collect();
        let mut captured: Vec<(usize, Service)> = Vec::new();
        for (index, row) in self.results.iter_mut().enumerate() {
            for service in row.services.drain(..) {
                captured.push((index, service));
            }
        }
        let mut placed: Vec<Vec<Service>> = (0..self.results.len()).map(|_| Vec::new()).collect();
        for (source, service) in captured {
            let destination = if service.on_this_ts {
                Some(source)
            } else if let Some(home) = service.home_tsid {
                ensure_home_row(&mut self.results, &mut row_of_tsid, &plan, target, home)
            } else {
                None
            };
            match destination {
                Some(index) => {
                    if index != source {
                        stats.moved += 1;
                    }
                    if index >= placed.len() {
                        placed.resize(self.results.len(), Vec::new());
                    }
                    push_service(&mut placed[index], service);
                }
                None => stats.unplaced += 1,
            }
        }
        placed.resize(self.results.len(), Vec::new());
        for (index, row) in self.results.iter_mut().enumerate() {
            row.services = std::mem::take(&mut placed[index]);
        }
        stats.changed = stats.moved != 0 || stats.unplaced != 0;
        stats
    }
}

/// The three per-target sections.
#[derive(Clone, Debug)]
pub struct Store {
    sections: [Option<Section>; 3],
    /// [ENRICH] The directory the stills live in (beside the store file).
    thumbs_dir: std::path::PathBuf,
}

impl Default for Store {
    fn default() -> Self {
        Self {
            sections: Default::default(),
            thumbs_dir: std::path::PathBuf::from("thumbs"),
        }
    }
}

impl Store {
    pub fn new() -> Self {
        Self::default()
    }

    fn slot(target: Target) -> usize {
        match target {
            Target::Terrestrial => 0,
            Target::Bs => 1,
            Target::Cs => 2,
        }
    }

    /// [ENRICH] The thumbs directory (`<store dir>/thumbs` by default).
    pub fn thumbs_dir(&self) -> &Path {
        &self.thumbs_dir
    }

    /// [ENRICH] Overrides the thumbs directory (tests, or a store path whose
    /// parent differs from the process directory).
    #[cfg(test)]
    pub fn set_thumbs_dir(&mut self, dir: std::path::PathBuf) {
        self.thumbs_dir = dir;
    }

    /// [ENRICH] Re-derives every service's `thumb` from the service key and
    /// the files that actually exist. Called after a load and after a target
    /// section is replaced, so a deleted still disappears from the JSON.
    pub fn attach_thumbs(&mut self) {
        for target in TARGETS {
            if let Some(section) = self.sections[Self::slot(target)].as_mut() {
                for row in &mut section.results {
                    let band = row.band();
                    let freq_hz = row.freq_hz;
                    for service in &mut row.services {
                        service.attach_thumb(band, freq_hz, &self.thumbs_dir);
                    }
                }
            }
        }
    }

    /// [GHOSTDEDUP] The live/refresh placement: every fresh service goes to
    /// its home row instead of the tuned row. A service proved on this TS
    /// updates the row at `freq_hz`; an SDT-other mention updates (or creates)
    /// its `home_tsid` row; a mention without a recoverable home is counted
    /// and dropped. Returns the pass's counts and whether anything changed.
    pub fn merge_placed_services(
        &mut self,
        target: Target,
        freq_hz: u64,
        fresh: &[Service],
    ) -> GhostStats {
        let mut stats = GhostStats::default();
        let Some(section) = self.sections[Self::slot(target)].as_mut() else {
            stats.unplaced = fresh.len();
            return stats;
        };
        let plan = plan_tsid_map(target);
        let mut row_of_tsid: HashMap<u16, usize> = section
            .results
            .iter()
            .enumerate()
            .filter_map(|(index, row)| row.tsid.map(|tsid| (tsid, index)))
            .collect();
        for service in fresh {
            let destination = if service.on_this_ts {
                section
                    .results
                    .iter()
                    .position(|row| row.freq_hz == freq_hz)
            } else if let Some(home) = service.home_tsid {
                ensure_home_row(&mut section.results, &mut row_of_tsid, &plan, target, home)
            } else {
                None
            };
            let Some(index) = destination else {
                stats.unplaced += 1;
                continue;
            };
            let row = &mut section.results[index];
            match row
                .services
                .iter_mut()
                .find(|stored| stored.service_id == service.service_id)
            {
                Some(stored) => {
                    if stored.merge_now(service) {
                        stats.changed = true;
                    }
                }
                None => {
                    row.services.push(service.clone());
                    stats.changed = true;
                }
            }
        }
        stats
    }

    /// [GHOSTDEDUP] Store-load migration: one entry per (band, service_id).
    /// The home entry is the one with the strongest home evidence (PAT/PMT
    /// PIDs, a present event); a ghost mention has none of it because neither
    /// table describes another TS's service. Duplicate fields merge into the
    /// kept entry, and the duplicates are removed. The live stores of the
    /// ghosted build heal on the first boot with no rescan.
    pub fn collapse_ghosts(&mut self) -> GhostStats {
        let mut stats = GhostStats::default();
        for target in TARGETS {
            let Some(section) = self.sections[Self::slot(target)].as_mut() else {
                continue;
            };
            let mut groups: HashMap<u16, Vec<(usize, Service)>> = HashMap::new();
            for (row_index, row) in section.results.iter().enumerate() {
                for service in &row.services {
                    groups
                        .entry(service.service_id)
                        .or_default()
                        .push((row_index, service.clone()));
                }
            }
            let mut home: HashMap<u16, (usize, Service)> = HashMap::new();
            for (service_id, entries) in groups {
                if entries.len() < 2 {
                    continue;
                }
                let mut best = 0usize;
                let mut best_score = home_score(&entries[0].1);
                for (index, (_, service)) in entries.iter().enumerate().skip(1) {
                    let score = home_score(service);
                    if score > best_score {
                        best = index;
                        best_score = score;
                    }
                }
                let (row_index, mut merged) = entries[best].clone();
                for (index, (_, service)) in entries.iter().enumerate() {
                    if index != best {
                        let _ = merged.merge_now(service);
                        stats.collapsed += 1;
                    }
                }
                home.insert(service_id, (row_index, merged));
            }
            if home.is_empty() {
                continue;
            }
            stats.changed = true;
            for (row_index, row) in section.results.iter_mut().enumerate() {
                row.services
                    .retain_mut(|service| match home.get(&service.service_id) {
                        Some((home_row, merged)) if *home_row == row_index => {
                            *service = merged.clone();
                            true
                        }
                        Some(_) => false,
                        None => true,
                    });
            }
        }
        stats
    }

    /// [GHOSTDEDUP]/[GUIDE-SI-KEY] One home identity per (target,
    /// service_id), in scan order, for the guide store's load migration. The
    /// scan store is collapsed before this is called, so each service appears
    /// once.
    ///
    /// The TSID is the service's own SDT home identity when the capture
    /// recovered it, and otherwise the stored row's TSID: a service is stored
    /// on its home row, so both name the same transport. The ONID is the SDT
    /// original_network_id; a legacy scan store predating its persistence has
    /// none, and 0 is left as an explicit unknown rather than invented.
    pub fn guide_home_map(&self) -> crate::guide::HomeMap {
        let mut homes = crate::guide::HomeMap::new();
        for target in TARGETS {
            let Some(section) = self.section(target) else {
                continue;
            };
            for row in &section.results {
                for service in &row.services {
                    /* BS and CS share the "isdb-s" band string, so the key
                     * names the target (bs/cs/terrestrial), not the band. */
                    homes
                        .entry((target, service.service_id))
                        .or_insert(crate::guide::Home {
                            freq_hz: row.freq_hz,
                            onid: service.original_network_id.unwrap_or(0),
                            tsid: service.home_tsid.or(row.tsid).unwrap_or(0),
                        });
                }
            }
        }
        homes
    }

    /// [GHOSTDEDUP] Every guide column the scan store owns, in scan order
    /// (target order, row order, service order). The first entry for a
    /// frequency is that frequency's primary column.
    pub fn guide_columns(&self) -> Vec<(String, u64, u16, String)> {
        let mut columns = Vec::new();
        for target in TARGETS {
            let Some(section) = self.section(target) else {
                continue;
            };
            for row in &section.results {
                for service in &row.services {
                    columns.push((
                        row.band().to_string(),
                        row.freq_hz,
                        service.service_id,
                        service.service_name.clone(),
                    ));
                }
            }
        }
        columns
    }

    /// [MIRRORV2-AMEND] The SDT home mux identity `(original_network_id,
    /// home_tsid)` of one service, when the capture recovered both. This is
    /// the identity the guide collapse groups terrestrial services by; `None`
    /// means the caller must fall back to `(band, freq_hz)`.
    pub fn home_identity(&self, band: &str, freq_hz: u64, service_id: u16) -> Option<(u16, u16)> {
        for target in TARGETS {
            let Some(section) = self.section(target) else {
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
                    if let (Some(onid), Some(tsid)) =
                        (service.original_network_id, service.home_tsid)
                    {
                        return Some((onid, tsid));
                    }
                }
            }
        }
        None
    }

    pub fn section(&self, target: Target) -> Option<&Section> {
        self.sections[Self::slot(target)].as_ref()
    }

    /// [ENRICH] Mutable access for the live EIT merge and still attachment.
    pub(crate) fn section_mut(&mut self, target: Target) -> Option<&mut Section> {
        self.sections[Self::slot(target)].as_mut()
    }

    /// Replaces one target's section, leaving the other two untouched.
    pub fn replace(&mut self, target: Target, section: Section) {
        self.sections[Self::slot(target)] = Some(section);
    }

    /// True when the target has listings newer than `window_secs`.
    pub fn is_fresh(&self, target: Target, now: u64, window_secs: u64) -> bool {
        match self.section(target) {
            Some(section) => match section.listings_refreshed_at.or(section.scanned_at) {
                Some(at) => now.saturating_sub(at) < window_secs,
                None => false,
            },
            None => false,
        }
    }

    /// The section JSON for one target: the API's per-target document.
    pub fn target_json(&self, target: Target, job: Option<&Job>) -> String {
        match self.section(target) {
            Some(section) => section_json(target, section, job),
            None => {
                let mut out = String::new();
                out.push_str("{\"target\":\"");
                out.push_str(target.as_str());
                out.push_str("\",\"state\":\"idle\",\"scanned_at\":null,");
                out.push_str("\"listings_refreshed_at\":null,\"fresh\":false,");
                push_progress(&mut out, target, job);
                out.push_str(",\"results\":[]}");
                out
            }
        }
    }

    /// The target sections that exist, as one JSON object (the on-disk shape:
    /// a target never scanned is absent, not an empty section).
    pub fn targets_json(&self) -> String {
        let mut out = String::with_capacity(1024);
        let mut first = true;
        out.push('{');
        for target in TARGETS {
            if let Some(section) = self.section(target) {
                if !first {
                    out.push(',');
                }
                first = false;
                out.push('"');
                out.push_str(target.as_str());
                out.push_str("\":");
                out.push_str(&section_storage_json(target, section));
            }
        }
        out.push('}');
        out
    }

    /// All three targets for the API (an unscanned target is `idle` with an
    /// empty result list, so the UI always has three tabs).
    pub fn api_targets_json(&self, job: Option<&Job>) -> String {
        let mut out = String::with_capacity(1024);
        out.push('{');
        for (index, target) in TARGETS.iter().enumerate() {
            if index > 0 {
                out.push(',');
            }
            out.push('"');
            out.push_str(target.as_str());
            out.push_str("\":");
            out.push_str(&self.target_json(*target, job));
        }
        out.push('}');
        out
    }

    /// The whole store document, used by `save`.
    pub fn to_json(&self) -> String {
        let mut out = String::with_capacity(1100);
        out.push_str("{\"version\":");
        out.push_str(&STORE_VERSION.to_string());
        out.push_str(",\"targets\":");
        out.push_str(&self.targets_json());
        out.push('}');
        out
    }

    /// Loads the store. A missing file is an empty store; any other read error
    /// or a malformed document is returned to the caller, which logs it and
    /// starts empty (Amendment 3: a corrupt store must not prevent startup).
    pub fn load(path: &Path) -> Result<Store, String> {
        Store::load_with_report(path).map(|(store, _)| store)
    }

    /// [GHOSTDEDUP] Load plus the ghost-collapse counts, so the caller can log
    /// how many duplicate entries the migration removed.
    pub fn load_with_report(path: &Path) -> Result<(Store, GhostStats), String> {
        let text = match fs::read_to_string(path) {
            Ok(text) => text,
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => {
                /* [ENRICH] A fresh store still knows where its stills live. */
                let mut store = Store::new();
                store.thumbs_dir = crate::thumbs::dir_beside(path);
                return Ok((store, GhostStats::default()));
            }
            Err(error) => return Err(format!("cannot read {}: {error}", path.display())),
        };
        let root = json::parse(&text).map_err(|error| format!("corrupt store: {error}"))?;
        let targets = root
            .get("targets")
            .and_then(Value::as_object)
            .ok_or_else(|| "corrupt store: no targets object".to_string())?;
        let mut store = Store::new();
        store.thumbs_dir = crate::thumbs::dir_beside(path);
        for (name, value) in targets {
            let target = Target::from_str(name)
                .ok_or_else(|| format!("corrupt store: unknown target {name:?}"))?;
            let section = parse_section(target, value)?;
            store.replace(target, section);
        }
        // [GHOSTDEDUP] Collapse the ghost entries before anything derives
        // thumbs or answers /api/guide. This is the no-rescan healing step.
        let stats = store.collapse_ghosts();
        // [ENRICH] The thumb URL is not trusted from the file: it is
        // re-derived from each service key and the stills that exist.
        store.attach_thumbs();
        Ok((store, stats))
    }

    /// Writes the store atomically: a sibling `.tmp` file, `sync_all`, rename.
    pub fn save(&self, path: &Path) -> std::io::Result<()> {
        let text = self.to_json();
        let tmp = path.with_file_name(format!(
            "{}.tmp",
            path.file_name()
                .and_then(|name| name.to_str())
                .unwrap_or("xit-scan-results.json")
        ));
        {
            let mut file = fs::File::create(&tmp)?;
            file.write_all(text.as_bytes())?;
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

fn parse_section(target: Target, value: &Value) -> Result<Section, String> {
    let results = value
        .get("results")
        .and_then(Value::as_array)
        .ok_or_else(|| format!("corrupt store: {target:?} has no results array"))?;
    let mut section = Section {
        results: Vec::with_capacity(results.len()),
        scanned_at: value.get("scanned_at").and_then(Value::as_u64),
        listings_refreshed_at: value.get("listings_refreshed_at").and_then(Value::as_u64),
    };
    for item in results {
        section.results.push(parse_row(target, item)?);
    }
    Ok(section)
}

fn parse_row(target: Target, value: &Value) -> Result<Row, String> {
    let label = value
        .get("label")
        .and_then(Value::as_str)
        .ok_or_else(|| "corrupt store: row has no label".to_string())?
        .to_string();
    let channel = value
        .get("channel")
        .and_then(Value::as_u64)
        .ok_or_else(|| "corrupt store: row has no channel".to_string())? as u32;
    let freq_hz = value
        .get("freq_hz")
        .and_then(Value::as_u64)
        .ok_or_else(|| "corrupt store: row has no freq_hz".to_string())?;
    let lock = match value.get("lock").and_then(Value::as_str) {
        Some("locked") => Lock::Locked,
        Some("no_signal") => Lock::NoSignal,
        Some("error") => Lock::Error,
        Some("stale") => Lock::Stale,
        other => return Err(format!("corrupt store: bad lock {other:?}")),
    };
    let error = value.get("error").map(|error| RowError {
        step: match error.get("step").and_then(Value::as_str) {
            Some("tune") => "tune",
            Some("acquire") => "acquire",
            Some("status_block") => "status_block",
            _ => "none",
        },
        status: error.get("status").and_then(Value::as_i64).unwrap_or(0) as i32,
        device_status: error
            .get("device_status")
            .and_then(Value::as_u64)
            .unwrap_or(0) as u8,
    });
    let services = match value.get("services").and_then(Value::as_array) {
        Some(items) => items
            .iter()
            .filter_map(|item| {
                Some(Service {
                    service_id: item.get("service_id").and_then(Value::as_u64)? as u16,
                    service_name: item
                        .get("service_name")
                        .and_then(Value::as_str)
                        .unwrap_or("")
                        .to_string(),
                    provider_name: item
                        .get("provider_name")
                        .and_then(Value::as_str)
                        .map(str::to_string),
                    now_title: item
                        .get("now_title")
                        .and_then(Value::as_str)
                        .map(str::to_string),
                    now_start: item.get("now_start").and_then(Value::as_u64),
                    now_end: item.get("now_end").and_then(Value::as_u64),
                    now_desc: item
                        .get("now_desc")
                        .and_then(Value::as_str)
                        .map(str::to_string),
                    now_desc_long: item
                        .get("now_desc_long")
                        .and_then(Value::as_str)
                        .map(str::to_string),
                    pmt_pid: item
                        .get("pmt_pid")
                        .and_then(Value::as_u64)
                        .map(|pid| pid as u16),
                    video_pid: item
                        .get("video_pid")
                        .and_then(Value::as_u64)
                        .map(|pid| pid as u16),
                    audio_pid: item
                        .get("audio_pid")
                        .and_then(Value::as_u64)
                        .map(|pid| pid as u16),
                    thumb: None,
                    /* [GHOSTDEDUP] A stored service was placed before it was
                     * saved, so it belongs to the row it is stored on; a
                     * reloaded store must not treat it as an unplaceable fresh
                     * mention. [GUIDE-SI-KEY] The SDT home identity is
                     * persisted now; a store written by the older build has
                     * none and the guide load falls back to the row TSID. */
                    on_this_ts: item
                        .get("on_this_ts")
                        .map(|value| !matches!(value, Value::Bool(false)))
                        .unwrap_or(true),
                    home_tsid: item
                        .get("home_tsid")
                        .and_then(Value::as_u64)
                        .map(|tsid| tsid as u16),
                    original_network_id: item
                        .get("original_network_id")
                        .and_then(Value::as_u64)
                        .map(|onid| onid as u16),
                    home_known: item.get("home_tsid").and_then(Value::as_u64).is_some(),
                })
            })
            .collect(),
        None => Vec::new(),
    };
    Ok(Row {
        target,
        plan_index: value
            .get("plan_index")
            .and_then(Value::as_u64)
            .map(|index| index as u32)
            .or_else(|| target.plan_index_of(freq_hz))
            .unwrap_or(0),
        label,
        channel,
        freq_hz,
        wire_field: value
            .get("wire_field")
            .and_then(Value::as_u64)
            .map(|field| field as u32),
        lock,
        agc: value
            .get("agc")
            .and_then(Value::as_u64)
            .map(|agc| agc as u8),
        acquire_ms: value
            .get("acquire_ms")
            .and_then(Value::as_u64)
            .map(|ms| ms as u32),
        tsid: value
            .get("tsid")
            .and_then(Value::as_u64)
            .map(|tsid| tsid as u16),
        error,
        services,
        lock_page: value
            .get("lock_page")
            .and_then(Value::as_array)
            .filter(|page| page.len() == 3)
            .and_then(|page| {
                let mut bytes = [0u8; 3];
                for (slot, value) in bytes.iter_mut().zip(page) {
                    *slot = value.as_u64().filter(|byte| *byte <= 0xff)? as u8;
                }
                Some(bytes)
            }),
    })
}

// ---------------------------------------------------------------------------
// JSON rendering
// ---------------------------------------------------------------------------

/// Escapes one string as a JSON literal (public for the status/live documents).
pub fn quote_public(text: &str) -> String {
    quote(text)
}

/// Renders a service list (`/api/live` uses the same shape as a row's).
pub fn services_json(services: &[Service]) -> String {
    let mut out = String::new();
    push_services(&mut out, services);
    out
}

fn quote(text: &str) -> String {
    let mut out = String::with_capacity(text.len() + 2);
    out.push('"');
    for character in text.chars() {
        match character {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            control if control.is_ascii_control() => {
                out.push_str(&format!("\\u{:04x}", control as u32));
            }
            other => out.push(other),
        }
    }
    out.push('"');
    out
}

fn push_optional_u64(out: &mut String, value: Option<u64>) {
    match value {
        Some(value) => out.push_str(&value.to_string()),
        None => out.push_str("null"),
    }
}

fn push_optional_string(out: &mut String, value: Option<&str>) {
    match value {
        Some(text) => out.push_str(&quote(text)),
        None => out.push_str("null"),
    }
}

fn push_services(out: &mut String, services: &[Service]) {
    out.push_str("\"services\":[");
    for (index, service) in services.iter().enumerate() {
        if index > 0 {
            out.push(',');
        }
        out.push_str("{\"service_id\":");
        out.push_str(&service.service_id.to_string());
        out.push_str(",\"service_name\":");
        out.push_str(&quote(&service.service_name));
        out.push_str(",\"provider_name\":");
        push_optional_string(out, service.provider_name.as_deref());
        out.push_str(",\"now_title\":");
        push_optional_string(out, service.now_title.as_deref());
        out.push_str(",\"now_start\":");
        push_optional_u64(out, service.now_start);
        out.push_str(",\"now_end\":");
        push_optional_u64(out, service.now_end);
        out.push_str(",\"now_desc\":");
        push_optional_string(out, service.now_desc.as_deref());
        out.push_str(",\"now_desc_long\":");
        push_optional_string(out, service.now_desc_long.as_deref());
        if let Some(pid) = service.video_pid {
            out.push_str(",\"video_pid\":");
            out.push_str(&pid.to_string());
        }
        if let Some(pid) = service.pmt_pid {
            out.push_str(",\"pmt_pid\":");
            out.push_str(&pid.to_string());
        }
        /* [AUDIOPID] The store is the only place the recorder learns the audio
         * PID after a restart; omitting it here made every saved programme
         * unservable by the PID filter and forced the full-mux fallback. */
        if let Some(pid) = service.audio_pid {
            out.push_str(",\"audio_pid\":");
            out.push_str(&pid.to_string());
        }
        out.push_str(",\"thumb\":");
        push_optional_string(out, service.thumb.as_deref());
        /* [GUIDE-SI-KEY] Persist the SDT home identity the FFI record carries.
         * Without it a restart lost the identity and the guide could not re-key
         * its legacy rows. The row TSID remains the fallback for a service
         * whose SDT header was inside the vendor prefix. */
        if let Some(tsid) = service.home_tsid {
            out.push_str(",\"home_tsid\":");
            out.push_str(&tsid.to_string());
        }
        if let Some(onid) = service.original_network_id {
            out.push_str(",\"original_network_id\":");
            out.push_str(&onid.to_string());
        }
        if !service.on_this_ts {
            out.push_str(",\"on_this_ts\":false");
        }
        out.push('}');
    }
    out.push(']');
}

/// Renders one row in the runner's FIX5 schema.
pub fn row_json(row: &Row) -> String {
    let mut out = String::with_capacity(192);
    out.push_str("{\"plan\":");
    out.push_str(&quote(row.target.as_str()));
    out.push_str(",\"band\":");
    out.push_str(&quote(row.band()));
    out.push_str(",\"label\":");
    out.push_str(&quote(&row.label));
    out.push_str(",\"channel\":");
    out.push_str(&row.channel.to_string());
    out.push_str(",\"freq_hz\":");
    out.push_str(&row.freq_hz.to_string());
    if let Some(field) = row.wire_field {
        out.push_str(",\"wire_field\":");
        out.push_str(&field.to_string());
    }
    out.push_str(",\"lock\":");
    out.push_str(&quote(row.lock.as_str()));
    out.push_str(",\"agc\":");
    push_optional_u64(&mut out, row.agc.map(u64::from));
    out.push_str(",\"acquire_ms\":");
    push_optional_u64(&mut out, row.acquire_ms.map(u64::from));
    if let Some(tsid) = row.tsid {
        out.push_str(",\"tsid\":");
        out.push_str(&tsid.to_string());
    }
    /* [FIX8] The raw satellite acquisition page. Emitted only for satellite
     * rows that carried one, so terrestrial rows keep the FIX5 schema. */
    if let Some(page) = row.lock_page {
        out.push_str(&format!(
            ",\"lock_page\":[{},{},{}]",
            page[0], page[1], page[2]
        ));
    }
    if let Some(error) = row.error {
        out.push_str(",\"error\":{\"step\":");
        out.push_str(&quote(error.step));
        out.push_str(",\"status\":");
        out.push_str(&error.status.to_string());
        out.push_str(",\"device_status\":");
        out.push_str(&error.device_status.to_string());
        out.push('}');
    }
    out.push(',');
    push_services(&mut out, &row.services);
    out.push('}');
    out
}

fn push_progress(out: &mut String, target: Target, job: Option<&Job>) {
    let progress = job.and_then(|job| job.progress_for(target));
    match progress {
        Some(progress) => {
            out.push_str("\"progress\":{\"done\":");
            out.push_str(&progress.done.to_string());
            out.push_str(",\"total\":");
            out.push_str(&progress.total.to_string());
            out.push('}');
        }
        None => {
            out.push_str("\"progress\":{\"done\":0,\"total\":");
            out.push_str(&target.plan_count().to_string());
            out.push('}');
        }
    }
}

fn section_state(target: Target, job: Option<&Job>, has_section: bool) -> &'static str {
    let Some(job) = job else {
        return if has_section { "done" } else { "idle" };
    };
    let Some(progress) = job.progress_for(target) else {
        return if has_section { "done" } else { "idle" };
    };
    if progress.total > 0 && progress.done >= progress.total {
        return "done";
    }
    if job.current_target() == Some(target) {
        return match job.phase {
            JobPhase::Queued => "queued",
            JobPhase::Running => "running",
            JobPhase::Done => "done",
            JobPhase::Error => "error",
        };
    }
    match job.phase {
        JobPhase::Error => {
            if has_section {
                "done"
            } else {
                "idle"
            }
        }
        JobPhase::Done => "done",
        _ => "queued",
    }
}

/// The on-disk section: the runner's shape plus the two timestamps, with no
/// transient `state`/`progress` (those are API-only).
fn section_storage_json(target: Target, section: &Section) -> String {
    let mut out = String::with_capacity(256 + section.results.len() * 160);
    out.push_str("{\"target\":");
    out.push_str(&quote(target.as_str()));
    out.push_str(",\"scanned_at\":");
    push_optional_u64(&mut out, section.scanned_at);
    out.push_str(",\"listings_refreshed_at\":");
    push_optional_u64(&mut out, section.listings_refreshed_at);
    out.push_str(",\"results\":[");
    for (index, row) in section.results.iter().enumerate() {
        if index > 0 {
            out.push(',');
        }
        out.push_str(&row_json(row));
    }
    out.push_str("]}");
    out
}

fn section_json(target: Target, section: &Section, job: Option<&Job>) -> String {
    let mut out = String::with_capacity(256 + section.results.len() * 160);
    out.push_str("{\"target\":");
    out.push_str(&quote(target.as_str()));
    out.push_str(",\"state\":");
    out.push_str(&quote(section_state(target, job, true)));
    out.push_str(",\"scanned_at\":");
    push_optional_u64(&mut out, section.scanned_at);
    out.push_str(",\"listings_refreshed_at\":");
    push_optional_u64(&mut out, section.listings_refreshed_at);
    out.push_str(",\"fresh\":");
    let newest = section.listings_refreshed_at.or(section.scanned_at);
    out.push_str(
        if newest
            .map(|at| now_unix().saturating_sub(at) < FRESHNESS_WINDOW_SECS)
            .unwrap_or(false)
        {
            "true"
        } else {
            "false"
        },
    );
    out.push(',');
    push_progress(&mut out, target, job);
    out.push_str(",\"results\":[");
    for (index, row) in section.results.iter().enumerate() {
        if index > 0 {
            out.push(',');
        }
        out.push_str(&row_json(row));
    }
    out.push_str("]}");
    out
}

// ---------------------------------------------------------------------------
// The async job
// ---------------------------------------------------------------------------

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum JobKind {
    Scan,
    Refresh,
}

impl JobKind {
    pub fn as_str(self) -> &'static str {
        match self {
            JobKind::Scan => "scan",
            JobKind::Refresh => "refresh",
        }
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum JobPhase {
    /// A refresh waiting for the tuner (a stream is actively consumed).
    Queued,
    Running,
    Done,
    Error,
}

impl JobPhase {
    pub fn as_str(self) -> &'static str {
        match self {
            JobPhase::Queued => "queued",
            JobPhase::Running => "running",
            JobPhase::Done => "done",
            JobPhase::Error => "error",
        }
    }

    pub fn is_running(self) -> bool {
        matches!(self, JobPhase::Queued | JobPhase::Running)
    }
}

/// One target's progress inside a job.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct Progress {
    pub target: Target,
    pub done: u32,
    pub total: u32,
}

/// The current async operation.
#[derive(Clone, Debug)]
pub struct Job {
    pub kind: JobKind,
    pub targets: Vec<Target>,
    pub phase: JobPhase,
    current: usize,
    progress: Vec<Progress>,
    pub error: Option<String>,
    /// True for the access-triggered (freshness-window) refresh.
    pub auto: bool,
}

impl Job {
    /// A running scan job over `targets`.
    pub fn scan(targets: Vec<Target>) -> Self {
        let progress = targets
            .iter()
            .map(|target| Progress {
                target: *target,
                done: 0,
                total: target.plan_count(),
            })
            .collect();
        Self {
            kind: JobKind::Scan,
            targets,
            phase: JobPhase::Running,
            current: 0,
            progress,
            error: None,
            auto: false,
        }
    }

    /// A refresh job. `queued` is true when a stream is actively consumed: the
    /// actor will not touch the tuner until it is free.
    pub fn refresh(targets: Vec<Target>, queued: bool, auto: bool) -> Self {
        let progress = targets
            .iter()
            .map(|target| Progress {
                target: *target,
                done: 0,
                total: 0, // filled by the actor from the stored locked set
            })
            .collect();
        Self {
            kind: JobKind::Refresh,
            targets,
            phase: if queued {
                JobPhase::Queued
            } else {
                JobPhase::Running
            },
            current: 0,
            progress,
            error: None,
            auto,
        }
    }

    pub fn current_target(&self) -> Option<Target> {
        if self.phase.is_running() {
            self.targets.get(self.current).copied()
        } else {
            None
        }
    }

    pub fn progress_for(&self, target: Target) -> Option<Progress> {
        self.progress
            .iter()
            .find(|item| item.target == target)
            .copied()
    }

    /// Sets the current target's total (refresh learns it from the store).
    pub fn set_total(&mut self, target: Target, total: u32) {
        if let Some(item) = self.progress.iter_mut().find(|item| item.target == target) {
            item.total = total;
            item.done = 0;
        }
    }

    /// Records one completed row on the current target.
    pub fn advance(&mut self) {
        if let Some(item) = self.progress.get_mut(self.current) {
            item.done = item.done.saturating_add(1);
        }
    }

    /// Moves to the next target; false when the job is complete.
    pub fn next_target(&mut self) -> bool {
        self.current += 1;
        if self.current >= self.targets.len() {
            self.phase = JobPhase::Done;
            false
        } else {
            true
        }
    }

    pub fn finish(&mut self) {
        self.phase = JobPhase::Done;
    }

    pub fn fail(&mut self, message: impl Into<String>) {
        self.phase = JobPhase::Error;
        self.error = Some(message.into());
    }

    /// True while the job still has work (queued or running).
    pub fn is_active(&self) -> bool {
        self.phase.is_running()
    }

    pub fn to_json(&self) -> String {
        let mut out = String::with_capacity(256);
        out.push_str("{\"kind\":");
        out.push_str(&quote(self.kind.as_str()));
        out.push_str(",\"state\":");
        out.push_str(&quote(self.phase.as_str()));
        out.push_str(",\"auto\":");
        out.push_str(if self.auto { "true" } else { "false" });
        out.push_str(",\"current\":");
        match self.current_target() {
            Some(target) => out.push_str(&quote(target.as_str())),
            None => out.push_str("null"),
        }
        out.push_str(",\"targets\":[");
        for (index, target) in self.targets.iter().enumerate() {
            if index > 0 {
                out.push(',');
            }
            out.push_str(&quote(target.as_str()));
        }
        out.push_str("],\"progress\":[");
        for (index, progress) in self.progress.iter().enumerate() {
            if index > 0 {
                out.push(',');
            }
            out.push_str("{\"target\":");
            out.push_str(&quote(progress.target.as_str()));
            out.push_str(",\"done\":");
            out.push_str(&progress.done.to_string());
            out.push_str(",\"total\":");
            out.push_str(&progress.total.to_string());
            out.push('}');
        }
        out.push_str("],\"error\":");
        match &self.error {
            Some(message) => out.push_str(&quote(message)),
            None => out.push_str("null"),
        }
        out.push('}');
        out
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::path::PathBuf;

    fn row(target: Target, plan_index: u32, lock: Lock) -> Row {
        let code = target.code();
        let entry = xit_sys::scan_target_plan(code, plan_index).expect("plan entry");
        Row {
            target,
            plan_index,
            label: entry.label,
            channel: entry.channel,
            freq_hz: entry.freq_hz,
            wire_field: (target != Target::Terrestrial).then_some(entry.wire_field),
            lock,
            agc: (lock == Lock::Locked).then_some(3),
            acquire_ms: (lock == Lock::Locked).then_some(12),
            tsid: None,
            error: None,
            services: Vec::new(),
            lock_page: None,
        }
    }

    fn section(target: Target, locks: &[Lock], at: u64) -> Section {
        Section {
            results: locks
                .iter()
                .enumerate()
                .map(|(index, lock)| row(target, index as u32, *lock))
                .collect(),
            scanned_at: Some(at),
            listings_refreshed_at: None,
        }
    }

    fn temp_path(name: &str) -> PathBuf {
        std::env::temp_dir().join(format!(
            "xit-fix5-{}-{}-{name}",
            std::process::id(),
            now_unix()
        ))
    }

    #[test]
    fn plans_are_the_three_targets_with_the_pinned_anchors() {
        assert_eq!(Target::Terrestrial.plan_count(), 40);
        assert_eq!(Target::Bs.plan_count(), 12);
        assert_eq!(Target::Cs.plan_count(), 12);
        let bs01 = xit_sys::scan_target_plan(xit_sys::SCAN_TARGET_BS, 0).expect("BS-01");
        assert_eq!(bs01.label, "BS-01");
        assert_eq!(bs01.freq_hz, 11_727_480_000);
        assert_eq!(bs01.wire_field, 262_370);
        let bs15 = xit_sys::scan_target_plan(xit_sys::SCAN_TARGET_BS, 7).expect("BS-15");
        assert_eq!(bs15.freq_hz, 11_996_000_000);
        assert_eq!(bs15.wire_field, 329_500);
        let cs24 = xit_sys::scan_target_plan(xit_sys::SCAN_TARGET_CS, 11).expect("CS-24");
        assert_eq!(cs24.freq_hz, 12_731_000_000);
        assert_eq!(cs24.wire_field, 513_250);
        assert_eq!(Target::of_tune("isdb-s", 11_727_480_000), Target::Bs);
        assert_eq!(Target::of_tune("isdb-s", 12_291_000_000), Target::Cs);
        assert_eq!(Target::of_tune("isdb-t", 473_142_000), Target::Terrestrial);
    }

    #[test]
    fn store_round_trip_keeps_rows_services_and_timestamps() {
        let path = temp_path("roundtrip.json");
        let mut store = Store::new();
        let mut bs = section(Target::Bs, &[Lock::Locked, Lock::NoSignal], 1_700_000_000);
        bs.listings_refreshed_at = Some(1_700_000_100);
        bs.results[0].tsid = Some(0x4011);
        bs.results[0].lock_page = Some([0x35, 0x00, 0x7c]);
        bs.results[0].services.push(Service {
            service_id: 0x0401,
            service_name: "NHK BS".to_string(),
            provider_name: Some("NHK".to_string()),
            now_title: Some("News 7".to_string()),
            now_start: Some(1_700_000_000),
            now_end: Some(1_700_003_600),
            now_desc: Some("The evening news.".to_string()),
            now_desc_long: Some("Headlines / Weather / Sport".to_string()),
            pmt_pid: Some(0x0401),
            video_pid: Some(0x0111),
            audio_pid: Some(0x0112),
            thumb: None,
            on_this_ts: false,
            home_tsid: Some(0x4971),
            original_network_id: Some(4),
            home_known: true,
        });
        store.replace(Target::Bs, bs);
        store.replace(
            Target::Terrestrial,
            section(Target::Terrestrial, &[Lock::Locked], 1_700_000_200),
        );
        store.save(&path).expect("save");
        let loaded = Store::load(&path).expect("load");
        assert_eq!(loaded.section(Target::Bs).expect("bs").results.len(), 2);
        assert_eq!(
            loaded.section(Target::Bs).expect("bs").results[0]
                .services
                .first()
                .expect("service")
                .service_name,
            "NHK BS"
        );
        assert_eq!(
            loaded.section(Target::Bs).expect("bs").results[0].tsid,
            Some(0x4011)
        );
        assert_eq!(
            loaded.section(Target::Bs).expect("bs").results[0].lock_page,
            Some([0x35, 0x00, 0x7c])
        );
        assert_eq!(
            loaded.section(Target::Bs).expect("bs").scanned_at,
            Some(1_700_000_000)
        );
        assert_eq!(
            loaded
                .section(Target::Bs)
                .expect("bs")
                .listings_refreshed_at,
            Some(1_700_000_100)
        );
        let service = loaded.section(Target::Bs).expect("bs").results[0]
            .services
            .first()
            .expect("service");
        /* [ENRICH] The present-event window and the PIDs persist. */
        assert_eq!(service.now_start, Some(1_700_000_000));
        assert_eq!(service.now_end, Some(1_700_003_600));
        /* [ENRICH2] Both descriptions survive save/load. */
        assert_eq!(service.now_desc.as_deref(), Some("The evening news."));
        assert_eq!(
            service.now_desc_long.as_deref(),
            Some("Headlines / Weather / Sport")
        );
        assert_eq!(service.video_pid, Some(0x0111));
        assert_eq!(service.pmt_pid, Some(0x0401));
        /* [AUDIOPID] The field the recorder's PID filter reads survives the
         * store; before this it was written by nobody and reloaded as None. */
        assert_eq!(service.audio_pid, Some(0x0112));
        /* [GUIDE-SI-KEY] The SDT home identity now survives a restart; before
         * this it was only in the FFI record and the guide had nothing to
         * re-key against. */
        assert_eq!(service.home_tsid, Some(0x4971));
        assert_eq!(service.original_network_id, Some(4));
        assert!(service.home_known);
        assert!(!service.on_this_ts);
        assert!(loaded.section(Target::Cs).is_none());
        let _ = std::fs::remove_file(&path);
    }

    /// [ENRICH] A still on disk becomes the service's `thumb` when the store
    /// is reloaded, even though the stored service carried a null one; delete
    /// the file and the next load drops the URL again. The name is always the
    /// service key, never a stored string.
    #[test]
    fn a_reload_derives_the_thumb_url_from_the_service_key() {
        let root = std::env::temp_dir().join(format!(
            "xit-enrich-thumbs-{}-{}",
            std::process::id(),
            now_unix()
        ));
        let thumbs = root.join("thumbs");
        std::fs::create_dir_all(&thumbs).expect("thumbs dir");
        let path = root.join("store.json");
        let mut store = Store::new();
        store.set_thumbs_dir(thumbs.clone());
        let mut bs = section(Target::Bs, &[Lock::Locked], 1_700_000_000);
        bs.results[0].freq_hz = 11_727_480_000;
        bs.results[0].services.push(Service {
            service_id: 0x0401,
            service_name: "NHK BS".to_string(),
            provider_name: None,
            now_title: None,
            now_start: None,
            now_end: None,
            now_desc: None,
            now_desc_long: None,
            pmt_pid: None,
            video_pid: None,
            audio_pid: None,
            thumb: None,
            on_this_ts: false,
            home_tsid: Some(0x4971),
            original_network_id: Some(4),
            home_known: true,
        });
        store.replace(Target::Bs, bs);
        store.save(&path).expect("save");

        let still = crate::thumbs::file_for(&thumbs, "isdb-s", 11_727_480_000, 0x0401);
        std::fs::write(&still, [0xFFu8, 0xD8, 0xFF, 0xE0]).expect("still");
        let loaded = Store::load(&path).expect("load");
        assert_eq!(
            loaded.section(Target::Bs).expect("bs").results[0].services[0].thumb,
            Some("/thumbs/isdb-s-11727480000-1025.jpg".to_string())
        );

        std::fs::remove_file(&still).expect("remove the still");
        let loaded = Store::load(&path).expect("load again");
        assert_eq!(
            loaded.section(Target::Bs).expect("bs").results[0].services[0].thumb,
            None
        );
        let _ = std::fs::remove_dir_all(&root);
    }

    /// [FIX7] The C core now decodes ARIB STD-B24 service names to UTF-8, so
    /// the ABI's fixed char array is valid UTF-8 and reaches the JSON as the
    /// real name. Before FIX7 the same field held `7C C6 EC D3 44 2B 46 7C`,
    /// which is not UTF-8: the runner's JSON was invalid and this conversion
    /// produced replacement characters.
    #[test]
    fn an_arib_service_name_arrives_as_utf8() {
        let mut record = xit_sys::ServiceRecord::empty();
        record.service_id = 0x0429;
        let name = "テレビ朝日".as_bytes();
        record.service_name[..name.len()].copy_from_slice(name);
        let services = Service::from_records(&[record]);
        assert_eq!(services.len(), 1);
        assert_eq!(services[0].service_name, "テレビ朝日");
        assert_eq!(services[0].service_id, 0x0429);

        let mut row = row(Target::Terrestrial, 0, Lock::Locked);
        row.services = services;
        let json = row_json(&row);
        assert!(json.contains("\"service_name\":\"テレビ朝日\""), "{json}");
        assert!(std::str::from_utf8(json.as_bytes()).is_ok());
    }

    /// [ENRICHLIVE] The still grabber selects services by their PMT/video
    /// PIDs, and both come from the PMT the live collector now parses (they
    /// used to be zero because the device AES prefix hid the ES loop). This
    /// pins the record -> service -> live-merge path that re-opens the thumb
    /// gate for the tuned service: with no PID the refresh/live grabber
    /// returns before it starts a stream, which is the "zero thumbs" half of
    /// the live incident. [AUDIOPID] The same PMT walk names the audio PID,
    /// which the recorder's service filter needs; it merges by the same rule.
    #[test]
    fn the_live_merge_fills_the_pids_the_thumb_grabber_needs() {
        let mut record = xit_sys::ServiceRecord::empty();
        record.service_id = 0x0418;
        record.service_name[..4].copy_from_slice(b"TBS1");
        record.pmt_pid = 0x0101;
        record.video_pid = 0x0111;
        record.audio_pid = 0x0112;
        record.have_now = 1;
        record.start_time = 1_794_538_500;
        record.duration = 7_200;
        record.now_title[..1].copy_from_slice(b"T");

        let live = Service::from_records(&[record]);
        assert_eq!(live.len(), 1);
        assert_eq!(live[0].pmt_pid, Some(0x0101));
        assert_eq!(live[0].video_pid, Some(0x0111));
        assert_eq!(live[0].audio_pid, Some(0x0112));

        let mut stored = row(Target::Terrestrial, 0, Lock::Locked);
        stored.services.push(Service {
            service_id: 0x0418,
            service_name: "TBS1".to_string(),
            provider_name: None,
            now_title: None,
            now_start: None,
            now_end: None,
            now_desc: None,
            now_desc_long: None,
            pmt_pid: None,
            video_pid: None,
            audio_pid: None,
            thumb: None,
            on_this_ts: false,
            home_tsid: None,
            original_network_id: None,
            home_known: false,
        });
        assert!(stored.services[0].merge_now(&live[0]));
        assert_eq!(stored.services[0].video_pid, Some(0x0111));
        assert_eq!(stored.services[0].audio_pid, Some(0x0112));
        assert_eq!(stored.services[0].pmt_pid, Some(0x0101));
        assert_eq!(stored.services[0].now_title.as_deref(), Some("T"));
        /* The grabber's guard: at least one selectable PID. */
        assert!(stored
            .services
            .iter()
            .any(|service| service.video_pid.is_some()));
    }

    /// [ENRICH2] The ABI strings reach the row as UTF-8, the JSON carries
    /// both fields, and the live merge replaces them when the present event
    /// changes (including back to null) while filling a late description for
    /// the same event.
    #[test]
    fn descriptions_flow_from_the_record_through_json_and_merge_by_event() {
        let mut record = xit_sys::ServiceRecord::empty();
        record.service_id = 0x0429;
        record.have_now = 1;
        record.start_time = 1_794_513_300;
        record.duration = 11_100;
        record.now_title[..1].copy_from_slice(b"T");
        let desc = "Short 説明".as_bytes();
        record.now_desc[..desc.len()].copy_from_slice(desc);
        let long = "Item one / Item two".as_bytes();
        record.now_desc_long[..long.len()].copy_from_slice(long);

        let services = Service::from_records(&[record]);
        assert_eq!(services.len(), 1);
        assert_eq!(services[0].now_desc.as_deref(), Some("Short 説明"));
        assert_eq!(
            services[0].now_desc_long.as_deref(),
            Some("Item one / Item two")
        );

        let mut row = row(Target::Terrestrial, 0, Lock::Locked);
        row.services = services;
        let json = row_json(&row);
        assert!(json.contains("\"now_desc\":\"Short 説明\""), "{json}");
        assert!(
            json.contains("\"now_desc_long\":\"Item one / Item two\""),
            "{json}"
        );

        /* A new present event with no descriptions clears the old ones. */
        let mut stored = row.services[0].clone();
        let mut fresh = stored.clone();
        fresh.now_start = Some(1_794_524_400);
        fresh.now_end = Some(1_794_531_300);
        fresh.now_desc = None;
        fresh.now_desc_long = None;
        assert!(stored.merge_now(&fresh));
        assert_eq!(stored.now_desc, None);
        assert_eq!(stored.now_desc_long, None);
        assert_eq!(stored.now_start, Some(1_794_524_400));

        /* The same event may gain a description later. */
        let mut fresh = stored.clone();
        fresh.now_desc = Some("late text".to_string());
        fresh.now_desc_long = Some("late long".to_string());
        assert!(stored.merge_now(&fresh));
        assert_eq!(stored.now_desc.as_deref(), Some("late text"));
        assert_eq!(stored.now_desc_long.as_deref(), Some("late long"));
    }

    #[test]
    fn a_fresh_scan_replaces_only_its_target() {
        let mut store = Store::new();
        store.replace(Target::Bs, section(Target::Bs, &[Lock::Locked], 10));
        store.replace(Target::Cs, section(Target::Cs, &[Lock::Locked], 20));
        store.replace(
            Target::Bs,
            section(Target::Bs, &[Lock::NoSignal, Lock::Locked], 30),
        );
        assert_eq!(store.section(Target::Bs).expect("bs").results.len(), 2);
        assert_eq!(store.section(Target::Bs).expect("bs").scanned_at, Some(30));
        assert_eq!(store.section(Target::Cs).expect("cs").scanned_at, Some(20));
        assert!(store.section(Target::Terrestrial).is_none());
    }

    #[test]
    fn a_corrupt_store_is_an_error_not_a_panic() {
        let path = temp_path("corrupt.json");
        std::fs::write(&path, "{not json").expect("write");
        assert!(Store::load(&path).is_err());
        std::fs::write(&path, "{\"targets\":{\"bs\":{\"results\":[{}]}}}").expect("write");
        assert!(Store::load(&path).is_err());
        let _ = std::fs::remove_file(&path);
    }

    #[test]
    fn a_missing_store_is_empty() {
        let path = temp_path("missing.json");
        let _ = std::fs::remove_file(&path);
        let store = Store::load(&path).expect("missing is not an error");
        assert!(store.section(Target::Terrestrial).is_none());
    }

    #[test]
    fn freshness_uses_refresh_then_scan_time() {
        let mut store = Store::new();
        let mut bs = section(Target::Bs, &[Lock::Locked], 1_000);
        bs.listings_refreshed_at = Some(2_000);
        store.replace(Target::Bs, bs);
        assert!(store.is_fresh(Target::Bs, 2_100, 1_000));
        assert!(!store.is_fresh(Target::Bs, 3_100, 1_000));
        assert!(!store.is_fresh(Target::Cs, 2_100, 1_000));
    }

    #[test]
    fn a_refresh_only_tunes_the_stored_locked_set() {
        let section = section(
            Target::Bs,
            &[Lock::Locked, Lock::NoSignal, Lock::Stale, Lock::Error],
            0,
        );
        assert_eq!(section.refreshable_indices(), vec![0]);
    }

    /// [GHOSTDEDUP] One service record for the placement tests.
    fn placed_service(service_id: u16, name: &str, on_this_ts: bool, home: Option<u16>) -> Service {
        Service {
            service_id,
            service_name: name.to_string(),
            provider_name: None,
            now_title: None,
            now_start: None,
            now_end: None,
            now_desc: None,
            now_desc_long: None,
            pmt_pid: on_this_ts.then_some(0x0100 + service_id),
            video_pid: on_this_ts.then_some(0x0111),
            audio_pid: None,
            thumb: None,
            on_this_ts,
            home_tsid: home,
            original_network_id: Some(4),
            home_known: home.is_some(),
        }
    }

    /// The plan entry whose curated table TSID is `tsid`.
    fn plan_by_tsid(tsid: u16) -> (u32, u64) {
        for index in 0..Target::Bs.plan_count() {
            if xit_sys::scan_plan_tsid(xit_sys::SCAN_TARGET_BS, index) == Some(tsid) {
                let entry =
                    xit_sys::scan_target_plan(xit_sys::SCAN_TARGET_BS, index).expect("plan entry");
                return (index, entry.freq_hz);
            }
        }
        panic!("tsid {tsid:#x} is not in the curated satellite table");
    }

    fn ids(row: &Row) -> Vec<u16> {
        let mut ids: Vec<u16> = row.services.iter().map(|s| s.service_id).collect();
        ids.sort_unstable();
        ids
    }

    /// [GHOSTDEDUP] A scan of two BS transponders where each SDT-other section
    /// mentions the other transponder's service and a third service whose home
    /// transponder was never captured. Every service ends up exactly once, at
    /// its home frequency; the never-visited home gets a no_signal row.
    #[test]
    fn sdt_other_mentions_land_once_on_their_home_frequency() {
        let (i0, f0) = plan_by_tsid(0x4011);
        let (i1, f1) = plan_by_tsid(0x4030);
        let (i2, f2) = plan_by_tsid(0x4090);
        let mut bs = Section {
            results: vec![
                row(Target::Bs, i0, Lock::Locked),
                row(Target::Bs, i1, Lock::Locked),
            ],
            scanned_at: Some(1_700_000_000),
            listings_refreshed_at: None,
        };
        bs.results[0].tsid = Some(0x4011);
        bs.results[1].tsid = Some(0x4030);
        assert_eq!(bs.results[0].freq_hz, f0);
        assert_eq!(bs.results[1].freq_hz, f1);
        bs.results[0].services = vec![
            placed_service(10, "home A", true, Some(0x4011)),
            placed_service(20, "mention B", false, Some(0x4030)),
            placed_service(30, "mention C", false, Some(0x4090)),
        ];
        bs.results[1].services = vec![
            placed_service(20, "home B", true, Some(0x4030)),
            placed_service(10, "mention A", false, Some(0x4011)),
        ];

        let stats = bs.place_services(Target::Bs);
        assert_eq!(stats.unplaced, 0);
        assert_eq!(stats.moved, 3);
        assert_eq!(bs.results.len(), 3, "the never-visited home row is created");
        assert_eq!(ids(&bs.results[0]), vec![10]);
        assert_eq!(ids(&bs.results[1]), vec![20]);
        let home_c = bs
            .results
            .iter()
            .find(|row| row.freq_hz == f2)
            .expect("home C row");
        assert_eq!(ids(home_c), vec![30]);
        assert_eq!(home_c.tsid, Some(0x4090));
        assert_eq!(home_c.lock, Lock::NoSignal);
        let total: usize = bs.results.iter().map(|row| row.services.len()).sum();
        assert_eq!(total, 3, "three real services, three entries");
    }

    /// [GHOSTDEDUP] A device-framed mention whose opaque prefix hid the home
    /// TSID is dropped and counted, never stored on the visited frequency.
    #[test]
    fn a_mention_without_a_home_identity_is_not_stored() {
        let (i0, _) = plan_by_tsid(0x4011);
        let mut bs = Section {
            results: vec![row(Target::Bs, i0, Lock::Locked)],
            scanned_at: Some(1),
            listings_refreshed_at: None,
        };
        bs.results[0].tsid = Some(0x4011);
        bs.results[0]
            .services
            .push(placed_service(99, "ghost", false, None));
        let stats = bs.place_services(Target::Bs);
        assert_eq!(stats.unplaced, 1);
        assert!(bs.results[0].services.is_empty());
    }

    /// [GHOSTDEDUP] A refresh capture of one transponder places a new mention
    /// on its home row instead of the tuned one.
    #[test]
    fn a_refresh_mention_updates_its_home_row() {
        let (i0, f0) = plan_by_tsid(0x4011);
        let (_, f2) = plan_by_tsid(0x4090);
        let mut store = Store::new();
        let mut bs = Section {
            results: vec![row(Target::Bs, i0, Lock::Locked)],
            scanned_at: Some(1),
            listings_refreshed_at: None,
        };
        bs.results[0].tsid = Some(0x4011);
        store.replace(Target::Bs, bs);
        let stats = store.merge_placed_services(
            Target::Bs,
            f0,
            &[placed_service(30, "mention C", false, Some(0x4090))],
        );
        assert!(stats.changed);
        assert_eq!(stats.unplaced, 0);
        let section = store.section(Target::Bs).expect("bs");
        let home = section
            .results
            .iter()
            .find(|row| row.freq_hz == f2)
            .expect("home row created");
        assert_eq!(ids(home), vec![30]);
        assert!(section
            .results
            .iter()
            .find(|row| row.freq_hz == f0)
            .expect("visited row")
            .services
            .is_empty());
    }

    /// [GHOSTDEDUP] Store-load migration: the same service id on three
    /// frequencies collapses to the one entry with home evidence (PMT/video
    /// pid, a present event); the bare mentions disappear with no rescan.
    #[test]
    fn loading_a_ghosted_store_keeps_one_home_entry() {
        let path = temp_path("ghostdedup-load.json");
        let (i0, f0) = plan_by_tsid(0x4011);
        let (i1, f1) = plan_by_tsid(0x4030);
        let (i2, f2) = plan_by_tsid(0x4090);
        let mut store = Store::new();
        let mut rows: Vec<Row> = vec![
            row(Target::Bs, i0, Lock::Locked),
            row(Target::Bs, i1, Lock::Locked),
            row(Target::Bs, i2, Lock::NoSignal),
        ];
        assert_eq!(
            (rows[0].freq_hz, rows[1].freq_hz, rows[2].freq_hz),
            (f0, f1, f2)
        );
        let mut home = placed_service(0x00A1, "BS-TBS", true, Some(0x4011));
        home.now_title = Some("News".to_string());
        home.now_start = Some(1_700_000_000);
        rows[0].services.push(home);
        rows[1]
            .services
            .push(placed_service(0x00A1, "BS-TBS ghost", false, None));
        rows[2]
            .services
            .push(placed_service(0x00A1, "BS-TBS ghost", false, None));
        store.replace(
            Target::Bs,
            Section {
                results: rows,
                scanned_at: Some(1),
                listings_refreshed_at: None,
            },
        );
        store.save(&path).expect("save");
        let (loaded, stats) = Store::load_with_report(&path).expect("load");
        assert_eq!(stats.collapsed, 2);
        let section = loaded.section(Target::Bs).expect("bs");
        let total: usize = section.results.iter().map(|row| row.services.len()).sum();
        assert_eq!(total, 1);
        let home = section
            .results
            .iter()
            .find(|row| row.freq_hz == f0)
            .expect("home row");
        assert_eq!(ids(home), vec![0x00A1]);
        assert_eq!(home.services[0].service_name, "BS-TBS");
        assert_eq!(home.services[0].now_title.as_deref(), Some("News"));
        let _ = std::fs::remove_file(&path);
    }

    /// [GHOSTDEDUP] A real-data ghosted store: three BS rows built from the
    /// 2026-11-17 BS-1 capture (123 entries for 43 unique service ids, because
    /// each row also stored the other transponders' SDT-other mentions). Load
    /// collapses it to 43 entries before any request is served.
    #[test]
    fn the_real_ghosted_bs_store_collapses_on_load() {
        let path = Path::new(env!("CARGO_MANIFEST_DIR")).join("tests/fixtures/ghostdedup-bs3.json");
        let (store, stats) = Store::load_with_report(&path).expect("load the ghosted store");
        let section = store.section(Target::Bs).expect("bs section");
        let total: usize = section.results.iter().map(|row| row.services.len()).sum();
        let mut ids: Vec<u16> = section
            .results
            .iter()
            .flat_map(|row| row.services.iter().map(|service| service.service_id))
            .collect();
        ids.sort_unstable();
        ids.dedup();
        println!(
            "ghostdedup real fixture: before 123 entr(ies), after {} ({} unique), collapsed {}",
            total,
            ids.len(),
            stats.collapsed
        );
        assert_eq!(stats.collapsed, 80);
        assert_eq!(total, 43);
        assert_eq!(ids.len(), 43, "one entry per real service id");
        let home_rows = section
            .results
            .iter()
            .filter(|row| row.lock == Lock::Locked)
            .count();
        assert_eq!(home_rows, 3);
        // The ten services whose home is one of the captured transponders keep
        // their home row's PMT/now evidence; no ghost entry outranked them.
        let with_pmt = section
            .results
            .iter()
            .flat_map(|row| row.services.iter())
            .filter(|service| service.pmt_pid.is_some())
            .count();
        assert_eq!(with_pmt, 10);
    }

    /// [MIRRORV2-AMEND] The guide collapse must get the home mux identity from
    /// the SDT header already on the service record, not from the visited
    /// frequency; a record without the header yields `None` (the documented
    /// fallback).
    #[test]
    fn home_identity_reads_the_sdt_header_from_the_service_record() {
        let mut store = Store::new();
        let mut r = row(Target::Terrestrial, 0, Lock::Locked);
        let freq = r.freq_hz;
        r.services = vec![
            placed_service(1056, "Fuji", true, Some(32740)),
            placed_service(1057, "Fuji", true, Some(32740)),
            placed_service(1060, "Fuji temp", true, None),
            placed_service(1061, "Fuji temp 2", true, None),
        ];
        store.replace(
            Target::Terrestrial,
            Section {
                results: vec![r],
                ..Default::default()
            },
        );
        assert_eq!(store.home_identity("isdb-t", freq, 1056), Some((4, 32740)));
        assert_eq!(store.home_identity("isdb-t", freq, 1057), Some((4, 32740)));
        assert_eq!(store.home_identity("isdb-t", freq, 1060), None);
        assert_eq!(store.home_identity("isdb-t", freq, 9999), None);
    }

    #[test]
    fn the_job_document_tracks_targets_and_progress() {
        let mut job = Job::scan(vec![Target::Terrestrial, Target::Bs]);
        assert_eq!(job.current_target(), Some(Target::Terrestrial));
        assert_eq!(job.progress_for(Target::Bs).expect("bs").total, 12);
        job.advance();
        assert!(job
            .to_json()
            .contains("\"target\":\"terrestrial\",\"done\":1,\"total\":40"));
        assert!(job.next_target());
        assert_eq!(job.current_target(), Some(Target::Bs));
        assert!(!job.next_target());
        assert_eq!(job.phase, JobPhase::Done);
        assert!(job.to_json().contains("\"state\":\"done\""));
    }
}
