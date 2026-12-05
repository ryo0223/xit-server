//! [EPG] The guide store: EIT schedule events keyed by the SI triple
//! `(onid, tsid, service_id)`, persisted beside the scan store
//! (`--guide-store`, default `./xit-guide.json`).
//!
//! # Merge rules
//!
//! - [GUIDE-SI-KEY] a service is identified by its home SI identity
//!   `(original_network_id, transport_stream_id, service_id)`, carried on
//!   every schedule event from the EIT section header. `band`/`freq_hz` stay
//!   as the home tuning coordinates, not as identity: the same service seen on
//!   a ghost frequency is the same service;
//! - a legacy store (written before the triple, with no identity) is re-keyed
//!   at load from the scan store's home identity. Only services the scan store
//!   never saw keep the `(band, freq_hz)` fallback; a later capture upgrades
//!   such a row in place instead of duplicating it;
//! - identity inside one service is (event_id, start_time), so the same event
//!   id on two days is two events;
//! - [GUIDE-VERSION] a re-seen event whose EIT version_number is OLDER than
//!   the stored one is ignored; the same or a newer version merges
//!   field-wise, and a copy that omits a descriptor never erases text;
//! - a sub-service event that shares (freq_hz, event_id, start_time) with a
//!   titled event on another service of the same mux inherits that title;
//! - an event that ended more than one hour ago is pruned; events starting
//!   more than eight days from now are outside the horizon;
//! - [GUIDE-TTL] a service not seen for 14 days expires at load, with its
//!   events. A reservation is a separate document and is never deleted.
//!
//! A per-service coverage record survives pruning: it is the honest answer to
//! "when did this service's guide last change?" even after every event it had
//! expired. `last_seen` is the provenance the 14-day rule uses.

use crate::json::{self, Value};
use std::collections::{HashMap, HashSet};
use std::fs;
use std::io::Write as _;
use std::path::Path;

/// The store document version.
pub const STORE_VERSION: u64 = 1;
/// The brief's horizon: eight days from `now`.
pub const HORIZON_SECS: u64 = 8 * 86400;
/// The brief's prune rule: an event that ended longer ago than this is gone.
pub const PRUNE_AFTER_END_SECS: u64 = 3600;
/// [GUIDE-TTL] A service that no capture has seen for this long expires from
/// the guide at load. Generous enough for a single-tuner box that cannot visit
/// every mux daily, short enough to bound the store deterministically.
pub const SERVICE_TTL_SECS: u64 = 14 * 86400;

/// [GUIDELOAD] The largest store document the loader will read, bytes. The
/// live store of 2026-11-17 was 1,187,159 bytes (3,917 events, 73 services);
/// this is ~50x headroom, and it turns a hostile file into a startup error
/// instead of an unbounded parse. The parse is linear, so the byte budget is
/// also a time budget.
pub const MAX_STORE_BYTES: u64 = 64 * 1024 * 1024;
/// [GUIDELOAD] The largest number of coverage entries a store may carry.
pub const MAX_STORE_COVERAGE: usize = 20_000;
/// [GUIDELOAD] The largest number of events a store may carry.
pub const MAX_STORE_EVENTS: usize = 200_000;

/// [GUIDELOAD] The loader's admission budgets. Tests inject small values to
/// prove every refusal path without writing a 64 MiB file.
#[derive(Clone, Copy, Debug)]
struct LoadLimits {
    bytes: u64,
    coverage: usize,
    events: usize,
}

impl LoadLimits {
    const DEFAULT: LoadLimits = LoadLimits {
        bytes: MAX_STORE_BYTES,
        coverage: MAX_STORE_COVERAGE,
        events: MAX_STORE_EVENTS,
    };
}

/// One content descriptor (tag 0x54) as the UI renders it.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct Genre {
    pub level1: u8,
    pub level2: u8,
    pub user: u8,
}

/// One guide event. [GUIDE-SI-KEY] `onid`/`tsid` are the home SI identity
/// carried from the EIT section; `band`/`freq_hz` are the home tuning
/// coordinates. A zero `tsid` means the store has no identity for the row yet
/// (a legacy row the scan store could not place), and the legacy
/// `(band, freq_hz)` pseudo-mux is the fallback.
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct Event {
    pub band: String,
    pub freq_hz: u64,
    pub onid: u16,
    pub tsid: u16,
    pub service_id: u16,
    pub event_id: u16,
    pub start: u64,
    pub duration: u64,
    /// [GUIDE-VERSION] The EIT version_number and table id the row was
    /// decoded from. The version is scoped to one table.
    pub version: u8,
    pub table_id: u8,
    pub title: String,
    pub desc: String,
    pub desc_long: String,
    pub genre: Option<Genre>,
}

impl Event {
    /// The end of the window, never before its start. Saturating so a
    /// pathological `start`/`duration` pair cannot overflow a debug build
    /// (which would panic the startup prune). A parsed store bounds both at
    /// `i64::MAX`, but `Event` is public and `merge` takes callers' rows.
    pub fn end(&self) -> u64 {
        self.start.saturating_add(self.duration)
    }

    /// True when two known TSIDs are the same mux. An ONID of 0 is an
    /// explicit unknown (a legacy scan store); it must not split one service
    /// into two rows once the other side learns the network id.
    fn same_si(&self, other: &Event) -> bool {
        if self.tsid == 0 || other.tsid == 0 || self.tsid != other.tsid {
            return false;
        }
        if self.onid != 0 && other.onid != 0 {
            return self.onid == other.onid;
        }
        self.band == other.band
    }

    /// True when both rows fall back to the same `(band, freq_hz)` pseudo-mux.
    fn same_legacy_mux(&self, other: &Event) -> bool {
        self.band == other.band && self.freq_hz == other.freq_hz
    }

    /// The write-path identity. Identity is the SI triple + event + start.
    ///
    /// One side may still be a legacy row (`tsid == 0`): it matches the other
    /// side by band when both name the same service/event/start, so the first
    /// capture after a migration upgrades that row in place instead of
    /// inserting a duplicate. Two rows that both lack identity must still
    /// agree on frequency, which is the old store's mux discrimination.
    fn same_identity(&self, other: &Event) -> bool {
        if self.service_id != other.service_id
            || self.event_id != other.event_id
            || self.start != other.start
        {
            return false;
        }
        if self.tsid != 0 && other.tsid != 0 {
            return self.same_si(other);
        }
        if self.tsid != 0 || other.tsid != 0 {
            return self.band == other.band
                && crate::scan::Target::of_tune(&self.band, self.freq_hz)
                    == crate::scan::Target::of_tune(&other.band, other.freq_hz);
        }
        self.same_legacy_mux(other)
    }

    /// The canonical service key for expiry/dedupe. `onid` 0 is still an SI
    /// key when the TSID is known; the band disambiguates a 0-ONID row from
    /// another band's identical TSID.
    fn service_key(&self) -> ServiceKey {
        if self.tsid != 0 {
            if self.onid != 0 {
                ServiceKey::Si(self.onid, self.tsid, self.service_id)
            } else {
                ServiceKey::BandTsid(self.band.clone(), self.tsid, self.service_id)
            }
        } else {
            ServiceKey::Legacy(self.band.clone(), self.freq_hz, self.service_id)
        }
    }

    fn event_key(&self) -> EventKey {
        EventKey {
            service: self.service_key(),
            event_id: self.event_id,
            start: self.start,
        }
    }

    /// True when [from, to) touches this event's window.
    pub fn overlaps(&self, from: u64, to: u64) -> bool {
        self.start < to && self.end() >= from
    }
}

/// [GUIDE-SI-KEY] A service's canonical identity. The SI triple is the write
/// path's key; the two fallbacks exist only for rows the store could not place
/// and are never invented for a new capture.
#[derive(Clone, Debug, Eq, Hash, PartialEq)]
enum ServiceKey {
    Si(u16, u16, u16),
    BandTsid(String, u16, u16),
    Legacy(String, u64, u16),
}

#[derive(Clone, Debug, Eq, Hash, PartialEq)]
struct EventKey {
    service: ServiceKey,
    event_id: u16,
    start: u64,
}

/// What the store knows about one service's schedule.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub struct Coverage {
    /// The earliest stored event start, seconds.
    pub first_event: Option<u64>,
    /// The latest stored event end, seconds.
    pub last_event: Option<u64>,
    /// When a capture or live poll last merged events for this service.
    pub updated_at: Option<u64>,
}

#[derive(Clone, Debug, Eq, PartialEq)]
struct ServiceCoverage {
    band: String,
    freq_hz: u64,
    onid: u16,
    tsid: u16,
    service_id: u16,
    updated_at: u64,
    /// [GUIDE-TTL] The last capture/live merge that saw this service. A legacy
    /// record gets the store's load time as its migration default.
    last_seen: u64,
}

impl ServiceCoverage {
    fn service_key(&self) -> ServiceKey {
        if self.tsid != 0 {
            if self.onid != 0 {
                ServiceKey::Si(self.onid, self.tsid, self.service_id)
            } else {
                ServiceKey::BandTsid(self.band.clone(), self.tsid, self.service_id)
            }
        } else {
            ServiceKey::Legacy(self.band.clone(), self.freq_hz, self.service_id)
        }
    }

    /// The coverage entry a fresh event updates: the SI identity when both
    /// sides know one, band+identity when one side is mid-migration, and the
    /// old frequency rule only when neither knows a TSID.
    fn matches(&self, event: &Event) -> bool {
        if self.service_id != event.service_id || self.band != event.band {
            return false;
        }
        if self.tsid != 0 && event.tsid != 0 {
            if self.tsid != event.tsid {
                return false;
            }
            if self.onid != 0 && event.onid != 0 {
                return self.onid == event.onid;
            }
            return true;
        }
        if self.tsid != 0 || event.tsid != 0 {
            return crate::scan::Target::of_tune(&self.band, self.freq_hz)
                == crate::scan::Target::of_tune(&event.band, event.freq_hz);
        }
        self.freq_hz == event.freq_hz
    }
}

/// [GHOSTDEDUP] One service's home identity: the single frequency the scan
/// store assigns it, plus the SDT/EIT SI identity when the capture recovered
/// one. `onid`/`tsid` are 0 when they are not known.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub struct Home {
    pub freq_hz: u64,
    pub onid: u16,
    pub tsid: u16,
}

/// [GHOSTDEDUP] (target, service_id) -> the service's home identity. The key
/// names the scan target (terrestrial/bs/cs) because BS and CS share the
/// "isdb-s" band.
pub type HomeMap = HashMap<(crate::scan::Target, u16), Home>;

/// The home identity of one service, if the scan store knows it.
fn home_for(homes: &HomeMap, band: &str, freq_hz: u64, service_id: u16) -> Option<Home> {
    homes
        .get(&(crate::scan::Target::of_tune(band, freq_hz), service_id))
        .copied()
}

/// [GHOSTDEDUP] What the guide load migration changed.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub struct MigrationReport {
    /// Services whose events were split over more than one frequency.
    pub groups: usize,
    /// Events moved from a ghost frequency to the home one.
    pub events_moved: usize,
    /// Events dropped because the home already had that event id.
    pub events_dropped: usize,
    /// Duplicate coverage records collapsed.
    pub coverage_collapsed: usize,
    /// [GUIDE-SI-KEY] Events that gained an SI identity at load.
    pub events_rekeyed: usize,
    /// [GUIDE-SI-KEY] Coverage records that gained an SI identity at load.
    pub services_rekeyed: usize,
    /// [GUIDE-SI-KEY] Duplicate events merged after re-keying.
    pub events_merged: usize,
    /// [GUIDE-TTL] Legacy coverage records whose `last_seen` defaulted to the
    /// store's load time.
    pub last_seen_initialized: usize,
    /// [GUIDE-TTL] Services (and their events) expired at load.
    pub services_expired: usize,
    pub events_expired: usize,
}

impl MigrationReport {
    /// True when the load changed the document and it should be rewritten.
    pub fn changed(&self) -> bool {
        self.events_moved != 0
            || self.events_dropped != 0
            || self.coverage_collapsed != 0
            || self.events_rekeyed != 0
            || self.services_rekeyed != 0
            || self.events_merged != 0
            || self.last_seen_initialized != 0
            || self.services_expired != 0
            || self.events_expired != 0
    }
}

/// The persisted guide.
#[derive(Clone, Debug, Default)]
pub struct Store {
    events: Vec<Event>,
    coverage: Vec<ServiceCoverage>,
    updated_at: u64,
    /// [T6] Unix seconds of the last completed idle-only automatic 8-day guide
    /// refresh (`None` before the first cadence run or in legacy stores).
    pub last_auto_refresh: Option<u64>,
}

/// [TITLEFIX] One re-seen copy merged into the stored one without letting a
/// copy that omits a descriptor erase text an earlier copy carried.
///
/// A schedule event is broadcast in more than one table copy: the near-day
/// table (0x50..0x57) carries the short_event_descriptor (0x4D), while the
/// far-horizon copy of the same event (0x58..0x5F) can carry only the
/// extended descriptor (0x4E) -- and a sub-service's copy may carry only the
/// event header plus its 0xD6 sharing reference. The old unconditional
/// replace therefore erased the title on the copy that arrived last (the
/// observed ~30% primary loss). A non-empty corrected value still wins; only
/// empty text (and an absent genre) is inherited from the stored copy.
fn merged_event_text(stored: &Event, fresh: &Event) -> Event {
    let mut merged = fresh.clone();

    if merged.title.is_empty() {
        merged.title = stored.title.clone();
    }
    if merged.desc.is_empty() {
        merged.desc = stored.desc.clone();
    }
    if merged.desc_long.is_empty() {
        merged.desc_long = stored.desc_long.clone();
    }
    if merged.genre.is_none() {
        merged.genre = stored.genre;
    }
    merged
}

/// [TITLEFIX] The cross-service fill for one merge batch.
///
/// A broadcaster sends a sub-service's schedule as title-less event headers:
/// 0xD6 references the primary service and the shared event id, but no
/// 0x4D/0x4E text. The shared `(event_id, start)` is the simulcast
/// convention, so an untitled event inherits the title of a titled event on
/// another service of the same mux (band + frequency). The search covers the
/// whole store, not only this batch: the titled copy and the skeleton copy can
/// arrive in either order, and the C ring may only re-send the one that
/// changed. It never crosses a mux and never invents a title when no titled
/// twin exists.
fn fill_shared_titles(store: &mut Store, touched: &[(String, u64, u16)]) -> bool {
    let muxes: HashSet<(&str, u64)> = touched
        .iter()
        .map(|(band, freq_hz, _service)| (band.as_str(), *freq_hz))
        .collect();
    let mut titled: HashMap<(&str, u64, u16, u64), usize> = HashMap::new();

    for (index, event) in store.events.iter().enumerate() {
        if event.title.is_empty() || !muxes.contains(&(event.band.as_str(), event.freq_hz)) {
            continue;
        }
        titled
            .entry((
                event.band.as_str(),
                event.freq_hz,
                event.event_id,
                event.start,
            ))
            .or_insert(index);
    }
    if titled.is_empty() {
        return false;
    }

    let mut fills: Vec<(usize, String)> = Vec::new();
    for (index, event) in store.events.iter().enumerate() {
        if !event.title.is_empty() || !muxes.contains(&(event.band.as_str(), event.freq_hz)) {
            continue;
        }
        if let Some(&twin) = titled.get(&(
            event.band.as_str(),
            event.freq_hz,
            event.event_id,
            event.start,
        )) {
            if twin != index && store.events[twin].service_id != event.service_id {
                fills.push((index, store.events[twin].title.clone()));
            }
        }
    }
    drop(titled);

    let mut changed = false;
    for (index, title) in fills {
        if store.events[index].title.is_empty() {
            store.events[index].title = title;
            changed = true;
        }
    }
    changed
}

impl Store {
    pub fn new() -> Self {
        Self::default()
    }

    /// Merges one capture/live batch for one mux. `now` is the wall clock the
    /// merge happened at; it drives the coverage stamp and the prune. Returns
    /// true when the stored document changed (caller saves then).
    pub fn merge(&mut self, events: &[Event], now: u64) -> bool {
        let mut changed = false;
        let mut touched: Vec<(String, u64, u16)> = Vec::new();

        for event in events {
            if event.start == 0 {
                continue;
            }
            touched.push((event.band.clone(), event.freq_hz, event.service_id));
            match self
                .events
                .iter_mut()
                .find(|stored| stored.same_identity(event))
            {
                Some(stored) => {
                    /* [GUIDE-VERSION] An older EIT copy never replaces newer
                     * text. "Seen" still updates the service's last_seen below:
                     * the capture did observe the service, it just carried a
                     * stale event. */
                    if event.version < stored.version
                        && event.table_id == stored.table_id
                        && event.table_id != 0
                    {
                        continue;
                    }
                    let mut merged = merged_event_text(stored, event);

                    /* [GUIDE-SI-KEY] A legacy row and a fresh identified row
                     * are the same event; keep the identity the store has when
                     * the fresh copy cannot name one, and keep the home tuning
                     * coordinate in that direction too. */
                    if merged.tsid == 0 && stored.tsid != 0 {
                        merged.onid = stored.onid;
                        merged.tsid = stored.tsid;
                        merged.freq_hz = stored.freq_hz;
                    } else if merged.tsid == stored.tsid && merged.onid == 0 {
                        merged.onid = stored.onid;
                    }
                    merged.version = event.version;
                    if *stored != merged {
                        *stored = merged;
                        changed = true;
                    }
                }
                None => {
                    self.events.push(event.clone());
                    changed = true;
                }
            }
        }
        if touched.is_empty() {
            return false;
        }
        for event in events {
            if event.start == 0 {
                continue;
            }
            match self.coverage.iter_mut().find(|entry| entry.matches(event)) {
                Some(entry) => {
                    if entry.updated_at != now || entry.last_seen != now {
                        entry.updated_at = now;
                        entry.last_seen = now;
                        changed = true;
                    }
                    if entry.tsid == 0 && event.tsid != 0 {
                        entry.onid = event.onid;
                        entry.tsid = event.tsid;
                        entry.freq_hz = event.freq_hz;
                        changed = true;
                    } else if entry.onid == 0 && event.onid != 0 {
                        entry.onid = event.onid;
                        changed = true;
                    }
                }
                None => {
                    self.coverage.push(ServiceCoverage {
                        band: event.band.clone(),
                        freq_hz: event.freq_hz,
                        onid: event.onid,
                        tsid: event.tsid,
                        service_id: event.service_id,
                        updated_at: now,
                        last_seen: now,
                    });
                    changed = true;
                }
            }
        }
        if fill_shared_titles(self, &touched) {
            changed = true;
        }
        if changed {
            self.updated_at = now;
        }
        let pruned = self.prune(now);
        changed || pruned
    }

    /// Drops events past the horizon and events that ended over an hour ago.
    pub fn prune(&mut self, now: u64) -> bool {
        let before = self.events.len();
        let horizon = now.saturating_add(HORIZON_SECS);
        self.events.retain(|event| {
            let end = event.end();
            event.start <= horizon && end.saturating_add(PRUNE_AFTER_END_SECS) >= now
        });
        let changed = self.events.len() != before;
        if changed {
            self.updated_at = now;
        }
        changed
    }

    /// The stored events of one service overlapping [from, to), sorted by
    /// start then event id.
    pub fn window(
        &self,
        band: &str,
        freq_hz: u64,
        service_id: u16,
        from: u64,
        to: u64,
    ) -> Vec<Event> {
        let mut events: Vec<Event> = self
            .events
            .iter()
            .filter(|event| {
                event.band == band
                    && event.freq_hz == freq_hz
                    && event.service_id == service_id
                    && event.overlaps(from, to)
            })
            .cloned()
            .collect();
        events.sort_by_key(|event| (event.start, event.event_id));
        events
    }

    /// The coverage of one service. First/last describe the stored events;
    /// `updated_at` survives their pruning.
    pub fn coverage(&self, band: &str, freq_hz: u64, service_id: u16) -> Coverage {
        let mut coverage = Coverage::default();
        for event in &self.events {
            if event.band != band || event.freq_hz != freq_hz || event.service_id != service_id {
                continue;
            }
            coverage.first_event = Some(
                coverage
                    .first_event
                    .map_or(event.start, |first| first.min(event.start)),
            );
            coverage.last_event = Some(
                coverage
                    .last_event
                    .map_or(event.end(), |last| last.max(event.end())),
            );
        }
        for entry in &self.coverage {
            if entry.band == band && entry.freq_hz == freq_hz && entry.service_id == service_id {
                coverage.updated_at = Some(entry.updated_at);
            }
        }
        coverage
    }

    /// The event a reservation names. When `start` is given it is exact;
    /// otherwise the next occurrence that has not ended wins, then the latest
    /// stored one. `None` when the service/event is unknown.
    pub fn find_event(
        &self,
        band: &str,
        freq_hz: u64,
        service_id: u16,
        event_id: u16,
        start: Option<u64>,
        now: u64,
    ) -> Option<Event> {
        let mut candidates: Vec<&Event> = self
            .events
            .iter()
            .filter(|event| {
                event.band == band
                    && event.freq_hz == freq_hz
                    && event.service_id == service_id
                    && event.event_id == event_id
                    && start.map_or(true, |start| event.start == start)
            })
            .collect();
        if candidates.is_empty() && start.is_some() {
            /* [GUIDE-SI-KEY] A reservation placed before the migration names
             * the frequency the service was visited on; the load migration may
             * have moved its events to the SI home frequency. The reservation
             * still resolves through this same path by the stable
             * (band, service, event, start) quadruple. */
            candidates = self
                .events
                .iter()
                .filter(|event| {
                    event.band == band
                        && event.service_id == service_id
                        && event.event_id == event_id
                        && start.is_some_and(|start| event.start == start)
                })
                .collect();
        }
        if candidates.is_empty() {
            return None;
        }
        candidates.sort_by_key(|event| (event.start, event.event_id));
        if let Some(exact) = candidates
            .iter()
            .find(|event| start.is_some_and(|start| event.start == start))
        {
            return Some((*exact).clone());
        }
        if let Some(next) = candidates.iter().find(|event| event.end() > now) {
            return Some((*next).clone());
        }
        candidates.last().map(|event| (*event).clone())
    }

    /// When the document last changed.
    pub fn updated_at(&self) -> u64 {
        self.updated_at
    }

    /// The number of stored events (startup log).
    pub fn event_count(&self) -> usize {
        self.events.len()
    }

    /// Every stored service key, deterministically ordered (used by tests and
    /// the coverage view).
    pub fn service_keys(&self) -> Vec<(String, u64, u16)> {
        let mut keys: Vec<(String, u64, u16)> = self
            .coverage
            .iter()
            .map(|entry| (entry.band.clone(), entry.freq_hz, entry.service_id))
            .collect();
        keys.sort();
        keys
    }

    /// The persisted document.
    pub fn to_json(&self) -> String {
        let mut out = String::with_capacity(4096);
        out.push_str("{\"version\":");
        out.push_str(&STORE_VERSION.to_string());
        out.push_str(",\"updated_at\":");
        out.push_str(&self.updated_at.to_string());
        if let Some(ts) = self.last_auto_refresh {
            out.push_str(",\"last_auto_refresh\":");
            out.push_str(&ts.to_string());
        }
        out.push_str(",\"coverage\":[");
        for (index, entry) in self.coverage.iter().enumerate() {
            if index != 0 {
                out.push(',');
            }
            out.push_str("{\"band\":");
            out.push_str(&crate::scan::quote_public(&entry.band));
            out.push_str(",\"freq_hz\":");
            out.push_str(&entry.freq_hz.to_string());
            out.push_str(",\"onid\":");
            out.push_str(&entry.onid.to_string());
            out.push_str(",\"tsid\":");
            out.push_str(&entry.tsid.to_string());
            out.push_str(",\"service_id\":");
            out.push_str(&entry.service_id.to_string());
            out.push_str(",\"updated_at\":");
            out.push_str(&entry.updated_at.to_string());
            out.push_str(",\"last_seen\":");
            out.push_str(&entry.last_seen.to_string());
            out.push('}');
        }
        out.push_str("],\"events\":[");
        let mut events: Vec<&Event> = self.events.iter().collect();
        events.sort_by(|a, b| {
            (
                a.onid,
                a.tsid,
                &a.band,
                a.freq_hz,
                a.service_id,
                a.start,
                a.event_id,
            )
                .cmp(&(
                    b.onid,
                    b.tsid,
                    &b.band,
                    b.freq_hz,
                    b.service_id,
                    b.start,
                    b.event_id,
                ))
        });
        for (index, event) in events.iter().enumerate() {
            if index != 0 {
                out.push(',');
            }
            write_event(&mut out, event);
        }
        out.push_str("]}");
        out
    }

    /// Loads the store. A missing file is an empty store; a corrupt one is an
    /// error the caller logs before starting empty (the scan store's rule).
    ///
    /// [GUIDELOAD] The load is bounded: the file size and the coverage/event
    /// counts are checked against fixed budgets before any work proportional
    /// to them happens. A store outside the budgets is an `Err`, never an
    /// unbounded startup loop.
    pub fn load(path: &Path) -> Result<Store, String> {
        Self::load_with_limits(path, LoadLimits::DEFAULT)
    }

    /// [GHOSTDEDUP] Load plus the event/coverage collapse counts, keyed by the
    /// scan store's home frequencies. The live store heals on the first boot
    /// of the fixed build: events a ghost frequency accumulated move to the
    /// service's single home frequency, and an event id the home already has
    /// keeps the home copy.
    pub fn load_with_homes(
        path: &Path,
        homes: &HomeMap,
    ) -> Result<(Store, MigrationReport), String> {
        Self::load_with_limits_homes(path, LoadLimits::DEFAULT, homes)
    }

    fn load_with_limits(path: &Path, limits: LoadLimits) -> Result<Store, String> {
        Self::load_with_limits_homes(path, limits, &HomeMap::new()).map(|(store, _)| store)
    }

    fn load_with_limits_homes(
        path: &Path,
        limits: LoadLimits,
        homes: &HomeMap,
    ) -> Result<(Store, MigrationReport), String> {
        Self::load_with_limits_homes_at(path, limits, homes, crate::scan::now_unix())
    }

    /// The same load with an explicit clock, so the 14-day expiry is testable
    /// without waiting or faking the process clock.
    fn load_with_limits_homes_at(
        path: &Path,
        limits: LoadLimits,
        homes: &HomeMap,
        now: u64,
    ) -> Result<(Store, MigrationReport), String> {
        if !path.exists() {
            return Ok((Store::new(), MigrationReport::default()));
        }
        let metadata = fs::metadata(path).map_err(|error| format!("stat: {error}"))?;
        if !metadata.is_file() {
            // A FIFO or device here would block in `read_to_string` forever;
            // a store is always a regular file the writer renamed into place.
            return Err("guide store is not a regular file".to_string());
        }
        let size = metadata.len();
        if size > limits.bytes {
            return Err(format!(
                "guide store is {size} bytes; the loader accepts at most {}",
                limits.bytes
            ));
        }
        let text = fs::read_to_string(path).map_err(|error| format!("read: {error}"))?;
        let value = json::parse(&text)?;
        let version = value
            .get("version")
            .and_then(Value::as_u64)
            .ok_or_else(|| "corrupt guide store: no version".to_string())?;
        if version != STORE_VERSION {
            return Err(format!("unsupported guide store version {version}"));
        }
        let mut store = Store {
            updated_at: value.get("updated_at").and_then(Value::as_u64).unwrap_or(0),
            last_auto_refresh: value.get("last_auto_refresh").and_then(Value::as_u64),
            ..Store::new()
        };
        if let Some(entries) = value.get("coverage").and_then(Value::as_array) {
            if entries.len() > limits.coverage {
                return Err(format!(
                    "guide store has {} coverage entries; the loader accepts at most {}",
                    entries.len(),
                    limits.coverage
                ));
            }
            for entry in entries {
                store.coverage.push(ServiceCoverage {
                    band: entry
                        .get("band")
                        .and_then(Value::as_str)
                        .ok_or_else(|| "corrupt guide store: coverage band".to_string())?
                        .to_string(),
                    freq_hz: entry
                        .get("freq_hz")
                        .and_then(Value::as_u64)
                        .ok_or_else(|| "corrupt guide store: coverage freq".to_string())?,
                    onid: entry.get("onid").and_then(Value::as_u64).unwrap_or(0) as u16,
                    tsid: entry.get("tsid").and_then(Value::as_u64).unwrap_or(0) as u16,
                    service_id: entry
                        .get("service_id")
                        .and_then(Value::as_u64)
                        .ok_or_else(|| "corrupt guide store: coverage service".to_string())?
                        as u16,
                    updated_at: entry.get("updated_at").and_then(Value::as_u64).unwrap_or(0),
                    /* [GUIDE-TTL] 0 means the record predates the field; the
                     * migration below defaults it to the load time and counts
                     * it, so the first boot after the upgrade expires
                     * nothing. */
                    last_seen: entry.get("last_seen").and_then(Value::as_u64).unwrap_or(0),
                });
            }
        }
        if let Some(events) = value.get("events").and_then(Value::as_array) {
            if events.len() > limits.events {
                return Err(format!(
                    "guide store has {} events; the loader accepts at most {}",
                    events.len(),
                    limits.events
                ));
            }
            for event in events {
                store.events.push(parse_event(event)?);
            }
        }
        store
            .events
            .sort_by_key(|event| (event.start, event.event_id));
        let report = store.migrate(homes, now);
        Ok((store, report))
    }

    /// [GUIDE-SI-KEY] The load migration: ghost frequencies (GHOSTDEDUP), then
    /// the SI identity, then the 14-day service expiry. Every step is counted;
    /// no event is silently lost.
    fn migrate(&mut self, homes: &HomeMap, now: u64) -> MigrationReport {
        let mut report = self.collapse_ghost_events(homes);

        /* 1. Every event now sits at its home frequency. Give it the SI identity
         * the scan store recovered; a row that already has one keeps it. */
        for event in &mut self.events {
            if let Some(home) = home_for(homes, &event.band, event.freq_hz, event.service_id) {
                if event.freq_hz != home.freq_hz {
                    event.freq_hz = home.freq_hz;
                    report.events_moved += 1;
                }
                if event.tsid == 0 && home.tsid != 0 {
                    event.onid = home.onid;
                    event.tsid = home.tsid;
                    report.events_rekeyed += 1;
                } else if event.tsid != 0 && event.onid == 0 && home.tsid == event.tsid {
                    event.onid = home.onid;
                }
            }
        }

        /* 2. Two legacy rows of one service can collapse onto the same triple;
         * merge them field-wise (the newer version wins). */
        let before = self.events.len();
        let mut seen: HashMap<EventKey, usize> = HashMap::new();
        let mut kept: Vec<Event> = Vec::with_capacity(before);
        for event in std::mem::take(&mut self.events) {
            let key = event.event_key();
            match seen.get(&key).copied() {
                Some(index) => {
                    let stored = kept[index].clone();
                    let merged = if event.version < stored.version
                        && event.table_id == stored.table_id
                        && event.table_id != 0
                    {
                        stored.clone()
                    } else {
                        let mut merged = merged_event_text(&stored, &event);

                        if merged.tsid == 0 && stored.tsid != 0 {
                            merged.onid = stored.onid;
                            merged.tsid = stored.tsid;
                            merged.freq_hz = stored.freq_hz;
                        }
                        merged.version = event.version;
                        merged
                    };
                    kept[index] = merged;
                    report.events_merged += 1;
                }
                None => {
                    seen.insert(key, kept.len());
                    kept.push(event);
                }
            }
        }
        self.events = kept;

        /* 3. Coverage: the same SI identity, and the last_seen default. */
        for entry in &mut self.coverage {
            if let Some(home) = home_for(homes, &entry.band, entry.freq_hz, entry.service_id) {
                entry.freq_hz = home.freq_hz;
                if entry.tsid == 0 && home.tsid != 0 {
                    entry.onid = home.onid;
                    entry.tsid = home.tsid;
                    report.services_rekeyed += 1;
                } else if entry.tsid != 0 && entry.onid == 0 && home.tsid == entry.tsid {
                    entry.onid = home.onid;
                }
            }
            if entry.last_seen == 0 {
                /* [GUIDE-TTL] The brief's migration default: the load time. */
                entry.last_seen = now;
                report.last_seen_initialized += 1;
            }
        }

        /* 4. One coverage record per canonical service key. */
        let total = self.coverage.len();
        let mut best: HashMap<ServiceKey, ServiceCoverage> = HashMap::new();
        for entry in std::mem::take(&mut self.coverage) {
            let key = entry.service_key();
            match best.get(&key) {
                Some(current) if current.last_seen >= entry.last_seen => {}
                _ => {
                    best.insert(key, entry);
                }
            }
        }
        report.coverage_collapsed += total.saturating_sub(best.len());
        self.coverage = best.into_values().collect();

        /* 5. [GUIDE-TTL] Expire services (and their events). */
        let (services, events) = self.expire_services(now);
        report.services_expired = services;
        report.events_expired = events;

        self.coverage.sort_by(|a, b| {
            (a.band.as_str(), a.freq_hz, a.service_id).cmp(&(
                b.band.as_str(),
                b.freq_hz,
                b.service_id,
            ))
        });
        /* `updated_at` is "when did the guide data last change", not "when was
         * the document last rewritten"; a load-time re-key/expiry does not move
         * it. The caller still saves because `report.changed()` is true. */
        report
    }

    /// [GHOSTDEDUP] The event/coverage ghost-frequency migration proper: one
    /// service appears once, at its scan-store home frequency, and an event id
    /// the home already has keeps the home copy.
    fn collapse_ghost_events(&mut self, homes: &HomeMap) -> MigrationReport {
        let mut report = MigrationReport::default();
        let mut groups: HashMap<(crate::scan::Target, u16), Vec<usize>> = HashMap::new();
        for (index, event) in self.events.iter().enumerate() {
            /* BS and CS share "isdb-s"; key by the target so a BS service id
             * can never absorb a CS service's events. */
            let target = crate::scan::Target::of_tune(&event.band, event.freq_hz);
            groups
                .entry((target, event.service_id))
                .or_default()
                .push(index);
        }
        let mut drop = vec![false; self.events.len()];
        let mut move_to: Vec<Option<u64>> = vec![None; self.events.len()];
        for (key, indices) in groups {
            let freqs: HashSet<u64> = indices.iter().map(|&i| self.events[i].freq_hz).collect();
            if freqs.len() < 2 {
                continue;
            }
            report.groups += 1;
            let home = homes.get(&key).map(|home| home.freq_hz).unwrap_or_else(|| {
                // No scan-store home: the frequency with the most events wins,
                // ties to the lower frequency. A store without a scan entry is
                // the only case this can happen in.
                let mut counts: HashMap<u64, usize> = HashMap::new();
                for &index in &indices {
                    *counts.entry(self.events[index].freq_hz).or_insert(0) += 1;
                }
                counts
                    .into_iter()
                    .max_by_key(|&(freq, count)| (count, std::cmp::Reverse(freq)))
                    .map(|(freq, _)| freq)
                    .unwrap_or(0)
            });
            let home_ids: HashSet<u16> = indices
                .iter()
                .filter(|&&i| self.events[i].freq_hz == home)
                .map(|&i| self.events[i].event_id)
                .collect();
            for &index in &indices {
                if self.events[index].freq_hz == home {
                    continue;
                }
                if home_ids.contains(&self.events[index].event_id) {
                    drop[index] = true;
                    report.events_dropped += 1;
                } else {
                    move_to[index] = Some(home);
                    report.events_moved += 1;
                }
            }
        }
        if report.events_moved != 0 || report.events_dropped != 0 {
            let mut kept = Vec::with_capacity(self.events.len());
            for (index, mut event) in std::mem::take(&mut self.events).into_iter().enumerate() {
                if drop[index] {
                    continue;
                }
                if let Some(freq) = move_to[index] {
                    event.freq_hz = freq;
                }
                kept.push(event);
            }
            self.events = kept;
        }
        // Coverage: one entry per (target, service_id), at the home frequency,
        // with the newest update stamp.
        let mut best: HashMap<(crate::scan::Target, u16), ServiceCoverage> = HashMap::new();
        let total = self.coverage.len();
        for entry in std::mem::take(&mut self.coverage) {
            let target = crate::scan::Target::of_tune(&entry.band, entry.freq_hz);
            let key = (target, entry.service_id);
            let home = homes.get(&key).map(|home| home.freq_hz);
            match best.get(&key) {
                Some(current) => {
                    let current_is_home = home == Some(current.freq_hz);
                    let entry_is_home = home == Some(entry.freq_hz);
                    let keep_current = current.updated_at > entry.updated_at
                        || (current.updated_at == entry.updated_at
                            && (current_is_home || !entry_is_home));
                    if !keep_current {
                        best.insert(key, entry);
                    }
                }
                None => {
                    best.insert(key, entry);
                }
            }
        }
        for ((target, service_id), entry) in best.iter_mut() {
            if let Some(home) = homes.get(&(*target, *service_id)) {
                entry.freq_hz = home.freq_hz;
            }
        }
        report.coverage_collapsed = total.saturating_sub(best.len());
        self.coverage = best.into_values().collect();
        report
    }

    /// [GUIDE-TTL] Remove every service whose last_seen is older than
    /// `SERVICE_TTL_SECS`, and its events. Returns (services, events) removed.
    /// Reservations are not part of this store and are never touched.
    fn expire_services(&mut self, now: u64) -> (usize, usize) {
        let mut expired: HashSet<ServiceKey> = HashSet::new();
        let before = self.coverage.len();
        self.coverage.retain(|entry| {
            if now.saturating_sub(entry.last_seen) > SERVICE_TTL_SECS {
                expired.insert(entry.service_key());
                false
            } else {
                true
            }
        });
        let services = before - self.coverage.len();
        if expired.is_empty() {
            return (0, 0);
        }
        let events_before = self.events.len();
        self.events
            .retain(|event| !expired.contains(&event.service_key()));
        (services, events_before - self.events.len())
    }

    /// Writes the store atomically: sibling tmp file, sync, rename.
    pub fn save(&self, path: &Path) -> std::io::Result<()> {
        let text = self.to_json();
        let tmp = path.with_file_name(format!(
            "{}.tmp",
            path.file_name()
                .and_then(|name| name.to_str())
                .unwrap_or("xit-guide.json")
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

/// [MIRRORV2-AMEND] One guide presentation column. `home` is the SDT home mux
/// identity `(original_network_id, home_tsid)` the scan store already carries
/// on the service record, not the frequency the service was visited on. `None`
/// means the record could not recover it (an opaque vendor prefix, or a
/// guide-only service the scan store never saw).
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct Column {
    pub band: String,
    pub freq_hz: u64,
    pub service_id: u16,
    pub name: String,
    pub home: Option<(u16, u16)>,
}

/// [GHOSTDEDUP] Every guide column to consider, in scan-store order, plus the
/// guide-only services the scan store does not carry. The first entry of a
/// group is the primary.
///
/// [MIRRORV2-AMEND] A scan-store service carries its home `(onid, tsid)` from
/// the SDT header; a guide-only service has no home identity and therefore
/// falls back to `(band, freq_hz)` grouping.
pub fn all_columns(scan: &crate::scan::Store, store: &Store) -> Vec<Column> {
    let mut columns: Vec<Column> = scan
        .guide_columns()
        .into_iter()
        .map(|(band, freq_hz, service_id, name)| {
            let home = scan.home_identity(&band, freq_hz, service_id);
            Column {
                band,
                freq_hz,
                service_id,
                name,
                home,
            }
        })
        .collect();
    for (band, freq_hz, service_id) in store.service_keys() {
        if columns.iter().any(|column| {
            column.band == band && column.freq_hz == freq_hz && column.service_id == service_id
        }) {
            continue;
        }
        columns.push(Column {
            band,
            freq_hz,
            service_id,
            name: String::new(),
            home: None,
        });
    }
    columns
}

/// [MIRRORV2-AMEND] The containment threshold from DECIDE-GUIDE: a sub-service
/// collapses only when at least this share of ITS events match the primary.
pub const CONTAINMENT_PERCENT: usize = 90;

/// [MIRRORV2-AMEND] How columns are grouped for the collapse. Terrestrial
/// services that know their SDT home identity group by `(onid, tsid)`; every
/// other column groups by the visited `(band, freq_hz)`.
#[derive(Clone, Debug, Eq, Hash, PartialEq)]
enum GroupKey {
    Home(u16, u16),
    Mux(String, u64),
}

/// [MIRRORV2-AMEND] Presentation-normalised event title. Trimming, internal
/// whitespace, the ideographic space, full-width ASCII and case are all
/// presentation noise; a title that normalises to nothing is untitled and can
/// never match. This is deliberately conservative: it never maps two
/// different programme names onto one.
fn normalized_title(title: &str) -> Option<String> {
    let mut out = String::with_capacity(title.len());
    let mut pending_space = false;
    for character in title.chars() {
        let character = match character {
            '\u{3000}' => ' ',
            '\u{FF01}'..='\u{FF5E}' => char::from_u32(character as u32 - 0xFEE0)?,
            other => other,
        };
        if character.is_whitespace() {
            pending_space = true;
            continue;
        }
        if pending_space && !out.is_empty() {
            out.push(' ');
        }
        pending_space = false;
        for lower in character.to_lowercase() {
            out.push(lower);
        }
    }
    (!out.is_empty()).then_some(out)
}

/// [MIRRORV2-AMEND] One-directional containment counts over the intersection
/// of the two services' event ranges: `(matched sub events, sub events)` with
/// a start inside that intersection. A match needs the SAME aligned `start`
/// and the SAME non-empty normalised title; an empty title is counted in the
/// denominator and never matches. `None` when the ranges do not overlap.
fn containment_counts(primary: &[&Event], sub: &[&Event]) -> Option<(usize, usize)> {
    let primary_first = primary.iter().map(|event| event.start).min()?;
    let primary_last = primary.iter().map(|event| event.end()).max()?;
    let sub_first = sub.iter().map(|event| event.start).min()?;
    let sub_last = sub.iter().map(|event| event.end()).max()?;
    let low = primary_first.max(sub_first);
    let high = primary_last.min(sub_last);
    if high <= low {
        return None;
    }
    let mut titled: HashSet<(u64, String)> = HashSet::new();
    for event in primary {
        if event.start < low || event.start >= high {
            continue;
        }
        if let Some(title) = normalized_title(&event.title) {
            titled.insert((event.start, title));
        }
    }
    let mut total = 0usize;
    let mut matched = 0usize;
    for event in sub {
        if event.start < low || event.start >= high {
            continue;
        }
        total += 1;
        if let Some(title) = normalized_title(&event.title) {
            if titled.contains(&(event.start, title)) {
                matched += 1;
            }
        }
    }
    Some((matched, total))
}

/// [MIRRORV2-AMEND] The unchanged v1 predicate, kept solely for non-terrestrial
/// columns so satellite output stays byte-identical: >=90% of BOTH services'
/// exact `(start, title)` signature sets are shared.
fn collapse_symmetric(events: &[Vec<&Event>], keep: &mut [bool], indices: &[usize]) {
    let primary = indices[0];
    if events[primary].is_empty() {
        return;
    }
    let primary_set: HashSet<(u64, &str)> = events[primary]
        .iter()
        .map(|event| (event.start, event.title.as_str()))
        .collect();
    for &index in &indices[1..] {
        if events[index].is_empty() {
            continue;
        }
        let set: HashSet<(u64, &str)> = events[index]
            .iter()
            .map(|event| (event.start, event.title.as_str()))
            .collect();
        let shared = set.intersection(&primary_set).count();
        if shared * 10 >= primary_set.len() * 9 && shared * 10 >= set.len() * 9 {
            keep[index] = false;
        }
    }
}

/// [MIRRORV2-AMEND] Presentation-level collapse of mirrored terrestrial
/// sub-services, replacing the GHOSTDEDUP symmetric signature predicate.
///
/// A terrestrial mux carries two or three REAL services that mirror the same
/// schedule (different service_ids, each with its own EIT). They are not store
/// ghosts and stay tunable/recordable, but the guide shows one column per
/// station. Services sharing the SDT home `(onid, tsid)` group together; the
/// first column in scan-store order is the primary. Another column collapses
/// into it only when, over the intersection of both event ranges inside
/// `[from, to)`, at least 90% of the sub-service's events match the primary on
/// BOTH aligned `start` and non-empty normalised `title`. Empty titles never
/// match. A genuinely split sub-service (a different programme on the same
/// slot) falls below the threshold and keeps its own column.
///
/// Columns whose home identity is unknown fall back to `(band, freq_hz)`
/// grouping but still use the containment predicate. Non-terrestrial columns
/// keep the v1 symmetric predicate byte for byte, because satellite output
/// must not change.
///
/// `false` means "do not list this column"; the store, its event counts and
/// every per-service row are untouched, and the service remains directly
/// tunable and recordable by `(band, freq_hz, service_id)`.
pub fn mirrored_columns(store: &Store, columns: &[Column], from: u64, to: u64) -> Vec<bool> {
    let mut keep = vec![true; columns.len()];
    if columns.len() < 2 {
        return keep;
    }
    /* One pass over the events: match each event to its column by the same
     * identity the store uses, not by comparing every column. */
    let mut by_key: HashMap<(&str, u64, u16), usize> = HashMap::new();
    for (index, column) in columns.iter().enumerate() {
        by_key
            .entry((column.band.as_str(), column.freq_hz, column.service_id))
            .or_insert(index);
    }
    let mut column_events: Vec<Vec<&Event>> = vec![Vec::new(); columns.len()];
    for event in &store.events {
        if event.start == 0 || !event.overlaps(from, to) {
            continue;
        }
        if let Some(&index) = by_key.get(&(event.band.as_str(), event.freq_hz, event.service_id)) {
            column_events[index].push(event);
        }
    }
    /* First-seen group order, so the primary is always the first column in
     * scan-store order. */
    let mut order: Vec<GroupKey> = Vec::new();
    let mut groups: HashMap<GroupKey, Vec<usize>> = HashMap::new();
    for (index, column) in columns.iter().enumerate() {
        let key = match column.home {
            Some((onid, tsid)) if column.band == "isdb-t" => GroupKey::Home(onid, tsid),
            _ => GroupKey::Mux(column.band.clone(), column.freq_hz),
        };
        groups
            .entry(key.clone())
            .or_insert_with(|| {
                order.push(key);
                Vec::new()
            })
            .push(index);
    }
    for key in &order {
        let indices = &groups[key];
        if indices.len() < 2 {
            continue;
        }
        let primary = indices[0];
        if columns[primary].band != "isdb-t" {
            collapse_symmetric(&column_events, &mut keep, indices);
            continue;
        }
        for &index in &indices[1..] {
            if let Some((matched, total)) =
                containment_counts(&column_events[primary], &column_events[index])
            {
                if total > 0 && matched * 100 >= total * CONTAINMENT_PERCENT {
                    keep[index] = false;
                }
            }
        }
    }
    keep
}

/// One event array body (the API's `events` member).
pub fn events_json(events: &[Event]) -> String {
    let mut out = String::with_capacity(256 * events.len());
    out.push('[');
    for (index, event) in events.iter().enumerate() {
        if index != 0 {
            out.push(',');
        }
        write_event(&mut out, event);
    }
    out.push(']');
    out
}

fn write_event(out: &mut String, event: &Event) {
    out.push_str("{\"band\":");
    out.push_str(&crate::scan::quote_public(&event.band));
    out.push_str(",\"freq_hz\":");
    out.push_str(&event.freq_hz.to_string());
    out.push_str(",\"onid\":");
    out.push_str(&event.onid.to_string());
    out.push_str(",\"tsid\":");
    out.push_str(&event.tsid.to_string());
    out.push_str(",\"service_id\":");
    out.push_str(&event.service_id.to_string());
    out.push_str(",\"event_id\":");
    out.push_str(&event.event_id.to_string());
    out.push_str(",\"start\":");
    out.push_str(&event.start.to_string());
    out.push_str(",\"duration\":");
    out.push_str(&event.duration.to_string());
    out.push_str(",\"end\":");
    out.push_str(&event.end().to_string());
    out.push_str(",\"version\":");
    out.push_str(&event.version.to_string());
    out.push_str(",\"table_id\":");
    out.push_str(&event.table_id.to_string());
    out.push_str(",\"title\":");
    out.push_str(&crate::scan::quote_public(&event.title));
    out.push_str(",\"desc\":");
    out.push_str(&crate::scan::quote_public(&event.desc));
    out.push_str(",\"desc_long\":");
    out.push_str(&crate::scan::quote_public(&event.desc_long));
    out.push_str(",\"genre\":");
    match event.genre {
        Some(genre) => {
            out.push_str("{\"level1\":");
            out.push_str(&genre.level1.to_string());
            out.push_str(",\"level2\":");
            out.push_str(&genre.level2.to_string());
            out.push_str(",\"user\":");
            out.push_str(&genre.user.to_string());
            out.push('}');
        }
        None => out.push_str("null"),
    }
    out.push('}');
}

fn parse_event(value: &Value) -> Result<Event, String> {
    let field = |name: &str| -> Result<String, String> {
        value
            .get(name)
            .and_then(Value::as_str)
            .map(str::to_string)
            .ok_or_else(|| format!("corrupt guide store: event has no {name}"))
    };
    let number = |name: &str| -> Result<u64, String> {
        value
            .get(name)
            .and_then(Value::as_u64)
            .ok_or_else(|| format!("corrupt guide store: event has no {name}"))
    };
    let genre = value.get("genre").and_then(|genre| {
        Some(Genre {
            level1: genre.get("level1")?.as_u64()? as u8,
            level2: genre.get("level2")?.as_u64()? as u8,
            user: genre.get("user")?.as_u64()? as u8,
        })
    });
    Ok(Event {
        band: field("band")?,
        freq_hz: number("freq_hz")?,
        onid: value.get("onid").and_then(Value::as_u64).unwrap_or(0) as u16,
        tsid: value.get("tsid").and_then(Value::as_u64).unwrap_or(0) as u16,
        service_id: number("service_id")? as u16,
        event_id: number("event_id")? as u16,
        start: number("start")?,
        duration: number("duration")?,
        version: value.get("version").and_then(Value::as_u64).unwrap_or(0) as u8,
        table_id: value.get("table_id").and_then(Value::as_u64).unwrap_or(0) as u8,
        title: field("title")?,
        desc: field("desc")?,
        desc_long: field("desc_long")?,
        genre,
    })
}

/// [EPG] Converts one ABI capture's records, keeping only events that belong
/// to a real service id and carry a start time.
pub fn events_from_records(
    band: &str,
    freq_hz: u64,
    records: &[xit_sys::GuideEventRecord],
) -> Vec<Event> {
    let mut events = Vec::with_capacity(records.len());
    for record in records {
        if record.service_id == 0 || record.start_time == 0 {
            continue;
        }
        let genre = (record.genre != 0).then_some(Genre {
            level1: record.genre >> 4,
            level2: record.genre & 0x0F,
            user: record.genre_user,
        });
        events.push(Event {
            band: band.to_string(),
            freq_hz,
            onid: record.onid,
            tsid: record.tsid,
            service_id: record.service_id,
            event_id: record.event_id,
            start: record.start_time as u64,
            duration: record.duration as u64,
            version: record.version,
            table_id: record.table_id,
            title: record.title(),
            desc: record.desc(),
            desc_long: record.desc_long(),
            genre,
        });
    }
    events
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::{Duration, Instant};

    fn event(service: u16, id: u16, start: u64, duration: u64, title: &str) -> Event {
        Event {
            band: "isdb-t".to_string(),
            freq_hz: 473_142_000,
            onid: 0,
            tsid: 0,
            service_id: service,
            event_id: id,
            start,
            duration,
            version: 0,
            table_id: 0,
            title: title.to_string(),
            desc: String::new(),
            desc_long: String::new(),
            genre: None,
        }
    }

    #[test]
    fn a_reseen_event_replaces_the_stored_text() {
        let mut store = Store::new();
        let now = 1_800_000_000;
        assert!(store.merge(&[event(0x0400, 1, now + 100, 600, "Old")], now));
        assert!(store.merge(&[event(0x0400, 1, now + 100, 600, "New")], now + 1));
        assert_eq!(store.events.len(), 1);
        assert_eq!(store.events[0].title, "New");
        store.merge(&[event(0x0400, 1, now + 100, 600, "New")], now + 2);
        assert_eq!(store.events.len(), 1);
        assert_eq!(store.events[0].title, "New");
    }

    /// [TITLEFIX] One row on one mux. The fixture tests below use the real
    /// TBS mux (527142000 Hz) and the real section bytes in
    /// `tests/vectors/eit_subs_interleaved.hex`.
    fn mux_event(
        freq_hz: u64,
        service: u16,
        id: u16,
        start: u64,
        duration: u64,
        title: &str,
    ) -> Event {
        let mut event = event(service, id, start, duration, title);

        event.freq_hz = freq_hz;
        event
    }

    /// [TITLEFIX] The capture's far-horizon copy of the same event (table
    /// 0x58) carries only the extended descriptor (0x4E). It must not erase
    /// the title/desc/genre decoded from the near-day copy (table 0x50), but a
    /// non-empty corrected value still replaces what is stored.
    #[test]
    fn a_later_skeleton_copy_does_not_erase_the_stored_text() {
        const TBS: u64 = 527_142_000;
        let now = 1_794_500_000;
        let start = 1_794_531_300;
        let mut titled = mux_event(TBS, 1048, 50451, start, 1800, "Original");
        titled.desc = "short text".to_string();
        titled.desc_long = "long text".to_string();
        titled.genre = Some(Genre {
            level1: 7,
            level2: 2,
            user: 5,
        });
        let mut store = Store::new();
        assert!(store.merge(&[titled], now));

        let mut skeleton = mux_event(TBS, 1048, 50451, start, 1800, "");
        skeleton.desc_long = "extended-only copy".to_string();
        assert!(store.merge(&[skeleton], now + 1));

        assert_eq!(store.events.len(), 1);
        assert_eq!(store.events[0].title, "Original");
        assert_eq!(store.events[0].desc, "short text");
        assert_eq!(store.events[0].desc_long, "extended-only copy");
        assert_eq!(
            store.events[0].genre,
            Some(Genre {
                level1: 7,
                level2: 2,
                user: 5,
            })
        );

        assert!(store.merge(
            &[mux_event(TBS, 1048, 50451, start, 1800, "Corrected")],
            now + 2
        ));
        assert_eq!(store.events[0].title, "Corrected");
        assert_eq!(store.events[0].desc, "short text");
    }

    /// [TITLEFIX] The regression fixture, store half. `tests/vectors/
    /// eit_subs_interleaved.hex` carries the broadcast's own sections for the
    /// TBS mux: 0x418's titled 0x50 copy, 0x419's title-less 0x50 copy, 0x418's
    /// extended-only 0x58 copy, and 0x419's sub-only 0x51 copy. The records
    /// below are that fixture's parsed rows (service/event/start/title), with
    /// the C decoder's exact title strings.
    ///
    /// Every simulcast service must end titled; 0x419 event 50598 has no
    /// 0x418 twin and must stay untitled.
    #[test]
    fn the_titlefix_fixture_titles_every_simulcast_service() {
        const TBS: u64 = 527_142_000;
        let now = 1_794_500_000;
        let primary = [
            (
                50451u16,
                1_794_531_300u64,
                1_800u64,
                "滝沢&和田明日香のフィリンきっちん★は作間龍斗",
            ),
            (
                50453,
                1_794_533_100,
                5_400,
                "ひるおび若見えさんの秘訣を大調査&名医直伝!冬の美肌術▼石川&福井",
            ),
            (
                50455,
                1_794_538_500,
                7_200,
                "ひるおび渋谷15日閉店…惜しむ声と48年の軌跡▽エヌビディアCEO新不倫",
            ),
        ];
        let mut batch = Vec::new();

        for (id, start, duration, title) in primary {
            batch.push(mux_event(TBS, 1048, id, start, duration, title));
        }
        for (id, start, duration, _title) in primary {
            batch.push(mux_event(TBS, 1049, id, start, duration, ""));
        }
        for (id, start, duration, _title) in primary {
            let mut far = mux_event(TBS, 1048, id, start, duration, "");

            far.desc_long = "extended-only copy".to_string();
            batch.push(far);
        }
        batch.push(mux_event(TBS, 1049, 50598, 1_794_844_500, 180, ""));

        let mut store = Store::new();
        assert!(store.merge(&batch, now));

        let primary_rows = store.window("isdb-t", TBS, 1048, now, now + HORIZON_SECS);
        let sub_rows = store.window("isdb-t", TBS, 1049, now, now + HORIZON_SECS);
        assert_eq!(primary_rows.len(), 3, "per-service count must not drop");
        assert_eq!(sub_rows.len(), 4, "per-service count must not drop");

        for (id, start, _duration, expected) in primary {
            let primary_row = primary_rows
                .iter()
                .find(|row| row.event_id == id && row.start == start)
                .expect("the primary event is stored");
            let sub_row = sub_rows
                .iter()
                .find(|row| row.event_id == id && row.start == start)
                .expect("the sub event is stored");
            assert_eq!(primary_row.title, expected);
            assert_eq!(
                sub_row.title, expected,
                "service 1049 event {id} must inherit the simulcast title"
            );
        }
        let control = sub_rows
            .iter()
            .find(|row| row.event_id == 50598)
            .expect("the sub-only event is stored");
        assert!(
            control.title.is_empty(),
            "an event with no titled twin must stay untitled, got {:?}",
            control.title
        );
    }

    /// [TITLEFIX] The two copies can arrive in either order. A titled twin
    /// that arrives after the sub's skeleton must still fill the stored row.
    #[test]
    fn a_titled_twin_that_arrives_later_fills_a_stored_skeleton() {
        const TBS: u64 = 527_142_000;
        let now = 1_794_500_000;
        let start = 1_794_531_300;
        let mut store = Store::new();

        assert!(store.merge(&[mux_event(TBS, 1049, 50451, start, 1800, "")], now));
        assert!(store.window("isdb-t", TBS, 1049, now, now + 86_400)[0]
            .title
            .is_empty());

        assert!(store.merge(
            &[mux_event(TBS, 1048, 50451, start, 1800, "Primary")],
            now + 1
        ));
        assert_eq!(
            store.window("isdb-t", TBS, 1049, now, now + 86_400)[0].title,
            "Primary"
        );
    }

    /// [TITLEFIX] The fill is scoped to one mux: the same event id and start
    /// on another frequency, or the same frequency under another band, is a
    /// different broadcast and must not inherit a title.
    #[test]
    fn the_shared_title_fill_never_crosses_a_mux() {
        let now = 1_794_500_000;
        let start = 1_794_531_300;
        let mut store = Store::new();
        let mut sat = mux_event(527_142_000, 1048, 50451, start, 1800, "Satellite");
        sat.band = "isdb-s".to_string();

        assert!(store.merge(
            &[
                mux_event(527_142_000, 1049, 50451, start, 1800, ""),
                mux_event(539_142_000, 1048, 50451, start, 1800, "Other mux"),
                sat,
            ],
            now
        ));
        assert!(
            store.window("isdb-t", 527_142_000, 1049, now, now + 86_400)[0]
                .title
                .is_empty()
        );
        assert_eq!(
            store.window("isdb-t", 539_142_000, 1048, now, now + 86_400)[0].title,
            "Other mux"
        );
        assert_eq!(
            store.window("isdb-s", 527_142_000, 1048, now, now + 86_400)[0].title,
            "Satellite"
        );
    }

    #[test]
    fn the_same_event_id_on_two_muxes_is_two_events() {
        let mut store = Store::new();
        let now = 1_800_000_000;
        let mut other = event(0x0400, 1, now + 100, 600, "A");
        other.freq_hz = 479_142_000;
        store.merge(&[event(0x0400, 1, now + 100, 600, "A"), other], now);
        assert_eq!(store.events.len(), 2);
        assert_eq!(
            store
                .window("isdb-t", 473_142_000, 0x0400, now, now + 86400)
                .len(),
            1
        );
    }

    #[test]
    fn events_prune_one_hour_after_their_end_and_cap_at_eight_days() {
        let mut store = Store::new();
        let now = 1_800_000_000;
        store.merge(
            &[
                event(0x0400, 1, now - 7200, 60, "gone"),
                event(0x0400, 2, now - 3600, 60, "edge"),
                event(0x0400, 3, now + 10, 60, "live"),
                event(0x0400, 4, now + HORIZON_SECS + 60, 60, "too far"),
            ],
            now,
        );
        assert_eq!(store.events.len(), 2);
        assert!(store.events.iter().any(|event| event.title == "edge"));
        assert!(store.events.iter().any(|event| event.title == "live"));
    }

    #[test]
    fn coverage_survives_its_events_and_reports_the_stamp() {
        let mut store = Store::new();
        let now = 1_800_000_000;
        store.merge(&[event(0x0400, 1, now + 100, 600, "A")], now);
        let coverage = store.coverage("isdb-t", 473_142_000, 0x0400);
        assert_eq!(coverage.first_event, Some(now + 100));
        assert_eq!(coverage.last_event, Some(now + 700));
        assert_eq!(coverage.updated_at, Some(now));
        store.prune(now + 10_000);
        let coverage = store.coverage("isdb-t", 473_142_000, 0x0400);
        assert_eq!(coverage.first_event, None);
        assert_eq!(coverage.updated_at, Some(now));
    }

    #[test]
    fn the_window_includes_an_event_that_started_before_it() {
        let mut store = Store::new();
        let now = 1_800_000_000;
        store.merge(&[event(0x0400, 1, now - 600, 3600, "long")], now);
        let window = store.window("isdb-t", 473_142_000, 0x0400, now, now + 86400);
        assert_eq!(window.len(), 1);
    }

    #[test]
    fn find_event_prefers_the_next_unfinished_occurrence_then_exact_start() {
        let mut store = Store::new();
        let now = 1_800_000_000;
        store.merge(
            &[
                event(0x0400, 7, now - 3000, 600, "yesterday"),
                event(0x0400, 7, now + 600, 600, "today"),
            ],
            now,
        );
        let found = store
            .find_event("isdb-t", 473_142_000, 0x0400, 7, None, now)
            .unwrap();
        assert_eq!(found.title, "today");
        let exact = store
            .find_event("isdb-t", 473_142_000, 0x0400, 7, Some(now - 3000), now)
            .unwrap();
        assert_eq!(exact.title, "yesterday");
        assert!(store
            .find_event("isdb-t", 473_142_000, 0x0400, 9, None, now)
            .is_none());
    }

    #[test]
    fn the_store_round_trips_through_its_atomic_file() {
        let path = std::env::temp_dir().join(format!(
            "xit-guide-test-{}-{}.json",
            std::process::id(),
            crate::scan::now_unix()
        ));
        let mut store = Store::new();
        let now = 1_800_000_000;
        let mut genre = event(0x0400, 1, now + 100, 600, "A");
        genre.genre = Some(Genre {
            level1: 7,
            level2: 2,
            user: 5,
        });
        store.merge(&[genre], now);
        store.save(&path).unwrap();
        let loaded = Store::load(&path).unwrap();
        let _ = fs::remove_file(&path);
        assert_eq!(loaded.events.len(), 1);
        assert_eq!(loaded.events[0].title, "A");
        assert_eq!(loaded.events[0].genre.unwrap().level2, 2);
        assert_eq!(
            loaded.coverage("isdb-t", 473_142_000, 0x0400).updated_at,
            Some(now)
        );
    }

    /// [GUIDELOAD] A fixture path that does not depend on the test's cwd.
    fn fixture(name: &str) -> std::path::PathBuf {
        std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("tests/fixtures")
            .join(name)
    }

    /// [GUIDELOAD] A bounded load: the loader runs on its own thread and the
    /// test fails at `bound` instead of hanging the suite. A regression that
    /// reintroduces superlinear work leaves that thread spinning; the test
    /// process exit kills it after the suite reports the failure.
    fn load_within(path: &std::path::Path, bound: Duration) -> Result<Store, String> {
        let (sender, receiver) = std::sync::mpsc::channel();
        let display = path.display().to_string();
        let path = path.to_path_buf();
        std::thread::spawn(move || {
            let _ = sender.send(Store::load(&path));
        });
        match receiver.recv_timeout(bound) {
            Ok(result) => result,
            Err(error) => {
                panic!("guide load of {display} did not finish within {bound:?}: {error:?}")
            }
        }
    }

    /// [GUIDELOAD] The whole startup step is a boot step; five seconds is
    /// ~250x the measured ~20 ms and far below a watchdog's patience.
    const LOAD_BOUND: Duration = Duration::from_secs(5);

    #[test]
    fn the_23_49_store_loads_in_bounded_time_with_its_full_shape() {
        // The exact 1,187,159-byte store from 2026-11-17 23:49. Before the fix
        // the load took ~238 s at 100% CPU (one core); 5 s bound, ~20 ms met.
        let started = Instant::now();
        let store = load_within(&fixture("guide-hang-fixture.json"), LOAD_BOUND)
            .expect("the 23:49 guide store loads");
        let elapsed = started.elapsed();
        assert_eq!(store.event_count(), 3_917);
        assert_eq!(store.service_keys().len(), 73);
        assert_eq!(store.updated_at(), 1_794_926_973);
        assert_eq!(
            store
                .window("isdb-t", 551_142_000, 1032, 1_794_916_800, 1_795_532_160)
                .len(),
            456
        );
        let coverage = store.coverage("isdb-t", 515_142_000, 23610);
        assert_eq!(coverage.first_event, Some(1_794_938_400));
        assert_eq!(coverage.last_event, Some(1_795_503_000));
        assert_eq!(coverage.updated_at, Some(1_794_923_624));
        assert!(
            elapsed < LOAD_BOUND,
            "the 23:49 store took {elapsed:?} to load"
        );
    }

    #[test]
    fn the_minimised_extract_loads_in_bounded_time() {
        // [GUIDELOAD] 700 of the 3,917 events (the ones with the longest
        // desc_long), 342,685 bytes, 34 services. The same file took ~26 s in
        // the old loader (=> the observed 3917-event store's ~238 s), so it is
        // the regression fixture: it must stay inside the same bound.
        let store = load_within(&fixture("guide-hang-min.json"), LOAD_BOUND)
            .expect("the minimised extract loads");
        assert_eq!(store.event_count(), 700);
        assert_eq!(store.service_keys().len(), 34);
    }

    /// [GUIDELOAD] A tiny valid store for the budget refusal tests.
    fn two_event_store() -> String {
        let one = |id: u16| {
            format!(
                "{{\"band\":\"isdb-t\",\"freq_hz\":1,\"service_id\":1,\"event_id\":{id},\"start\":1800000000,\"duration\":60,\"title\":\"t\",\"desc\":\"\",\"desc_long\":\"\",\"genre\":null}}"
            )
        };
        format!(
            "{{\"version\":1,\"updated_at\":1800000000,\"coverage\":[{{\"band\":\"isdb-t\",\"freq_hz\":1,\"service_id\":1,\"updated_at\":1800000000}},{{\"band\":\"isdb-t\",\"freq_hz\":1,\"service_id\":2,\"updated_at\":1800000000}}],\"events\":[{},{}]}}",
            one(1),
            one(2)
        )
    }

    fn temp_store(name: &str, text: &str) -> std::path::PathBuf {
        let path = std::env::temp_dir().join(format!(
            "xit-guide-limit-{}-{}-{}.json",
            std::process::id(),
            name,
            crate::scan::now_unix()
        ));
        fs::write(&path, text).expect("write the temp store");
        path
    }

    #[test]
    fn a_store_over_the_byte_budget_is_refused_not_read() {
        let path = temp_store("bytes", &two_event_store());
        let error = Store::load_with_limits(
            &path,
            LoadLimits {
                bytes: 16,
                coverage: 10,
                events: 10,
            },
        )
        .expect_err("a store over the byte budget is refused");
        let _ = fs::remove_file(&path);
        assert!(error.contains("bytes"), "{error}");
    }

    #[test]
    fn a_store_over_the_coverage_budget_is_refused() {
        let path = temp_store("coverage", &two_event_store());
        let error = Store::load_with_limits(
            &path,
            LoadLimits {
                bytes: MAX_STORE_BYTES,
                coverage: 1,
                events: 10,
            },
        )
        .expect_err("a store over the coverage budget is refused");
        let _ = fs::remove_file(&path);
        assert!(error.contains("coverage"), "{error}");
    }

    #[test]
    fn a_store_over_the_event_budget_is_refused() {
        let path = temp_store("events", &two_event_store());
        let error = Store::load_with_limits(
            &path,
            LoadLimits {
                bytes: MAX_STORE_BYTES,
                coverage: 10,
                events: 1,
            },
        )
        .expect_err("a store over the event budget is refused");
        let _ = fs::remove_file(&path);
        assert!(error.contains("events"), "{error}");
    }

    #[test]
    fn a_store_that_is_not_a_regular_file_is_refused() {
        let dir = std::env::temp_dir().join(format!(
            "xit-guide-not-a-file-{}-{}",
            std::process::id(),
            crate::scan::now_unix()
        ));
        fs::create_dir_all(&dir).expect("create the directory");
        let error = Store::load(&dir).expect_err("a directory is not a store");
        let _ = fs::remove_dir(&dir);
        assert!(error.contains("regular file"), "{error}");
    }

    #[test]
    fn the_default_budgets_accept_the_23_49_store() {
        let store =
            Store::load_with_limits(&fixture("guide-hang-fixture.json"), LoadLimits::DEFAULT)
                .expect("the live store is inside the default budgets");
        assert_eq!(store.event_count(), 3_917);
        assert_eq!(store.service_keys().len(), 73);
    }

    /// [GHOSTDEDUP] Loading a ghosted guide store moves events to the scan
    /// store's home frequency, merges by event id (the home copy wins), and
    /// collapses the duplicate coverage records.
    #[test]
    fn loading_a_ghosted_guide_moves_events_to_the_home_frequency() {
        let mut store = Store::new();
        let base = 1_800_000_000u64;
        let mut home = event(0x0400, 1, base + 100, 600, "Home title");
        home.freq_hz = 473_142_000;
        let mut ghost_conflict = event(0x0400, 1, base + 100, 600, "Ghost title");
        ghost_conflict.freq_hz = 479_142_000;
        let mut ghost_only = event(0x0400, 2, base + 1_000, 600, "Only on ghost");
        ghost_only.freq_hz = 479_142_000;
        store.events = vec![home, ghost_conflict, ghost_only];
        store.coverage = vec![
            ServiceCoverage {
                band: "isdb-t".to_string(),
                freq_hz: 473_142_000,
                onid: 0,
                tsid: 0,
                service_id: 0x0400,
                updated_at: 10,
                last_seen: 0,
            },
            ServiceCoverage {
                band: "isdb-t".to_string(),
                freq_hz: 479_142_000,
                onid: 0,
                tsid: 0,
                service_id: 0x0400,
                updated_at: 20,
                last_seen: 0,
            },
        ];
        let path = temp_store("ghostdedup", "{}");
        store.save(&path).expect("save");
        let mut homes = HomeMap::new();
        homes.insert(
            (crate::scan::Target::Terrestrial, 0x0400),
            Home {
                freq_hz: 473_142_000,
                onid: 0,
                tsid: 0,
            },
        );
        let (loaded, report) = Store::load_with_homes(&path, &homes).expect("load");
        let _ = fs::remove_file(&path);
        assert_eq!(report.events_moved, 1);
        assert_eq!(report.events_dropped, 1);
        assert_eq!(report.coverage_collapsed, 1);
        assert_eq!(loaded.events.len(), 2);
        assert!(loaded
            .events
            .iter()
            .all(|event| event.freq_hz == 473_142_000));
        let kept = loaded
            .events
            .iter()
            .find(|event| event.event_id == 1)
            .expect("event 1");
        assert_eq!(kept.title, "Home title", "the home copy wins conflicts");
        assert_eq!(loaded.coverage.len(), 1);
        /* The reservation key (band, freq, service, event) still resolves on
         * the home entry; the ghost frequency no longer has that event. */
        let reserved = loaded
            .find_event("isdb-t", 473_142_000, 0x0400, 1, Some(base + 100), base)
            .expect("a home reservation still resolves");
        assert_eq!(reserved.title, "Home title");
        assert!(loaded
            .find_event("isdb-t", 479_142_000, 0x0400, 1, None, base)
            .is_none());
    }

    /// One presentation column with no recovered home identity: this is the
    /// `(band, freq_hz)` fallback path.
    fn column(freq_hz: u64, service_id: u16, name: &str) -> Column {
        Column {
            band: "isdb-t".to_string(),
            freq_hz,
            service_id,
            name: name.to_string(),
            home: None,
        }
    }

    /// One terrestrial column with its SDT home identity.
    fn home_column(freq_hz: u64, service_id: u16, name: &str, onid: u16, tsid: u16) -> Column {
        Column {
            home: Some((onid, tsid)),
            ..column(freq_hz, service_id, name)
        }
    }

    fn add_events(
        store: &mut Store,
        band: &str,
        freq_hz: u64,
        service_id: u16,
        base: u64,
        count: u64,
        title: impl Fn(u64) -> String,
    ) {
        for index in 0..count {
            let mut item = event(
                service_id,
                index as u16 + 1,
                base + index * 600,
                300,
                &title(index),
            );
            item.band = band.to_string();
            item.freq_hz = freq_hz;
            store.events.push(item);
        }
    }

    /// [GHOSTDEDUP] The live terrestrial store's shape at authoring time (42
    /// service entries for 10 stations, because each mux carries 4-5 mirrored
    /// sub-services). [MIRRORV2-AMEND] Every service is a true simulcast, so
    /// containment still keeps exactly one column per station.
    #[test]
    fn a_42_entry_ten_station_store_collapses_to_ten_columns() {
        let base = 473_142_000u64;
        let now = 1_800_000_000u64;
        let shapes = [5usize, 5, 4, 4, 4, 4, 4, 4, 4, 4];
        let mut store = Store::new();
        let mut columns = Vec::new();
        for (group, count) in shapes.iter().enumerate() {
            let freq = base + (group as u64) * 6_000_000;
            for sub in 0..*count {
                let service = 1000 + (group as u16) * 10 + sub as u16;
                columns.push(column(freq, service, &format!("station {group}")));
                for id in 1..=4u16 {
                    let mut item = event(
                        service,
                        id,
                        now + (id as u64) * 600,
                        300,
                        &format!("Programme {id}"),
                    );
                    item.freq_hz = freq;
                    store.events.push(item);
                }
            }
        }
        assert_eq!(columns.len(), 42);
        let keep = mirrored_columns(&store, &columns, now, now + 86_400);
        let shown = keep.iter().filter(|keep| **keep).count();
        println!("mirrorv2-amend terrestrial fixture: before 42 column(s), after {shown}");
        assert_eq!(shown, 10);
        assert_eq!(store.event_count(), 42 * 4, "the store keeps every event");
    }

    /// [MIRRORV2-AMEND] The case DECIDE-GUIDE names: a simulcast sub collapses
    /// on aligned start + title, while a sub that splits to a different
    /// programme keeps its column even when every slot boundary is shared.
    #[test]
    fn mirrored_sub_services_collapse_but_a_divergent_one_survives() {
        let base = 1_800_000_000u64;
        let freq = 521_142_000u64;
        let mut store = Store::new();
        add_events(&mut store, "isdb-t", freq, 1056, base, 4, |id| {
            format!("Programme {id}")
        });
        add_events(&mut store, "isdb-t", freq, 1057, base, 4, |id| {
            format!("Programme {id}")
        });
        add_events(&mut store, "isdb-t", freq, 1058, base, 4, |id| {
            format!("高校野球 {id}")
        });
        let columns = vec![
            column(freq, 1056, "primary"),
            column(freq, 1057, "simulcast"),
            column(freq, 1058, "split"),
        ];
        let keep = mirrored_columns(&store, &columns, base, base + 86_400);
        assert_eq!(keep, vec![true, false, true]);
    }

    /// [MIRRORV2-AMEND] One-directional containment: extra primary events never
    /// block a collapse, and the 90% boundary is inclusive.
    #[test]
    fn containment_is_one_directional_and_the_ninety_percent_boundary_is_inclusive() {
        let base = 1_800_000_000u64;
        let freq = 473_142_000u64;
        let mut store = Store::new();
        add_events(&mut store, "isdb-t", freq, 1056, base, 20, |id| {
            format!("Programme {id}")
        });
        /* Ten sub events, nine match: exactly 90%, collapses. */
        for index in 0..9u64 {
            let mut item = event(
                1057,
                index as u16 + 1,
                base + index * 600,
                300,
                &format!("Programme {index}"),
            );
            item.freq_hz = freq;
            store.events.push(item);
        }
        let mut split = event(1057, 90, base + 9 * 600, 300, "Split");
        split.freq_hz = freq;
        store.events.push(split);
        /* Ten sub events, eight match: 80%, keeps its own column. */
        for index in 0..8u64 {
            let mut item = event(
                1058,
                index as u16 + 1,
                base + index * 600,
                300,
                &format!("Programme {index}"),
            );
            item.freq_hz = freq;
            store.events.push(item);
        }
        for index in 8..10u64 {
            let mut item = event(1058, index as u16 + 1, base + index * 600, 300, "Split");
            item.freq_hz = freq;
            store.events.push(item);
        }
        let columns = vec![
            column(freq, 1056, "primary"),
            column(freq, 1057, "ninety"),
            column(freq, 1058, "eighty"),
        ];
        let keep = mirrored_columns(&store, &columns, base, base + 86_400);
        assert_eq!(keep, vec![true, false, true]);
    }

    /// [MIRRORV2-AMEND] An empty (or whitespace-only) title is counted in the
    /// sub-service denominator and can never match, so a sub whose titles are
    /// missing fails the threshold instead of collapsing on starts alone.
    #[test]
    fn an_empty_title_event_never_matches() {
        let base = 1_800_000_000u64;
        let freq = 473_142_000u64;
        let mut store = Store::new();
        add_events(&mut store, "isdb-t", freq, 1056, base, 10, |id| {
            format!("Programme {id}")
        });
        /* 8 matching + 2 empty titles = 80%: must keep its column. */
        for index in 0..8u64 {
            let mut item = event(
                1057,
                index as u16 + 1,
                base + index * 600,
                300,
                &format!("Programme {index}"),
            );
            item.freq_hz = freq;
            store.events.push(item);
        }
        for index in 8..10u64 {
            let mut item = event(1057, index as u16 + 1, base + index * 600, 300, "");
            item.freq_hz = freq;
            store.events.push(item);
        }
        /* A whitespace-only title is equally untitled. */
        for index in 0..8u64 {
            let mut item = event(
                1058,
                index as u16 + 1,
                base + index * 600,
                300,
                &format!("Programme {index}"),
            );
            item.freq_hz = freq;
            store.events.push(item);
        }
        for index in 8..10u64 {
            let mut item = event(1058, index as u16 + 1, base + index * 600, 300, "　");
            item.freq_hz = freq;
            store.events.push(item);
        }
        /* A full simulcast still collapses. */
        add_events(&mut store, "isdb-t", freq, 1059, base, 10, |id| {
            format!("Programme {id}")
        });
        let columns = vec![
            column(freq, 1056, "primary"),
            column(freq, 1057, "empty titles"),
            column(freq, 1058, "space titles"),
            column(freq, 1059, "simulcast"),
        ];
        let keep = mirrored_columns(&store, &columns, base, base + 86_400);
        assert_eq!(keep, vec![true, true, true, false]);
    }

    /// [MIRRORV2-AMEND] Presentation-only title normalisation: full-width ASCII,
    /// the ideographic space and ASCII case are not programme differences.
    #[test]
    fn title_normalisation_ignores_width_spacing_and_case() {
        let base = 1_800_000_000u64;
        let freq = 521_142_000u64;
        let mut store = Store::new();
        add_events(&mut store, "isdb-t", freq, 1056, base, 4, |id| {
            format!("ＮＨＫ　ニュース {id}")
        });
        add_events(&mut store, "isdb-t", freq, 1057, base, 4, |id| {
            format!("nhk ニュース  {id}")
        });
        let columns = vec![
            column(freq, 1056, "primary"),
            column(freq, 1057, "normalised"),
        ];
        let keep = mirrored_columns(&store, &columns, base, base + 86_400);
        assert_eq!(keep, vec![true, false]);
    }

    /// [MIRRORV2-AMEND] The threshold is evaluated over the INTERSECTION of the
    /// two services' event ranges, not the whole requested window. A sub that
    /// matches the primary only where both have data collapses; its later
    /// divergent events are outside the overlap and do not count.
    #[test]
    fn containment_uses_the_overlapping_window_only() {
        let base = 1_800_000_000u64;
        let freq = 521_142_000u64;
        let mut store = Store::new();
        add_events(&mut store, "isdb-t", freq, 1056, base, 3, |id| {
            format!("Programme {id}")
        });
        /* Two matching events inside the primary range, three divergent ones
         * after it: 2/2 in the overlap, 2/5 over the requested window. */
        for index in 0..2u64 {
            let mut item = event(
                1057,
                index as u16 + 1,
                base + index * 600,
                300,
                &format!("Programme {index}"),
            );
            item.freq_hz = freq;
            store.events.push(item);
        }
        for index in 0..3u64 {
            let mut item = event(
                1057,
                10 + index as u16,
                base + 1_800 + index * 600,
                300,
                "Split",
            );
            item.freq_hz = freq;
            store.events.push(item);
        }
        /* No range overlap at all: never collapses. */
        for index in 0..2u64 {
            let mut item = event(
                1058,
                index as u16 + 1,
                base + 20_000 + index * 600,
                300,
                "Late",
            );
            item.freq_hz = freq;
            store.events.push(item);
        }
        let columns = vec![
            column(freq, 1056, "primary"),
            column(freq, 1057, "overlap"),
            column(freq, 1058, "no overlap"),
        ];
        let keep = mirrored_columns(&store, &columns, base, base + 86_400);
        assert_eq!(keep, vec![true, false, true]);
    }

    /// [MIRRORV2-AMEND] Terrestrial grouping is by the SDT home `(onid, tsid)`,
    /// not by the visited frequency: a ghost-frequency simulcast collapses into
    /// the same station. A service with a different home identity (or none)
    /// never joins that group.
    #[test]
    fn home_identity_groups_across_ghost_frequencies() {
        let base = 1_800_000_000u64;
        let primary_freq = 521_142_000u64;
        let ghost_freq = 527_142_000u64;
        let mut store = Store::new();
        add_events(&mut store, "isdb-t", primary_freq, 1056, base, 4, |id| {
            format!("Programme {id}")
        });
        add_events(&mut store, "isdb-t", ghost_freq, 1057, base, 4, |id| {
            format!("Programme {id}")
        });
        add_events(&mut store, "isdb-t", primary_freq, 1058, base, 4, |id| {
            format!("Programme {id}")
        });
        add_events(&mut store, "isdb-t", primary_freq, 1059, base, 4, |id| {
            format!("Programme {id}")
        });
        let columns = vec![
            home_column(primary_freq, 1056, "primary", 4, 32740),
            home_column(ghost_freq, 1057, "ghost simulcast", 4, 32740),
            home_column(primary_freq, 1058, "other mux", 4, 32739),
            column(primary_freq, 1059, "unknown home"),
        ];
        let keep = mirrored_columns(&store, &columns, base, base + 86_400);
        assert_eq!(keep, vec![true, false, true, true]);
    }

    /// [MIRRORV2-AMEND] Satellite output must stay byte-identical to v1, so
    /// `isdb-s` keeps the old symmetric signature predicate. 2/2 contained
    /// would collapse under the amended rule, but v1's two-sided test keeps the
    /// column because the 2 events are not 90% of the primary's 20.
    #[test]
    fn satellite_keeps_the_v1_symmetric_predicate() {
        let base = 1_800_000_000u64;
        let freq = 11_727_480_000u64;
        let mut store = Store::new();
        add_events(&mut store, "isdb-s", freq, 161, base, 20, |id| {
            format!("Programme {id}")
        });
        add_events(&mut store, "isdb-s", freq, 162, base, 2, |id| {
            format!("Programme {id}")
        });
        let satellite = vec![
            Column {
                band: "isdb-s".to_string(),
                ..column(freq, 161, "BS primary")
            },
            Column {
                band: "isdb-s".to_string(),
                ..column(freq, 162, "BS sub")
            },
        ];
        let keep = mirrored_columns(&store, &satellite, base, base + 86_400);
        assert_eq!(
            keep,
            vec![true, true],
            "v1 satellite behaviour is unchanged"
        );
        /* The same shape on terrestrial is one-directional and collapses. */
        let mut terrestrial_store = Store::new();
        add_events(
            &mut terrestrial_store,
            "isdb-t",
            freq,
            161,
            base,
            20,
            |id| format!("Programme {id}"),
        );
        add_events(&mut terrestrial_store, "isdb-t", freq, 162, base, 2, |id| {
            format!("Programme {id}")
        });
        let mut terrestrial = satellite.clone();
        for column in &mut terrestrial {
            column.band = "isdb-t".to_string();
        }
        let keep = mirrored_columns(&terrestrial_store, &terrestrial, base, base + 86_400);
        assert_eq!(keep, vec![true, false]);
    }

    /// [MIRRORV2-AMEND] Collapse is presentation-only: the store keeps every
    /// event and the collapsed service still resolves by its own identity, so
    /// it stays tunable and recordable.
    #[test]
    fn a_collapsed_column_stays_in_the_store_and_still_resolves() {
        let base = 1_800_000_000u64;
        let freq = 521_142_000u64;
        let mut store = Store::new();
        add_events(&mut store, "isdb-t", freq, 1056, base, 4, |id| {
            format!("Programme {id}")
        });
        add_events(&mut store, "isdb-t", freq, 1057, base, 4, |id| {
            format!("Programme {id}")
        });
        let columns = vec![
            column(freq, 1056, "primary"),
            column(freq, 1057, "simulcast"),
        ];
        let keep = mirrored_columns(&store, &columns, base, base + 86_400);
        assert_eq!(keep, vec![true, false]);
        assert_eq!(store.event_count(), 8);
        assert!(store.events.iter().any(|event| event.band == "isdb-t"
            && event.freq_hz == freq
            && event.service_id == 1057));
        let event = store
            .find_event("isdb-t", freq, 1057, 2, Some(base + 600), base)
            .expect("the collapsed service is still recordable");
        assert_eq!(event.title, "Programme 1");
    }

    /// One service's events inside a window, as the collapse sees them.
    fn events_of<'a>(
        store: &'a Store,
        band: &str,
        freq_hz: u64,
        service_id: u16,
        from: u64,
        to: u64,
    ) -> Vec<&'a Event> {
        store
            .events
            .iter()
            .filter(|event| {
                event.start != 0
                    && event.band == band
                    && event.freq_hz == freq_hz
                    && event.service_id == service_id
                    && event.overlaps(from, to)
            })
            .collect()
    }

    fn ratio(matched: usize, total: usize) -> String {
        if total == 0 {
            "empty".to_string()
        } else {
            format!(
                "{matched}/{total} = {:.1}%",
                matched as f64 * 100.0 / total as f64
            )
        }
    }

    /// [MIRRORV2-AMEND] The mandatory live-data gate. It runs the shipped
    /// predicate over the fresh bench exports (`GET /api/guide` 8-day and
    /// `/api/scan`) and over the 2026-11-17 23:49 complete store used by the
    /// TITLEFIX acceptance, after applying TITLEFIX's own shared-title fill.
    /// Ignored by default because the documents live outside the tree:
    ///
    /// ```text
    /// MIRRORV2_AMEND_LIVE_GUIDE=.../xit-guide-8d.json     /// MIRRORV2_AMEND_LIVE_SCAN=.../xit-scan-api.json     /// cargo test -- --ignored --nocapture mirrorv2_amend_live_and_titlefix_tables
    /// ```
    #[test]
    #[ignore = "needs the live /api/guide + /api/scan exports"]
    fn mirrorv2_amend_live_and_titlefix_tables() {
        let guide_path = std::env::var("MIRRORV2_AMEND_LIVE_GUIDE")
            .expect("MIRRORV2_AMEND_LIVE_GUIDE names the /api/guide export");
        let scan_path = std::env::var("MIRRORV2_AMEND_LIVE_SCAN")
            .expect("MIRRORV2_AMEND_LIVE_SCAN names the /api/scan export");
        let guide = json::parse(&fs::read_to_string(&guide_path).expect("read guide export"))
            .expect("parse guide export");
        let scan = json::parse(&fs::read_to_string(&scan_path).expect("read scan export"))
            .expect("parse scan export");
        let from = guide.get("from").and_then(Value::as_u64).expect("from");
        let to = guide.get("to").and_then(Value::as_u64).expect("to");

        /* ---------------------------------------------------- live exports */
        let mut store = Store::new();
        let mut present: HashSet<(u64, u16)> = HashSet::new();
        for service in guide
            .get("services")
            .and_then(Value::as_array)
            .expect("guide services")
        {
            let band = service
                .get("band")
                .and_then(Value::as_str)
                .expect("band")
                .to_string();
            let freq_hz = service
                .get("freq_hz")
                .and_then(Value::as_u64)
                .expect("freq");
            let service_id = service
                .get("service_id")
                .and_then(Value::as_u64)
                .expect("service_id") as u16;
            if band == "isdb-t" {
                present.insert((freq_hz, service_id));
            }
            for item in service
                .get("events")
                .and_then(Value::as_array)
                .expect("events")
            {
                store.events.push(Event {
                    band: band.clone(),
                    freq_hz,
                    onid: 0,
                    tsid: 0,
                    service_id,
                    event_id: item.get("event_id").and_then(Value::as_u64).unwrap_or(0) as u16,
                    start: item.get("start").and_then(Value::as_u64).expect("start"),
                    duration: item.get("duration").and_then(Value::as_u64).unwrap_or(0),
                    version: 0,
                    table_id: 0,
                    title: item
                        .get("title")
                        .and_then(Value::as_str)
                        .unwrap_or("")
                        .to_string(),
                    desc: String::new(),
                    desc_long: String::new(),
                    genre: None,
                });
            }
        }

        let mut scan_columns: Vec<Column> = Vec::new();
        let mut hidden = 0usize;
        let mut observable = Vec::new();
        let mut groups: Vec<(u64, Vec<Column>)> = Vec::new();
        for row in scan
            .get("targets")
            .and_then(|targets| targets.get("terrestrial"))
            .and_then(|section| section.get("results"))
            .and_then(Value::as_array)
            .expect("terrestrial results")
        {
            let freq_hz = row.get("freq_hz").and_then(Value::as_u64).expect("freq");
            let mut row_columns = Vec::new();
            for service in row
                .get("services")
                .and_then(Value::as_array)
                .expect("services")
            {
                let service_id = service
                    .get("service_id")
                    .and_then(Value::as_u64)
                    .expect("service_id") as u16;
                let column = Column {
                    band: "isdb-t".to_string(),
                    freq_hz,
                    service_id,
                    name: service
                        .get("service_name")
                        .and_then(Value::as_str)
                        .unwrap_or("")
                        .to_string(),
                    /* The exported /api/scan does not serialise the SDT home
                     * identity, so this evaluation uses the documented
                     * (band, freq) fallback. The home grouping is covered by
                     * the unit test above. */
                    home: None,
                };
                scan_columns.push(column.clone());
                if present.contains(&(freq_hz, service_id)) {
                    observable.push(column.clone());
                    row_columns.push(column);
                } else {
                    hidden += 1;
                }
            }
            groups.push((freq_hz, row_columns));
        }
        let keep = mirrored_columns(&store, &observable, from, to);
        let mut visible_table = String::new();
        let mut offset = 0usize;
        for (freq_hz, columns) in &groups {
            visible_table.push_str(&format!("station {freq_hz}\n"));
            let first = offset;
            for (index, column) in columns.iter().enumerate() {
                let primary = &observable[first];
                let primary_events =
                    events_of(&store, "isdb-t", *freq_hz, primary.service_id, from, to);
                let events = events_of(&store, "isdb-t", *freq_hz, column.service_id, from, to);
                let ratio = if index == 0 {
                    "primary".to_string()
                } else {
                    containment_counts(&primary_events, &events)
                        .map(|(matched, total)| ratio(matched, total))
                        .unwrap_or_else(|| "no overlap".to_string())
                };
                let verdict = if keep[first + index] {
                    "KEEP"
                } else {
                    "collapse"
                };
                visible_table.push_str(&format!(
                    "  {:5} {:<24} n={:3} {verdict:<8} {ratio}\n",
                    column.service_id,
                    column.name,
                    events.len()
                ));
                offset += 1;
            }
            let _ = first;
        }
        println!(
            "MIRRORV2-AMEND live: {} scan columns, {} observable in /api/guide, \
             {hidden} v1-hidden; {} kept among observable; window {} h\n{visible_table}",
            scan_columns.len(),
            observable.len(),
            keep.iter().filter(|keep| **keep).count(),
            to.saturating_sub(from) / 3_600
        );
        /* The named live cases that ARE observable. */
        let keep_for = |service: u16| -> Option<bool> {
            observable
                .iter()
                .position(|column| column.service_id == service)
                .map(|index| keep[index])
        };
        let pct_for = |freq: u64, primary: u16, service: u16| -> String {
            let prim = events_of(&store, "isdb-t", freq, primary, from, to);
            let sub = events_of(&store, "isdb-t", freq, service, from, to);
            containment_counts(&prim, &sub)
                .map(|(matched, total)| ratio(matched, total))
                .unwrap_or_else(|| "no overlap".to_string())
        };
        println!(
            "MIRRORV2-AMEND live named: MX2 {} keep={:?}; NHK1025 {} keep={:?}; \
             Nikkei1041 {} keep={:?}",
            pct_for(515_142_000, 23608, 23610),
            keep_for(23610),
            pct_for(557_142_000, 1024, 1025),
            keep_for(1025),
            pct_for(545_142_000, 1040, 1041),
            keep_for(1041)
        );
        assert_eq!(keep_for(23610), Some(true), "MX2 diverges and must survive");
        /* NHK-G 1025 is window-dependent: 94.0% in the 24 h display window
         * (collapses) but 47.8% over 8 days (survives). Its outcome is printed,
         * not asserted, so either exported window can drive this gate. */

        /* Satellite parity: every satellite column keeps the v1 decision. */
        let mut satellite: Vec<Column> = Vec::new();
        for target in ["bs", "cs"] {
            for row in scan
                .get("targets")
                .and_then(|targets| targets.get(target))
                .and_then(|section| section.get("results"))
                .and_then(Value::as_array)
                .expect("satellite results")
            {
                let freq_hz = row.get("freq_hz").and_then(Value::as_u64).expect("freq");
                for service in row
                    .get("services")
                    .and_then(Value::as_array)
                    .expect("services")
                {
                    satellite.push(Column {
                        band: "isdb-s".to_string(),
                        freq_hz,
                        service_id: service
                            .get("service_id")
                            .and_then(Value::as_u64)
                            .expect("service_id") as u16,
                        name: service
                            .get("service_name")
                            .and_then(Value::as_str)
                            .unwrap_or("")
                            .to_string(),
                        home: None,
                    });
                }
            }
        }
        let satellite_keep = mirrored_columns(&store, &satellite, from, to);
        let satellite_shown = satellite_keep.iter().filter(|keep| **keep).count();
        println!(
            "MIRRORV2-AMEND satellite: {} column(s), {satellite_shown} kept (v1 path)",
            satellite.len()
        );
        assert_eq!(satellite.len(), 86, "86 live satellite columns");
        /* BS-TBS 163 is v1-hidden and therefore absent from /api/guide, so it
         * enters this evaluation with no events like the terrestrial hidden
         * columns; all 86 observable columns keep the v1 decision. */
        assert_eq!(
            satellite_shown, 86,
            "every observable satellite column keeps v1"
        );

        /* ------------------------------------ TITLEFIX acceptance fixture */
        let mut fixture_store =
            Store::load(&fixture("guide-hang-fixture.json")).expect("load the 23:49 store");
        let touched: Vec<(String, u64, u16)> = fixture_store.service_keys();
        fill_shared_titles(&mut fixture_store, &touched);
        let fixture_from = fixture_store
            .events
            .iter()
            .map(|event| event.start)
            .min()
            .expect("fixture events");
        let fixture_to = fixture_store
            .events
            .iter()
            .map(Event::end)
            .max()
            .expect("fixture events");
        let cases: Vec<(&str, u64, u16, Vec<u16>)> = vec![
            ("Fuji", 521_142_000, 1056, vec![1057, 1058]),
            ("ETV (1032 primary)", 551_142_000, 1032, vec![1033, 1034]),
            ("ETV (1034 primary)", 551_142_000, 1034, vec![1032, 1033]),
            ("TOKYO MX", 515_142_000, 23608, vec![23609, 23610]),
            ("NHK-G", 557_142_000, 1024, vec![1025]),
            ("NTV", 545_142_000, 1040, vec![1041]),
            ("TV Tokyo", 533_142_000, 1074, vec![1072, 1073]),
            ("TV Asahi", 539_142_000, 1064, vec![1065, 1066]),
            ("TV Saitama", 611_142_000, 29754, vec![29752, 29753]),
            ("Toshima", 617_142_000, 23672, vec![23673]),
        ];
        println!("MIRRORV2-AMEND TITLEFIX acceptance fixture (23:49 store + shared-title fill)");
        for (label, freq, primary, subs) in cases {
            let primary_events = events_of(
                &fixture_store,
                "isdb-t",
                freq,
                primary,
                fixture_from,
                fixture_to,
            );
            for sub in subs {
                let events = events_of(
                    &fixture_store,
                    "isdb-t",
                    freq,
                    sub,
                    fixture_from,
                    fixture_to,
                );
                let (matched, total) =
                    containment_counts(&primary_events, &events).unwrap_or((0, 0));
                let percent = if total == 0 {
                    0.0
                } else {
                    matched as f64 * 100.0 / total as f64
                };
                println!(
                    "  {label:<20} {} -> {} {} {}",
                    primary,
                    sub,
                    ratio(matched, total),
                    if total > 0 && percent >= 90.0 {
                        "collapse"
                    } else {
                        "KEEP"
                    }
                );
            }
        }
        let fuji_primary = events_of(
            &fixture_store,
            "isdb-t",
            521_142_000,
            1056,
            fixture_from,
            fixture_to,
        );
        let fuji_sub = events_of(
            &fixture_store,
            "isdb-t",
            521_142_000,
            1057,
            fixture_from,
            fixture_to,
        );
        assert_eq!(
            containment_counts(&fuji_primary, &fuji_sub),
            Some((23, 23)),
            "the TITLEFIX acceptance fixture proves Fuji 1057 is a 100% simulcast"
        );
    }

    #[test]
    fn an_event_window_that_overflows_saturates_instead_of_panicking() {
        // `end` is public arithmetic on stored data; a saturated sum keeps a
        // hostile row out of reach of a debug-build overflow panic.
        let huge = event(0x0400, 1, 1_800_000_000, u64::MAX, "overflow");
        assert_eq!(huge.end(), u64::MAX);
        let mut store = Store::new();
        store.events.push(huge);
        assert!(!store.prune(1_800_000_000));
        assert_eq!(store.events.len(), 1);
    }

    /// [GUIDE-SI-KEY] The write path keys by the SI triple, so the same
    /// service/event on a ghost frequency is the same row; a different TSID is
    /// a different service.
    #[test]
    fn the_write_path_keys_by_the_si_triple_not_the_visited_frequency() {
        let now = 1_800_000_000u64;
        let mut primary = event(0x0400, 1, now + 100, 600, "Primary");
        primary.onid = 4;
        primary.tsid = 0x4011;
        let mut ghost = primary.clone();
        ghost.freq_hz = 479_142_000;
        ghost.title = "Ghost copy".to_string();
        let mut other_ts = primary.clone();
        other_ts.tsid = 0x4012;
        other_ts.title = "Other transport".to_string();

        let mut store = Store::new();
        assert!(store.merge(&[primary.clone()], now));
        assert!(store.merge(&[ghost], now + 1));
        assert_eq!(store.events.len(), 1, "one SI identity, one event");
        assert_eq!(store.events[0].title, "Ghost copy");
        assert!(store.merge(&[other_ts], now + 2));
        assert_eq!(store.events.len(), 2, "another TSID is another service");
        assert_eq!(store.coverage.len(), 2);
        assert!(store
            .coverage
            .iter()
            .any(|entry| entry.tsid == 0x4011 && entry.last_seen == now + 1));
        assert!(store
            .coverage
            .iter()
            .any(|entry| entry.tsid == 0x4012 && entry.last_seen == now + 2));
    }

    /// [GUIDE-VERSION] An older EIT version is ignored even when its text is
    /// non-empty; the same version merges, and a newer one corrects the row.
    #[test]
    fn an_older_eit_version_never_replaces_a_newer_stored_event() {
        let now = 1_800_000_000u64;
        let mut store = Store::new();
        let mut five = event(0x0400, 7, now + 100, 600, "Version 5");
        five.onid = 4;
        five.tsid = 0x4011;
        five.version = 5;
        five.table_id = 0x50;
        assert!(store.merge(&[five], now));

        let mut older = event(0x0400, 7, now + 100, 600, "Stale version 4");
        older.onid = 4;
        older.tsid = 0x4011;
        older.version = 4;
        older.table_id = 0x50;
        store.merge(&[older], now + 1);
        assert_eq!(store.events.len(), 1);
        assert_eq!(store.events[0].title, "Version 5");
        assert_eq!(store.events[0].version, 5);

        let mut textless_same = event(0x0400, 7, now + 100, 600, "");
        textless_same.onid = 4;
        textless_same.tsid = 0x4011;
        textless_same.version = 5;
        textless_same.table_id = 0x50;
        store.merge(&[textless_same], now + 2);
        assert_eq!(store.events[0].title, "Version 5");

        let mut newer = event(0x0400, 7, now + 100, 600, "Version 6");
        newer.onid = 4;
        newer.tsid = 0x4011;
        newer.version = 6;
        newer.table_id = 0x50;
        store.merge(&[newer], now + 3);
        assert_eq!(store.events[0].title, "Version 6");
        assert_eq!(store.events[0].version, 6);

        /* A far-horizon copy (table 0x58) has its own version cycle. Its lower
         * number must not make it stale: TITLEFIX's field-wise merge applies,
         * so a non-empty corrected title still wins. */
        let mut far = event(0x0400, 7, now + 100, 600, "Far copy title");
        far.onid = 4;
        far.tsid = 0x4011;
        far.version = 1;
        far.table_id = 0x58;
        store.merge(&[far], now + 4);
        assert_eq!(store.events[0].title, "Far copy title");
        assert_eq!(store.events[0].version, 1);
    }

    /// [GUIDE-SI-KEY] A row re-keyed from a scan store that did not persist
    /// original_network_id has tsid but onid 0. The first capture that learns
    /// the ONID must upgrade it in place, not create a second row.
    #[test]
    fn an_unknown_onid_upgrades_in_place_instead_of_duplicating() {
        let now = 1_800_000_000u64;
        let mut unknown = event(0x0400, 7, now + 100, 600, "Unknown ONID");
        unknown.tsid = 0x4011;
        let mut store = Store::new();
        store.events = vec![unknown];
        store.coverage = vec![ServiceCoverage {
            band: "isdb-t".to_string(),
            freq_hz: 473_142_000,
            onid: 0,
            tsid: 0x4011,
            service_id: 0x0400,
            updated_at: 10,
            last_seen: now,
        }];
        let mut fresh = event(0x0400, 7, now + 100, 600, "Known ONID");
        fresh.onid = 4;
        fresh.tsid = 0x4011;
        store.merge(&[fresh], now + 1);
        assert_eq!(store.events.len(), 1, "one identity, one event");
        assert_eq!(store.events[0].onid, 4);
        assert_eq!(store.coverage.len(), 1);
        assert_eq!(store.coverage[0].onid, 4);
    }

    /// [GUIDE-SI-KEY]/[GUIDE-TTL] A legacy store loads, gains the scan store's
    /// SI identity without losing an event, and a missing `last_seen` defaults
    /// to the load time.
    #[test]
    fn a_legacy_store_rekeys_to_the_si_triple_at_load() {
        let now = 1_800_000_000u64;
        let mut store = Store::new();
        let mut first = event(0x0400, 1, now + 100, 600, "First");
        first.freq_hz = 479_142_000;
        let mut second = event(0x0400, 2, now + 800, 600, "Second");
        second.freq_hz = 479_142_000;
        store.events = vec![first, second];
        store.coverage = vec![ServiceCoverage {
            band: "isdb-t".to_string(),
            freq_hz: 479_142_000,
            onid: 0,
            tsid: 0,
            service_id: 0x0400,
            updated_at: 10,
            last_seen: 0,
        }];
        let path = temp_store("sikey", "{}");
        store.save(&path).expect("save the legacy store");

        let mut homes = HomeMap::new();
        homes.insert(
            (crate::scan::Target::Terrestrial, 0x0400),
            Home {
                freq_hz: 473_142_000,
                onid: 4,
                tsid: 0x4011,
            },
        );
        let (loaded, report) = Store::load_with_homes(&path, &homes).expect("load");
        let _ = fs::remove_file(&path);
        assert_eq!(report.events_rekeyed, 2);
        assert_eq!(report.services_rekeyed, 1);
        assert_eq!(report.last_seen_initialized, 1);
        assert_eq!(report.events_merged, 0);
        assert_eq!(report.services_expired, 0);
        assert_eq!(loaded.event_count(), 2, "no event lost in the re-key");
        assert_eq!(loaded.coverage.len(), 1);
        assert!(loaded
            .events
            .iter()
            .all(|row| row.tsid == 0x4011 && row.onid == 4 && row.freq_hz == 473_142_000));
        assert_eq!(loaded.coverage[0].last_seen, crate::scan::now_unix());

        /* The rewrite round-trips: a second load keeps the identity. */
        let path = temp_store("sikey-roundtrip", "{}");
        loaded.save(&path).expect("save the migrated store");
        let again = Store::load(&path).expect("reload");
        let _ = fs::remove_file(&path);
        assert_eq!(again.event_count(), 2);
        assert!(again.events.iter().all(|row| row.tsid == 0x4011));
    }

    /// [GUIDE-SI-KEY] A reservation placed before the migration names the
    /// frequency the service was visited on. After the load re-keys and moves
    /// the event to the SI home frequency, the same reservation lookup still
    /// resolves through `guide_find_event`'s stable quadruple.
    #[test]
    fn a_reservation_placed_before_the_migration_still_resolves_after_it() {
        let now = 1_800_000_000u64;
        let start = now + 600;
        let mut legacy = event(0x0400, 7, start, 600, "Reserved before the fix");
        legacy.freq_hz = 479_142_000;
        let mut store = Store::new();
        store.events = vec![legacy];
        store.coverage = vec![ServiceCoverage {
            band: "isdb-t".to_string(),
            freq_hz: 479_142_000,
            onid: 0,
            tsid: 0,
            service_id: 0x0400,
            updated_at: 10,
            last_seen: 0,
        }];
        let path = temp_store("sikey-reservation", "{}");
        store.save(&path).expect("save");
        let mut homes = HomeMap::new();
        homes.insert(
            (crate::scan::Target::Terrestrial, 0x0400),
            Home {
                freq_hz: 473_142_000,
                onid: 4,
                tsid: 0x4011,
            },
        );
        let (loaded, _) = Store::load_with_homes(&path, &homes).expect("load");
        let _ = fs::remove_file(&path);
        /* The recorded reservation key: the pre-migration visited frequency. */
        let found = loaded
            .find_event("isdb-t", 479_142_000, 0x0400, 7, Some(start), now)
            .expect("the pre-migration reservation lookup still fires");
        assert_eq!(found.title, "Reserved before the fix");
        assert_eq!(found.tsid, 0x4011);
        assert_eq!(found.freq_hz, 473_142_000);
    }

    /// [GUIDE-TTL] A service unseen for 14 days (and its events) is removed at
    /// load; a fresh service survives. Reservations live in another document
    /// and are not touched here.
    #[test]
    fn services_unseen_for_fourteen_days_expire_at_load_with_their_events() {
        let now = 1_800_000_000u64;
        let mut store = Store::new();
        let mut old = event(0x0400, 1, now + 100, 600, "Old service");
        old.onid = 4;
        old.tsid = 0x4011;
        let mut fresh = event(0x0401, 1, now + 100, 600, "Fresh service");
        fresh.onid = 4;
        fresh.tsid = 0x4012;
        store.events = vec![old, fresh];
        store.coverage = vec![
            ServiceCoverage {
                band: "isdb-t".to_string(),
                freq_hz: 473_142_000,
                onid: 4,
                tsid: 0x4011,
                service_id: 0x0400,
                updated_at: 10,
                last_seen: now - SERVICE_TTL_SECS - 1,
            },
            ServiceCoverage {
                band: "isdb-t".to_string(),
                freq_hz: 473_142_000,
                onid: 4,
                tsid: 0x4012,
                service_id: 0x0401,
                updated_at: 10,
                last_seen: now - SERVICE_TTL_SECS,
            },
        ];
        let path = temp_store("ttl", "{}");
        store.save(&path).expect("save");
        let (loaded, report) =
            Store::load_with_limits_homes_at(&path, LoadLimits::DEFAULT, &HomeMap::new(), now)
                .expect("load");
        let _ = fs::remove_file(&path);
        assert_eq!(report.services_expired, 1);
        assert_eq!(report.events_expired, 1);
        assert_eq!(loaded.event_count(), 1);
        assert_eq!(loaded.coverage.len(), 1);
        assert!(loaded.events[0].title == "Fresh service");
        assert!(loaded
            .find_event("isdb-t", 473_142_000, 0x0400, 1, Some(now + 100), now)
            .is_none());
        assert!(loaded
            .find_event("isdb-t", 473_142_000, 0x0401, 1, Some(now + 100), now)
            .is_some());
    }

    /// [GUIDE-SI-KEY] The live-store migration counts on a copy of a real
    /// store. Ignored by default because the store and the home-map JSON are
    /// local artifacts, not tree files:
    ///
    /// ```text
    /// GUIDE_SI_LIVE_STORE=.../xit-guide.json \
    /// GUIDE_SI_HOME_MAP=.../homes.json \
    /// cargo test -- --ignored --nocapture live_store_migration_counts
    /// ```
    #[test]
    #[ignore = "needs a live guide-store copy and a home-map JSON"]
    fn live_store_migration_counts() {
        let store_path = std::env::var("GUIDE_SI_LIVE_STORE")
            .expect("GUIDE_SI_LIVE_STORE names the guide-store copy");
        let map_path =
            std::env::var("GUIDE_SI_HOME_MAP").expect("GUIDE_SI_HOME_MAP names the home-map JSON");
        let text = fs::read_to_string(&map_path).expect("read the home map");
        let value = json::parse(&text).expect("parse the home map");
        let mut homes = HomeMap::new();
        for target in crate::scan::TARGETS {
            let Some(entries) = value.get(target.as_str()).and_then(Value::as_object) else {
                continue;
            };
            for (service, row) in entries {
                let Ok(service_id) = service.parse::<u16>() else {
                    continue;
                };
                let Some(freq_hz) = row.get("freq_hz").and_then(Value::as_u64) else {
                    continue;
                };
                homes.insert(
                    (target, service_id),
                    Home {
                        freq_hz,
                        onid: row.get("onid").and_then(Value::as_u64).unwrap_or(0) as u16,
                        tsid: row.get("tsid").and_then(Value::as_u64).unwrap_or(0) as u16,
                    },
                );
            }
        }
        let before_text = fs::read_to_string(&store_path).expect("read the store copy");
        let before = json::parse(&before_text).expect("parse the store copy");
        let before_events = before
            .get("events")
            .and_then(Value::as_array)
            .map(|rows| rows.len())
            .unwrap_or(0);
        let before_services = before
            .get("coverage")
            .and_then(Value::as_array)
            .map(|rows| rows.len())
            .unwrap_or(0);
        let (store, report) = Store::load_with_homes(Path::new(&store_path), &homes)
            .expect("the live store copy loads");
        println!(
            "GUIDE-SI-KEY live migration: {} event(s) / {} service(s) before; \
             rekeyed {} event(s), {} service(s); moved {}; dropped {}; merged {}; \
             coverage collapsed {}; last_seen defaulted {}; expired {} service(s) / {} event(s); \
             after {} event(s) / {} service(s)",
            before_events,
            before_services,
            report.events_rekeyed,
            report.services_rekeyed,
            report.events_moved,
            report.events_dropped,
            report.events_merged,
            report.coverage_collapsed,
            report.last_seen_initialized,
            report.services_expired,
            report.events_expired,
            store.event_count(),
            store.service_keys().len(),
        );
        assert_eq!(
            store.event_count(),
            before_events,
            "the migration must not lose events"
        );
        assert_eq!(report.services_expired, 0, "a first load expires nothing");
        assert_eq!(
            store.service_keys().len(),
            before_services - report.coverage_collapsed,
        );
    }

    #[test]
    fn last_auto_refresh_persists_and_loads_legacy_without_field() {
        let dir = std::env::temp_dir().join(format!("xit-t6-guide-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let path = dir.join("xit-guide.json");

        // Legacy JSON without last_auto_refresh loads as None.
        fs::write(
            &path,
            "{\"version\":1,\"updated_at\":1700000000,\"coverage\":[],\"events\":[]}",
        )
        .unwrap();
        let loaded_legacy = Store::load(&path).unwrap();
        assert_eq!(loaded_legacy.last_auto_refresh, None);

        // Saving with Some(ts) round-trips through to_json and load.
        let mut store = Store::new();
        store.last_auto_refresh = Some(1700001234);
        store.save(&path).unwrap();
        let loaded = Store::load(&path).unwrap();
        assert_eq!(loaded.last_auto_refresh, Some(1700001234));

        let _ = fs::remove_dir_all(&dir);
    }
}
