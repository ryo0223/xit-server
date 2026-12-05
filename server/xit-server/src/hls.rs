//! The HLS transcode stage: the hub's second consumer, an external encoder and
//! a bounded segment window.
//!
//! The stage taps exactly the bytes every `/stream.ts` client sees: it registers
//! its own client on the streaming hub (`crate::stream::Hub`) and the actor's
//! pump offers it the same post-filter reads. It therefore inherits the hub's
//! drop-oldest queue and per-client drop counters, and a slow or wedged encoder
//! can never stall the device pump or another client: the worker only ever
//! blocks on its own queue, never inside `Hub::offer`.
//!
//! # Lifecycle
//!
//! The transcoder starts on the first `/hls/live.m3u8` request (never at server
//! start), and stops when the stream ends, when the server shuts down, or after
//! `--hls-idle-secs` without a playlist or segment request. A stopped
//! transcoder costs no CPU and no encoder process; the next playlist request
//! starts a fresh run with a fresh temporary directory.
//!
//! # Encoder
//!
//! `--hls-cmd` names the encoder command prefix (for the bench: the absolute
//! path of a static `ffmpeg`). The server appends the pipeline arguments, so the
//! video/audio codecs and the HLS muxer options are fixed by this module:
//! MPEG-2/AAC in, H.264/AAC out, `-hls_time` = `--hls-segment-secs`, one
//! segment per keyframe interval, `temp_file` so a `.ts` file only appears when
//! it is complete. The encoder reads `pipe:0` and writes `seg%05d.ts` into a
//! per-run temporary directory. Its stderr goes to `encoder.log` there.
//!
//! # Encoder profiles
//!
//! The persisted `hls_encoder` setting selects one of two fixed argument lists
//! (`encoder_args`): `software` is the historical libx264 pipeline, byte for
//! byte; `hardware` deinterlaces in software and encodes H.264 on the GPU
//! (`/dev/dri/card0`) with a fixed QP, because this host's iHD driver offers
//! only CQP rate control. Both profiles pin the same two elementary PIDs with
//! `-map 0:i:0x<pid>` (never `0:v:0`/`0:a:0`, which on a multi-service
//! multiplex can latch a service the decoder gate does not key) and share
//! the same AAC and HLS tail, so the output shape does not depend on the
//! profile.
//!
//! # Startup fallback
//!
//! A hardware run that dies inside its first seconds (`STARTUP_WINDOW`) before
//! writing a single segment is retried once with the software profile, in the
//! same run directory and with the same hub registration. The failed attempt's
//! log is kept as `encoder-hardware.log`; `encoder_active` becomes
//! `software` and `encoder_fell_back` becomes true. A hardware failure can
//! therefore never leave a viewer with a dead HLS feed.
//!
//! # Segment window
//!
//! The server, not ffmpeg, owns the window: it scans the run directory for
//! completed `segNNNNN.ts` files, admits them in order, keeps at most
//! `--hls-window` of them and deletes the rest. `/hls/live.m3u8` is rendered
//! from that window, so the playlist and the files on disk cannot disagree.
//! Media sequence numbers continue across runs, so a player that reconnects
//! after an idle stop does not see the sequence move backwards.

use crate::logging::Log;
use crate::settings::{EncoderSetting, Settings};
use crate::state::Shared;
use crate::stream::{ClientToken, Hub, Wait};
use std::collections::VecDeque;
use std::ffi::OsString;
use std::fs;
use std::io::Write;
use std::path::{Path, PathBuf};
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex, MutexGuard};
use std::thread;
use std::time::{Duration, Instant};

/// The default idle period: no playlist or segment request for 30 s stops the
/// encoder.
pub(crate) const DEFAULT_IDLE_SECS: u64 = 30;
/// The default window: six segments.
pub(crate) const DEFAULT_WINDOW: usize = 6;
/// The default segment length: four seconds (six segments = 24 s of window).
pub(crate) const DEFAULT_SEGMENT_SECS: u32 = 4;
/// [LATCHFIX] How long the first playlist request waits for the tuned
/// multiplex's gate to name a decodable programme before it answers 503.
/// A player that asks immediately after `POST /api/stream?action=start` gets a
/// held request, not an error, while the PAT/PMT and the first decrypted
/// packets land.
pub(crate) const DEFAULT_PID_WAIT: Duration = Duration::from_secs(2);
/// [LATCHFIX] How often that bounded wait re-reads the published gate state.
const PID_WAIT_POLL: Duration = Duration::from_millis(25);
/// How often the worker wakes to check for stop conditions and new segments.
const POLL: Duration = Duration::from_millis(200);
/// [INVESTIGATE] How often the gate watcher re-reads the published gate state
/// while a playlist request is in the waiting state. It is a read of the
/// actor's snapshot, not a device call.
pub(crate) const GATE_WATCH_POLL: Duration = Duration::from_millis(250);
/// [INVESTIGATE] How often the watcher wakes while the stage is not waiting.
pub(crate) const GATE_WATCH_IDLE: Duration = Duration::from_millis(500);
/// The worker's own queue towards the encoder. It absorbs encoder jitter and is
/// drop-oldest, so the hub queue is not the only place a stalled encoder shows.
const ENCODER_QUEUE_BYTES: usize = 1024 * 1024;
/// The largest segment `/hls/<segment>` will read into memory.
const MAX_SEGMENT_BYTES: u64 = 64 * 1024 * 1024;
/// The encoder gets this long to finalize after stdin closes before SIGKILL.
const ENCODER_GRACE: Duration = Duration::from_secs(2);
/// [HWENC] How soon after spawn a hardware encoder must fail, with no segment
/// written yet, for the startup-failure fallback to apply. This is the "first
/// seconds" of the brief: a device/encoder that cannot start fails here, while
/// a slow first segment on a healthy VAAPI encoder does not.
const STARTUP_WINDOW: Duration = Duration::from_secs(5);
/// [HWENC] The VAAPI device the hardware profile uses. The server user can open card0
/// (video group) but not renderD128 (no render group).
const VAAPI_DEVICE: &str = "/dev/dri/card0";
/// [HWENC2] The hardware profile's fixed H.264 quantizer, and the two host facts
/// Live bench measurements that force this shape:
///
/// * CQP only: this host's iHD driver rejects bitrate rate control for
///   `h264_vaapi` ("Driver does not support any RC mode compatible with
///   selected options (supported modes: CQP)"), so there is no `-b:v`.
/// * software deinterlace: the host's VAAPI VPP refuses to build
///   `deinterlace_vaapi`'s pipeline ("the requested VAProfile is not
///   supported"), so the list uses `yadif` and leaves the encode on the GPU.
const HARDWARE_QP: u32 = 22;
/// The status word for the software profile.
const ENCODER_SOFTWARE: &str = "libx264+aac";
/// The status word for the hardware profile.
const ENCODER_HARDWARE: &str = "h264_vaapi+aac";

/// [LATCHFIX] The elementary PIDs the encoder is pinned to: the primary
/// programme's first video and first audio PID, from the current tune's PMT.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) struct EncoderPids {
    pub program: u16,
    pub video: u16,
    pub audio: u16,
}

/// [LATCHFIX] One live programme from the running stream's PAT/PMT (the same
/// collector the scan and `/api/live` use). Only the fields the encoder
/// selection needs are kept.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct LiveProgram {
    pub service_id: u16,
    pub video_pid: u16,
    pub audio_pid: u16,
}

/// [LATCHFIX] The deterministic primary-programme rule.
/// [LATCHFIX2] The primary is the **first programme in PAT order whose gate
/// record says a demuxer can decode it now** (`XIT_FFI_PROGRAM_DECODABLE`).
/// The gate computes that from the bytes it emits: the programme's first video
/// and first main audio PIDs, a clean sliding window over them, and a real
/// elementary-stream start code on the video (and audio, when present). The
/// old rule compared whole-programme cumulative totals with a 1000-packet
/// floor and a zero undecrypted count. Those totals cover the PMT, the PCR and
/// every PMT-listed ES PID, so they measure programme volume rather than
/// decodability, and they accumulate since the decoder opened, so a pre-key
/// warmup keeps the count nonzero forever (measured on the TBS ch22 capture:
/// the only decodable service carried 540 packets per 8 MiB of multiplex).
/// Counting only the PIDs a demuxer binds and giving the evidence a window
/// makes the verdict match what ffmpeg actually receives (LATCHFIX2-REPORT.md).
///
/// `gate_expected` distinguishes "the gate is responsible and has no verdict
/// yet" (enabled but no PAT/clean window: wait, never guess) from "descrambling
/// is disabled" (the stream is clear, so the first live programme with a video
/// PID is the only honest choice). Both paths are pure and unit-tested.
pub(crate) fn choose_pids(
    gate: &[crate::state::ProgramRecord],
    live: &[LiveProgram],
    gate_expected: bool,
) -> Option<EncoderPids> {
    if !gate.is_empty() {
        for record in gate {
            if record.flags & crate::state::PROGRAM_DECODABLE == 0 {
                continue;
            }
            // [LATCHFIX2] The record's own PIDs come from the same emitted
            // PAT/PMT the criterion judged, so they cannot disagree with it.
            // A video-only programme is valid; the encoder then maps video
            // alone.
            let Ok(program) = u16::try_from(record.program_number) else {
                continue;
            };
            let Ok(video) = u16::try_from(record.video_pid) else {
                continue;
            };
            let audio = u16::try_from(record.audio_pid).unwrap_or(0);
            if video == 0 {
                continue;
            }
            return Some(EncoderPids {
                program,
                video,
                audio,
            });
        }
        return None;
    }
    if gate_expected {
        // The gate has not named anything yet. Spawning on a guess is the
        // failure LATCHFIX removed; answer 503 and let the player retry.
        return None;
    }
    live.iter()
        .find(|entry| entry.video_pid != 0)
        .map(|entry| EncoderPids {
            program: entry.service_id,
            video: entry.video_pid,
            audio: entry.audio_pid,
        })
}

/// The configured HLS stage.
#[derive(Clone, Debug)]
pub(crate) struct Config {
    /// [HLSOPT] `--hls on|off`. Off is authoritative: no encoder is spawned
    /// and the HTTP layer answers `/hls/*` with 404, even if a command is set.
    pub(crate) enabled: bool,
    /// The encoder command prefix, or `None` when no encoder is selected.
    pub(crate) cmd: Option<Vec<String>>,
    /// Stop after this long without a playlist or segment request.
    pub(crate) idle: Duration,
    /// The segment window length.
    pub(crate) window: usize,
    /// The requested segment length in seconds.
    pub(crate) segment_secs: u32,
    /// [LATCHFIX] How long `ensure_running` waits for programme PIDs.
    pub(crate) pid_wait: Duration,
    /// The parent directory for per-run work directories (default: temp dir).
    pub(crate) dir: Option<PathBuf>,
}

impl Default for Config {
    fn default() -> Self {
        Self {
            enabled: true,
            cmd: None,
            idle: Duration::from_secs(DEFAULT_IDLE_SECS),
            window: DEFAULT_WINDOW,
            segment_secs: DEFAULT_SEGMENT_SECS,
            pid_wait: DEFAULT_PID_WAIT,
            dir: None,
        }
    }
}

impl Config {
    /// [HLSOPT] True when the operator left the stage switched on.
    pub(crate) fn is_enabled(&self) -> bool {
        self.enabled
    }

    /// True when `--hls-cmd` selected an encoder.
    pub(crate) fn is_configured(&self) -> bool {
        self.cmd
            .as_ref()
            .map(|words| !words.is_empty())
            .unwrap_or(false)
    }
}

/// Why a playlist request could not start (or keep) the transcoder.
#[derive(Clone, Debug, Eq, PartialEq)]
pub(crate) enum StartError {
    /// `--hls off`, or `--hls-cmd` was not given.
    Disabled,
    /// No stream is running, so there is nothing to tap.
    NotRunning,
    /// The encoder could not be prepared (directory, spawn).
    Failed(String),
    /// [LATCHFIX] The tuned multiplex has not named a decodable programme yet,
    /// so there is no honest PID to pin. The player retries the playlist.
    Waiting(String),
}

/// The status projection of the stage (`/api/status`'s `"hls_stage"` object).
#[derive(Clone, Debug)]
pub(crate) struct HlsView {
    /// [HLSOPT] The operator's `--hls` choice (`/api/status`'s `hls` string).
    pub(crate) enabled: bool,
    pub(crate) state: &'static str,
    /// The profile that would run now, or that last ran.
    pub(crate) encoder: &'static str,
    /// [HWENC] The saved choice (`hls_encoder`).
    pub(crate) encoder_setting: EncoderSetting,
    /// [HWENC] The profile the current/last transcoder actually ran.
    pub(crate) encoder_active: Option<EncoderSetting>,
    /// [HWENC] True when hardware was requested but the software profile ran.
    pub(crate) encoder_fell_back: bool,
    /// [LATCHFIX] The current/last run's pinned primary programme and PIDs
    /// (0 when nothing has started). This is the inspectable record of what
    /// the encoder was told to map.
    pub(crate) program: u16,
    pub(crate) video_pid: u16,
    pub(crate) audio_pid: u16,
    pub(crate) segments: usize,
    pub(crate) segments_total: u64,
    pub(crate) dropped_bytes: u64,
    pub(crate) input_bytes: u64,
    pub(crate) last_error: Option<String>,
}

impl HlsView {
    /// The document for a server without `--hls-cmd`.
    #[cfg(test)]
    pub(crate) fn disabled() -> Self {
        Self {
            enabled: true,
            state: "idle",
            encoder: "none",
            encoder_setting: EncoderSetting::DEFAULT,
            encoder_active: None,
            encoder_fell_back: false,
            program: 0,
            video_pid: 0,
            audio_pid: 0,
            segments: 0,
            segments_total: 0,
            dropped_bytes: 0,
            input_bytes: 0,
            last_error: None,
        }
    }
}

/// The shared HLS stage handed to every connection thread and to `main`.
pub(crate) struct Hls {
    config: Config,
    /// [HWENC] Where a POST /api/settings persists the choice. `None` keeps the
    /// choice in memory only (unit tests).
    settings_path: Option<PathBuf>,
    inner: Mutex<Inner>,
    runs: AtomicU64,
    worker: Mutex<Option<thread::JoinHandle<()>>>,
}

struct Inner {
    running: bool,
    run_id: u64,
    last_activity: Instant,
    window: SegmentWindow,
    dir: Option<PathBuf>,
    input_bytes: u64,
    /// Bytes shed by this stage's own encoder queue.
    queue_dropped: u64,
    /// Bytes shed by the hub queue for this stage's client.
    hub_dropped: u64,
    segments_total: u64,
    /// Segments admitted for the current run; the hardware startup fallback
    /// requires zero.
    run_segments: u64,
    last_error: Option<String>,
    /// [HWENC] The saved choice used by the next `ensure_running`.
    setting: EncoderSetting,
    /// [HWENC] The profile the current/last transcoder actually ran.
    active: Option<EncoderSetting>,
    /// [HWENC] Set when the current/last run fell back from hardware.
    fell_back: bool,
    /// [LATCHFIX] The PIDs the current/last run was spawned with.
    pids: Option<EncoderPids>,
    child: Option<Arc<Mutex<Option<Child>>>>,
    token: Option<ClientToken>,
    shutting_down: bool,
    /// [INVESTIGATE] A playlist request found no decodable programme and is
    /// waiting for the gate. While set, the gate watcher retries the start on
    /// every published gate transition, instead of requiring a new tune or
    /// stream event (or a client retry) to try again.
    waiting: bool,
}

impl Hls {
    /// Builds the stage. No process is started until the first playlist request.
    /// `setting` is the persisted choice; `settings_path` is where a later
    /// `set_encoder` writes it.
    pub(crate) fn new(
        config: Config,
        setting: EncoderSetting,
        settings_path: Option<PathBuf>,
    ) -> Self {
        Self {
            config,
            settings_path,
            inner: Mutex::new(Inner {
                running: false,
                run_id: 0,
                last_activity: Instant::now(),
                window: SegmentWindow::new(DEFAULT_WINDOW, 0),
                dir: None,
                input_bytes: 0,
                queue_dropped: 0,
                hub_dropped: 0,
                segments_total: 0,
                run_segments: 0,
                last_error: None,
                setting,
                active: None,
                fell_back: false,
                pids: None,
                child: None,
                token: None,
                shutting_down: false,
                waiting: false,
            }),
            runs: AtomicU64::new(0),
            worker: Mutex::new(None),
        }
    }

    /// [HWENC] The saved encoder choice (`GET /api/settings`).
    pub(crate) fn encoder_setting(&self) -> EncoderSetting {
        self.locked().setting
    }

    /// [HWENC] Saves `setting` and stops the running transcoder, so the next
    /// encoder start uses the new profile. The file write happens before any
    /// state change: a failed save leaves the running feed and the saved choice
    /// exactly as they were.
    pub(crate) fn set_encoder(&self, setting: EncoderSetting) -> Result<(), String> {
        if let Some(path) = &self.settings_path {
            Settings {
                hls_encoder: setting,
            }
            .save(path)
            .map_err(|error| format!("cannot save {}: {error}", path.display()))?;
        }
        {
            // `active` stays: it describes the current/last transcoder, and
            // that run is only being stopped now. `fell_back` stays true only
            // while hardware is still the requested profile; choosing software
            // ends the "hardware was requested" condition immediately.
            // `ensure_running` resets both for the next run anyway.
            let mut inner = self.locked();
            inner.setting = setting;
            if setting == EncoderSetting::Software {
                inner.fell_back = false;
            }
        }
        self.stop_worker();
        Ok(())
    }

    /// Stops the current run without latching `shutting_down`, so the next
    /// playlist request starts a fresh run with the current setting.
    fn stop_worker(&self) {
        let (child, handle) = {
            let mut inner = self.locked();
            inner.running = false;
            (inner.child.clone(), self.worker_lock().take())
        };
        if let Some(slot) = child {
            if let Ok(mut slot) = slot.lock() {
                if let Some(child) = slot.as_mut() {
                    let _ = child.kill();
                }
            }
        }
        if let Some(handle) = handle {
            let _ = handle.join();
        }
    }

    /// True when `--hls-cmd` selected an encoder.
    pub(crate) fn is_configured(&self) -> bool {
        self.config.is_configured()
    }

    /// [HLSOPT] True when `--hls on` (the default).
    pub(crate) fn is_enabled(&self) -> bool {
        self.config.is_enabled()
    }

    fn locked(&self) -> MutexGuard<'_, Inner> {
        self.inner
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
    }

    fn worker_lock(&self) -> MutexGuard<'_, Option<thread::JoinHandle<()>>> {
        self.worker
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
    }

    /// Starts the transcoder for this run, or keeps a running one alive.
    ///
    /// The hub registration happens here, synchronously, so a playlist request
    /// never answers 200 for a run that failed to attach to the stream. The
    /// worker thread then owns the encoder process and the run directory.
    pub(crate) fn ensure_running(
        self: &Arc<Self>,
        hub: &Arc<Hub>,
        log: &Log,
        pids: &dyn Fn() -> Option<EncoderPids>,
    ) -> Result<(), StartError> {
        if !self.config.is_enabled() {
            // [HLSOPT] Defense in depth: the HTTP layer already refuses the
            // route, so no caller can spawn an encoder on a server that was
            // launched with `--hls off`.
            self.locked().waiting = false;
            return Err(StartError::Disabled);
        }
        let words = match self.config.cmd.as_ref() {
            Some(words) if !words.is_empty() => words.clone(),
            _ => {
                self.locked().waiting = false;
                return Err(StartError::Disabled);
            }
        };
        {
            let mut inner = self.locked();
            if inner.shutting_down {
                inner.waiting = false;
                return Err(StartError::Failed(
                    "the server is shutting down".to_string(),
                ));
            }
            if inner.running {
                inner.waiting = false;
                inner.last_activity = Instant::now();
                return Ok(());
            }
        }
        // [LATCHFIX] Register the hub client BEFORE waiting: the actor only
        // pumps the device and polls the live PSI while a client is attached,
        // so waiting first would wait for state that can never arrive. The
        // unread queue is drop-oldest; when the encoder starts it consumes the
        // newest bytes, exactly as a live viewer does.
        let token = hub.register(None).map_err(|_| {
            self.locked().waiting = false;
            StartError::NotRunning
        })?;
        // Never spawn on a guess: wait (bounded) for the current tune's gate
        // to name a decodable programme. This runs before the HLS lock so
        // `/api/status` and segment reads stay responsive.
        let selection = match wait_for_encoder_pids(pids, self.config.pid_wait) {
            Some(selection) => selection,
            None => {
                hub.unregister(token);
                let message = "waiting for a decodable programme on the tuned \
                               multiplex (no programme's video/audio PIDs have \
                               a clean window with fresh start codes yet)"
                    .to_string();
                let mut inner = self.locked();
                inner.last_error = Some(message.clone());
                // [INVESTIGATE] This is the state the gate watcher retries.
                inner.waiting = true;
                return Err(StartError::Waiting(message));
            }
        };
        let mut inner = self.locked();
        if inner.shutting_down {
            inner.waiting = false;
            hub.unregister(token);
            return Err(StartError::Failed(
                "the server is shutting down".to_string(),
            ));
        }
        if inner.running {
            // Another playlist request won the race; its own client keeps the
            // run alive, so drop the token this request registered.
            hub.unregister(token);
            inner.waiting = false;
            inner.last_activity = Instant::now();
            return Ok(());
        }
        let run_id = self.runs.fetch_add(1, Ordering::Relaxed) + 1;
        let dir = match self.make_run_dir(run_id) {
            Ok(dir) => dir,
            Err(message) => {
                hub.unregister(token);
                inner.waiting = false;
                inner.last_error = Some(message.clone());
                return Err(StartError::Failed(message));
            }
        };
        let profile = inner.setting;
        let (child, stdin) =
            match spawn_encoder(&words, &dir, self.config.segment_secs, profile, &selection) {
                Ok(pair) => pair,
                Err(message) => {
                    let _ = fs::remove_dir_all(&dir);
                    hub.unregister(token);
                    inner.waiting = false;
                    inner.last_error = Some(message.clone());
                    return Err(StartError::Failed(message));
                }
            };
        let child_slot = Arc::new(Mutex::new(Some(child)));
        let input = EncoderInput::new(ENCODER_QUEUE_BYTES);
        inner.running = true;
        inner.run_id = run_id;
        inner.last_activity = Instant::now();
        inner.window = SegmentWindow::new(self.config.window, inner.segments_total);
        inner.dir = Some(dir.clone());
        inner.input_bytes = 0;
        inner.queue_dropped = 0;
        inner.hub_dropped = 0;
        inner.run_segments = 0;
        inner.last_error = None;
        inner.waiting = false;
        // The profile this run actually started with. A hardware startup
        // failure flips both fields from the worker.
        inner.active = Some(profile);
        inner.fell_back = false;
        inner.pids = Some(selection);
        inner.token = Some(token);
        inner.child = Some(Arc::clone(&child_slot));
        let stage = Arc::clone(self);
        let worker_hub = Arc::clone(hub);
        let log = log.clone();
        let worker_input = Arc::clone(&input);
        let worker_dir = dir.clone();
        let worker_child = Arc::clone(&child_slot);
        let worker_words = words.clone();
        let segment_secs = self.config.segment_secs;
        let builder = thread::Builder::new()
            .name("xit-hls".to_string())
            .stack_size(512 * 1024);
        let spawned = builder.spawn(move || {
            run_worker(
                stage,
                worker_hub,
                token,
                run_id,
                worker_dir,
                worker_words,
                segment_secs,
                profile,
                selection,
                worker_input,
                worker_child,
                stdin,
                log,
            )
        });
        match spawned {
            Ok(handle) => {
                *self.worker_lock() = Some(handle);
                Ok(())
            }
            Err(error) => {
                inner.running = false;
                inner.token = None;
                inner.child = None;
                inner.dir = None;
                inner.window = SegmentWindow::new(self.config.window, inner.segments_total);
                let message = format!("cannot start the HLS worker: {error}");
                inner.last_error = Some(message.clone());
                drop(inner);
                if let Ok(mut slot) = child_slot.lock() {
                    if let Some(child) = slot.as_mut() {
                        let _ = child.kill();
                    }
                }
                hub.unregister(token);
                let _ = fs::remove_dir_all(&dir);
                Err(StartError::Failed(message))
            }
        }
    }

    /// Records viewer activity for the idle timer.
    pub(crate) fn touch(&self) {
        let mut inner = self.locked();
        if inner.running {
            inner.last_activity = Instant::now();
        }
    }

    /// The current playlist, rendered from the window under one lock.
    pub(crate) fn playlist(&self) -> String {
        let inner = self.locked();
        inner.window.playlist(self.config.segment_secs)
    }

    /// One segment's bytes, but only while it is in the live window.
    pub(crate) fn segment(&self, name: &str) -> Option<Vec<u8>> {
        if !valid_segment_name(name) {
            return None;
        }
        let path = {
            let inner = self.locked();
            if !inner.running || !inner.window.contains(name) {
                return None;
            }
            inner.dir.as_ref()?.join(name)
        };
        match fs::metadata(&path) {
            Ok(metadata) if metadata.len() <= MAX_SEGMENT_BYTES => fs::read(&path).ok(),
            _ => None,
        }
    }

    /// The `/api/status` projection, with the live hub drop counters folded in.
    pub(crate) fn view(&self, hub: &Hub) -> HlsView {
        let mut inner = self.locked();
        if let Some(token) = inner.token {
            if let Some((_packets, bytes)) = hub.client_drops(token) {
                inner.hub_dropped = bytes;
            }
        }
        let active = inner.active.unwrap_or(inner.setting);
        let encoder = if self.config.is_enabled() && self.config.is_configured() {
            match active {
                EncoderSetting::Software => ENCODER_SOFTWARE,
                EncoderSetting::Hardware => ENCODER_HARDWARE,
            }
        } else {
            "none"
        };
        HlsView {
            enabled: self.config.is_enabled(),
            state: if !self.config.is_enabled() {
                "disabled"
            } else if inner.running {
                "running"
            } else {
                "idle"
            },
            encoder,
            encoder_setting: inner.setting,
            encoder_active: inner.active,
            encoder_fell_back: inner.fell_back,
            program: inner.pids.map(|pids| pids.program).unwrap_or(0),
            video_pid: inner.pids.map(|pids| pids.video).unwrap_or(0),
            audio_pid: inner.pids.map(|pids| pids.audio).unwrap_or(0),
            segments: inner.window.len(),
            segments_total: inner.segments_total,
            dropped_bytes: inner.hub_dropped + inner.queue_dropped,
            input_bytes: inner.input_bytes,
            last_error: inner.last_error.clone(),
        }
    }

    /// Stops the transcoder (shutdown path): the encoder is killed so a worker
    /// blocked in a pipe write cannot delay process exit.
    pub(crate) fn shutdown(&self) {
        let (child, handle) = {
            let mut inner = self.locked();
            inner.shutting_down = true;
            let child = inner.child.clone();
            let handle = self.worker_lock().take();
            (child, handle)
        };
        if let Some(slot) = child {
            if let Ok(mut slot) = slot.lock() {
                if let Some(child) = slot.as_mut() {
                    let _ = child.kill();
                }
            }
        }
        if let Some(handle) = handle {
            let _ = handle.join();
        }
    }

    fn make_run_dir(&self, run_id: u64) -> Result<PathBuf, String> {
        let base = match &self.config.dir {
            Some(dir) => dir.clone(),
            None => std::env::temp_dir(),
        };
        fs::create_dir_all(&base)
            .map_err(|error| format!("cannot create {}: {error}", base.display()))?;
        let stamp = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|elapsed| elapsed.as_millis())
            .unwrap_or(0);
        let dir = base.join(format!("xit-hls-{}-{run_id}-{stamp}", std::process::id()));
        fs::create_dir(&dir)
            .map_err(|error| format!("cannot create {}: {error}", dir.display()))?;
        Ok(dir)
    }

    /// True when this run must stop: shutdown, another run, or idle timeout.
    fn should_stop(&self, run_id: u64) -> bool {
        let inner = self.locked();
        inner.shutting_down
            || !inner.running
            || inner.run_id != run_id
            || inner.last_activity.elapsed() >= self.config.idle
    }

    fn record_input(&self, run_id: u64, read: u64, dropped: u64) {
        let mut inner = self.locked();
        if inner.run_id == run_id && inner.running {
            inner.input_bytes += read;
            inner.queue_dropped += dropped;
        }
    }

    /// [HWENC] Segments admitted for this run; the fallback needs zero.
    fn run_segments(&self, run_id: u64) -> u64 {
        let inner = self.locked();
        if inner.run_id == run_id {
            inner.run_segments
        } else {
            u64::MAX
        }
    }

    /// [HWENC] Records that the hardware attempt failed during startup and the
    /// software profile is now running for this run.
    fn record_fallback(&self, run_id: u64, message: &str) {
        let mut inner = self.locked();
        if inner.run_id == run_id {
            inner.active = Some(EncoderSetting::Software);
            inner.fell_back = true;
            inner.last_error = Some(message.to_string());
        }
    }

    /// True when the idle timer (not a settings change or shutdown) ended a run.
    fn idle_timed_out(&self, run_id: u64) -> bool {
        let inner = self.locked();
        inner.run_id == run_id && inner.running && inner.last_activity.elapsed() >= self.config.idle
    }

    /// Scans the run directory, admits completed segments and deletes evicted
    /// files outside the lock.
    fn scan_segments(&self, run_id: u64, hub: &Hub, token: ClientToken) {
        let dir = {
            let inner = self.locked();
            if inner.run_id != run_id || !inner.running {
                return;
            }
            match inner.dir.clone() {
                Some(dir) => dir,
                None => return,
            }
        };
        let numbers = scan_segment_numbers(&dir);
        let evicted = {
            let mut inner = self.locked();
            if inner.run_id != run_id || !inner.running {
                return;
            }
            let (admitted, evicted) = inner.window.observe(&numbers);
            inner.segments_total += admitted as u64;
            inner.run_segments += admitted as u64;
            if let Some((_packets, bytes)) = hub.client_drops(token) {
                inner.hub_dropped = bytes;
            }
            evicted
        };
        for name in evicted {
            let _ = fs::remove_file(dir.join(name));
        }
    }

    fn finish_run(&self, run_id: u64) {
        let mut inner = self.locked();
        if inner.run_id != run_id {
            return;
        }
        inner.running = false;
        inner.token = None;
        inner.child = None;
        inner.dir = None;
        inner.window = SegmentWindow::new(self.config.window, inner.segments_total);
    }

    fn record_error(&self, run_id: u64, message: &str) {
        let mut inner = self.locked();
        if inner.run_id == run_id {
            inner.last_error = Some(message.to_string());
        }
    }

    /// [INVESTIGATE] True while a playlist request is waiting for the gate to
    /// name a decodable programme.
    pub(crate) fn waiting(&self) -> bool {
        self.locked().waiting
    }

    /// [INVESTIGATE] Leaves the waiting state (the stream ended, the stage is
    /// shutting down, or the failure was not a gate wait at all).
    pub(crate) fn clear_waiting(&self) {
        self.locked().waiting = false;
    }

    /// [INVESTIGATE] One gate re-check for a waiting playlist request.
    ///
    /// Returns true when the stage is no longer waiting (the encoder started,
    /// or the wait was abandoned). It is a no-op when nothing is waiting, so
    /// the watcher can call it unconditionally. `ensure_running` applies the
    /// same bounded PID wait as a normal playlist request.
    pub(crate) fn retry_waiting(
        self: &Arc<Self>,
        hub: &Arc<Hub>,
        log: &Log,
        pids: &dyn Fn() -> Option<EncoderPids>,
    ) -> bool {
        if !self.waiting() {
            return true;
        }
        match self.ensure_running(hub, log, pids) {
            Ok(()) => true,
            Err(StartError::Waiting(_)) => false,
            Err(_) => {
                self.clear_waiting();
                true
            }
        }
    }
}

/// The gate watcher: a small owned thread that leaves the HLS waiting state as
/// soon as the decoder gate publishes a decodable programme.
///
/// The wait used to exist only inside one `GET /hls/live.m3u8` request: the
/// request polled for `--hls-pid-wait` (2 s), answered 503 `hls_waiting`, and
/// nothing re-checked the gate afterwards. The browser's one-shot playlist
/// probe treated that 503 as final, so a viewer who tuned while the decoder
/// gate was still filling stayed unwatchable even after the gate named a
/// programme. This watcher is the missing transition-driven re-check: while a
/// request is waiting and the stream is running, it retries the same
/// `ensure_running` path every [`GATE_WATCH_POLL`] until the gate answers or
/// the stream ends.
pub(crate) struct GateWatcher {
    stop: Arc<AtomicBool>,
    join: Option<thread::JoinHandle<()>>,
}

impl GateWatcher {
    /// Stops and joins the watcher. Bounded by the watcher's own poll and by
    /// `ensure_running`'s bounded PID wait.
    pub(crate) fn stop(&mut self) {
        self.stop.store(true, Ordering::SeqCst);
        if let Some(join) = self.join.take() {
            let _ = join.join();
        }
    }
}

impl Drop for GateWatcher {
    fn drop(&mut self) {
        self.stop();
    }
}

/// [INVESTIGATE] Spawns the HLS gate watcher for the life of the server.
pub(crate) fn spawn_gate_watcher(
    hls: Arc<Hls>,
    hub: Arc<Hub>,
    shared: Arc<Shared>,
    log: Log,
) -> GateWatcher {
    let stop = Arc::new(AtomicBool::new(false));
    let flag = Arc::clone(&stop);
    let watch_log = log.clone();
    let join = thread::Builder::new()
        .name("xit-hls-gate".to_string())
        .stack_size(256 * 1024)
        .spawn(move || {
            while !flag.load(Ordering::SeqCst) {
                if !hls.waiting() {
                    thread::sleep(GATE_WATCH_IDLE);
                    continue;
                }
                if !shared.is_streaming() {
                    // The run the waiting request wanted is gone; a later
                    // playlist request will arm a fresh wait.
                    hls.clear_waiting();
                    continue;
                }
                let pids = || shared.hls_selection();
                if hls.retry_waiting(&hub, &log, &pids) {
                    log.info(
                        "hls: the gate named a decodable programme; leaving the waiting state",
                    );
                } else {
                    thread::sleep(GATE_WATCH_POLL);
                }
            }
        });
    if let Err(error) = &join {
        watch_log.error(&format!(
            "hls: cannot start the gate watcher; the waiting state will need a new \
             playlist request: {error}"
        ));
    }
    GateWatcher {
        stop,
        join: join.ok(),
    }
}

/// [LATCHFIX] Polls the published gate state until it names a decodable
/// programme or `budget` runs out. `Duration::ZERO` reads once and returns,
/// which is what the unit tests use for the not-yet-known case.
fn wait_for_encoder_pids(
    pids: &dyn Fn() -> Option<EncoderPids>,
    budget: Duration,
) -> Option<EncoderPids> {
    let started = Instant::now();
    loop {
        if let Some(pids) = pids() {
            return Some(pids);
        }
        if started.elapsed() >= budget {
            return None;
        }
        thread::sleep(PID_WAIT_POLL.min(budget.saturating_sub(started.elapsed())));
    }
}

/// The worker: pump hub bytes into the encoder, watch the segment directory and
/// stop on stream end, idle timeout or shutdown.
///
/// [HWENC] A hardware run that dies inside `STARTUP_WINDOW` before admitting a
/// single segment is retried once with the software profile, in the same run
/// directory and with the same hub registration. The viewer therefore never
/// sees a dead HLS feed because the GPU path failed; `/api/status` reports the
/// fallback through `encoder_active`/`encoder_fell_back`.
#[allow(clippy::too_many_arguments)]
fn run_worker(
    stage: Arc<Hls>,
    hub: Arc<Hub>,
    token: ClientToken,
    run_id: u64,
    dir: PathBuf,
    words: Vec<String>,
    segment_secs: u32,
    mut profile: EncoderSetting,
    pids: EncoderPids,
    mut input: Arc<EncoderInput>,
    child_slot: Arc<Mutex<Option<Child>>>,
    stdin: ChildStdin,
    log: Log,
) {
    let mut writer = spawn_writer(&input, stdin).ok();
    let mut attempt_started = Instant::now();
    let mut fell_back = false;
    let mut buffer = vec![0u8; crate::stream::PACKET_SIZE * 1024];
    let mut next_scan = Instant::now();
    let mut reason = "stream ended";
    loop {
        if stage.should_stop(run_id) {
            reason = if stage.idle_timed_out(run_id) {
                "idle timeout"
            } else {
                "stopped"
            };
            break;
        }
        let exited = child_exited(&child_slot);
        if input.failed() || writer.is_none() || exited.is_some() {
            let startup_failure = profile == EncoderSetting::Hardware
                && !fell_back
                && stage.run_segments(run_id) == 0
                && attempt_started.elapsed() <= STARTUP_WINDOW;
            if startup_failure {
                // Close the failed attempt completely before reusing the run
                // directory: drain/abandon the old queue, reap the old child
                // and remove a partial segment or playlist.
                input.finish();
                stop_writer(&mut writer, &child_slot);
                reap_child(&child_slot);
                clean_run_dir(&dir);
                let message = match exited {
                    Some(status) => {
                        format!("the hardware encoder exited during startup ({status})")
                    }
                    None => "the hardware encoder closed its input during startup".to_string(),
                };
                log.error(&format!(
                    "hls: {message}; retrying once with the software profile"
                ));
                match spawn_encoder(&words, &dir, segment_secs, EncoderSetting::Software, &pids) {
                    Ok((child, new_stdin)) => {
                        if let Ok(mut slot) = child_slot.lock() {
                            *slot = Some(child);
                        }
                        input = EncoderInput::new(ENCODER_QUEUE_BYTES);
                        writer = spawn_writer(&input, new_stdin).ok();
                        profile = EncoderSetting::Software;
                        fell_back = true;
                        attempt_started = Instant::now();
                        // Only now did the software profile actually start, so
                        // only now is it honest to say that it is active.
                        stage.record_fallback(run_id, &message);
                        continue;
                    }
                    Err(error) => {
                        let message = format!("the software retry could not start: {error}");
                        stage.record_error(run_id, &message);
                        log.error(&format!("hls: {message}"));
                        reason = "encoder exited";
                        break;
                    }
                }
            }
            reason = "encoder exited";
            stage.record_error(run_id, "the encoder closed its input");
            break;
        }
        match hub.wait_data_timeout(token, &mut buffer, POLL) {
            Wait::Data(read) => {
                let dropped = input.push(&buffer[..read]);
                stage.record_input(run_id, read as u64, dropped);
            }
            Wait::Idle => {}
            Wait::End => break,
        }
        let now = Instant::now();
        if now >= next_scan {
            next_scan = now + POLL;
            stage.scan_segments(run_id, &hub, token);
        }
    }
    if reason == "idle timeout" {
        log.info("hls: idle timeout; stopping the transcoder");
    }
    // Let the encoder finalize (stdin EOF) with a bounded grace, then kill it.
    input.finish();
    stop_writer(&mut writer, &child_slot);
    reap_child(&child_slot);
    stage.finish_run(run_id);
    let _ = fs::remove_dir_all(&dir);
    hub.unregister(token);
    log.info("hls: transcoder stopped");
}

/// Spawns the thread that copies queued chunks into the encoder's stdin.
fn spawn_writer(
    input: &Arc<EncoderInput>,
    stdin: ChildStdin,
) -> std::io::Result<thread::JoinHandle<()>> {
    let input = Arc::clone(input);
    thread::Builder::new()
        .name("xit-hls-enc".to_string())
        .stack_size(256 * 1024)
        .spawn(move || writer_loop(&input, stdin))
}

/// The child's exit status if it has already exited, without blocking.
fn child_exited(slot: &Arc<Mutex<Option<Child>>>) -> Option<std::process::ExitStatus> {
    let mut slot = slot.lock().ok()?;
    let child = slot.as_mut()?;
    match child.try_wait() {
        Ok(Some(status)) => Some(status),
        _ => None,
    }
}

/// Waits a bounded grace for the writer, kills a still-running encoder so a
/// blocked pipe write cannot wedge the worker, then joins the writer.
fn stop_writer(
    writer: &mut Option<thread::JoinHandle<()>>,
    child_slot: &Arc<Mutex<Option<Child>>>,
) {
    let deadline = Instant::now() + ENCODER_GRACE;
    if let Some(handle) = writer.as_ref() {
        while !handle.is_finished() && Instant::now() < deadline {
            thread::sleep(Duration::from_millis(20));
        }
        if !handle.is_finished() {
            if let Ok(mut slot) = child_slot.lock() {
                if let Some(child) = slot.as_mut() {
                    let _ = child.kill();
                }
            }
        }
    }
    if let Some(handle) = writer.take() {
        let _ = handle.join();
    }
}

/// Takes the child out of the shared slot and reaps it, killing only if it is
/// somehow still alive.
fn reap_child(slot: &Arc<Mutex<Option<Child>>>) {
    let child = match slot.lock() {
        Ok(mut slot) => slot.take(),
        Err(poisoned) => poisoned.into_inner().take(),
    };
    if let Some(mut child) = child {
        match child.try_wait() {
            Ok(Some(_)) => {}
            Ok(None) => {
                let _ = child.kill();
                let _ = child.wait();
            }
            Err(_) => {
                let _ = child.wait();
            }
        }
    }
}

/// Removes a failed attempt's partial HLS output, keeping its encoder log for
/// diagnosis as `encoder-hardware.log`.
fn clean_run_dir(dir: &Path) {
    if let Ok(entries) = fs::read_dir(dir) {
        for entry in entries.flatten() {
            let name = entry.file_name();
            let Some(name) = name.to_str() else {
                continue;
            };
            let segment = name.starts_with("seg") && name.ends_with(".ts");
            let segment_tmp = name.starts_with("seg") && name.ends_with(".ts.tmp");
            if segment || segment_tmp || name == "index.m3u8" {
                let _ = fs::remove_file(entry.path());
            }
        }
    }
    let log = dir.join("encoder.log");
    if log.is_file() {
        let hardware_log = dir.join("encoder-hardware.log");
        let _ = fs::remove_file(&hardware_log);
        let _ = fs::rename(&log, &hardware_log);
    }
}

/// Copies queued chunks into the encoder's stdin until the queue closes.
fn writer_loop(input: &EncoderInput, mut stdin: ChildStdin) {
    while let Some(chunk) = input.pop() {
        if stdin.write_all(&chunk).is_err() {
            input.fail();
            return;
        }
    }
    let _ = stdin.flush();
}

/// The complete argument list handed to the configured encoder: the user's
/// prefix arguments followed by the fixed pipeline.
///
/// The explicit `-map` pair is load-bearing, not decoration. An ISDB broadcast
/// multiplexes `arib_caption` and `bin_data` next to the video and audio; with
/// no `-map`, ffmpeg auto-selects the best stream of every type and tries to
/// bind the caption stream as WebVTT. This ffmpeg build has no `arib_caption`
/// decoder, so output setup fails with exit 234.
///
/// [LATCHFIX] The pair is **PID based**, `-map 0:i:0x<video>` and
/// `-map 0:i:0x<audio>`, not `0:v:0`/`0:a:0`. `0:v:0` means "the first video
/// stream this ffmpeg's probe happened to order first", which on a
/// multi-service multiplex is an arbitrary — and, when that service's ECM is
/// not purchased, undecodable — programme. The PIDs come from the current
/// tune's gate/PMT state and are never a fixed table.
/// `the_encoder_pins_the_gate_pids_in_both_profiles` pins the maps and
/// `the_hardware_profile_argument_list_is_pinned` pins the hardware list.
///
/// The software profile is byte-for-byte the historical list. The hardware
/// profile uses `/dev/dri/card0` (the server user is in `video`, not `render`),
/// deinterlaces in software with `yadif` (this host's VAAPI VPP cannot build a
/// `deinterlace_vaapi` pipeline), uploads the resulting NV12 frames and encodes
/// with `h264_vaapi` at the fixed [`HARDWARE_QP`] (this host's iHD driver offers
/// CQP only). The same audio and HLS tail as the software profile keeps the
/// output shape identical.
fn encoder_args(
    words: &[String],
    segment_pattern: &Path,
    playlist: &Path,
    segment_secs: u32,
    profile: EncoderSetting,
    pids: &EncoderPids,
) -> Vec<OsString> {
    let mut args: Vec<OsString> = words.iter().skip(1).map(OsString::from).collect();
    args.extend(
        ["-hide_banner", "-loglevel", "warning", "-nostdin", "-y"]
            .into_iter()
            .map(OsString::from),
    );
    if profile == EncoderSetting::Hardware {
        // A global device option; it must precede the input it applies to.
        args.extend(
            ["-vaapi_device", VAAPI_DEVICE]
                .into_iter()
                .map(OsString::from),
        );
    }
    args.extend(
        [
            // A live pipe must not be probed for the 5 MB default: the first
            // segment would wait for seconds of input. PAT/PMT repeat often
            // enough in a broadcast TS that 1 MB / 1 s is ample to find the
            // streams.
            "-probesize",
            "1000000",
            "-analyzeduration",
            "1000000",
            "-i",
            "pipe:0",
            // [LATCHFIX] The primary programme's own elementary PIDs. This
            // both excludes the arib_caption/bin_data PIDs (which this ffmpeg
            // cannot decode) and refuses to let stream order pick the
            // programme. `i:` addresses an MPEG-TS stream by PID.
            "-map",
        ]
        .into_iter()
        .map(OsString::from),
    );
    args.push(OsString::from(format!("0:i:0x{:x}", pids.video)));
    // A programme whose PMT named no audio gets no audio map: `-map 0:a:0`
    // would match nothing and make the encoder refuse to open its output.
    if pids.audio != 0 {
        args.push(OsString::from("-map"));
        args.push(OsString::from(format!("0:i:0x{:x}", pids.audio)));
    }
    match profile {
        EncoderSetting::Software => {
            args.extend(
                [
                    "-c:v",
                    "libx264",
                    "-preset",
                    "veryfast",
                    "-tune",
                    "zerolatency",
                    "-pix_fmt",
                    "yuv420p",
                    "-sc_threshold",
                    "0",
                    "-force_key_frames",
                ]
                .into_iter()
                .map(OsString::from),
            );
        }
        EncoderSetting::Hardware => {
            args.extend(
                [
                    // Deinterlace in software: this host's VAAPI VPP cannot
                    // build deinterlace_vaapi's processing pipeline ("the
                    // requested VAProfile is not supported"). yadif keeps the
                    // frame rate, and the encode itself stays on the GPU.
                    "-vf",
                    "yadif=mode=send_frame,format=nv12,hwupload",
                    "-c:v",
                    "h264_vaapi",
                    // Quality is a fixed QP, not a bitrate: this host's iHD
                    // driver supports only CQP for H.264 encode, so -b:v /
                    // -maxrate / -bufsize would make the encoder refuse to open.
                    // The value is HARDWARE_QP (22).
                    "-qp",
                ]
                .into_iter()
                .map(OsString::from),
            );
            args.push(OsString::from(HARDWARE_QP.to_string()));
            args.extend(
                [
                    // Four seconds at the 30 fps bench cadence; the forced
                    // keyframe expression below is authoritative at any rate.
                    "-g",
                    "120",
                    "-force_key_frames",
                ]
                .into_iter()
                .map(OsString::from),
            );
        }
    }
    args.push(OsString::from(format!(
        "expr:gte(t,n_forced*{segment_secs})"
    )));
    args.extend(
        ["-c:a", "aac", "-b:a", "128k", "-f", "hls", "-hls_time"]
            .into_iter()
            .map(OsString::from),
    );
    args.push(OsString::from(segment_secs.to_string()));
    args.extend(
        [
            "-hls_list_size",
            "0",
            "-hls_flags",
            "temp_file+independent_segments",
            "-hls_segment_filename",
        ]
        .into_iter()
        .map(OsString::from),
    );
    args.push(segment_pattern.as_os_str().to_os_string());
    args.push(playlist.as_os_str().to_os_string());
    args
}

/// Starts the encoder with the fixed pipeline arguments.
///
/// [LATCHFIX] The run's `encoder.log` opens with one header line naming the
/// profile, the programme and both PIDs, written by the server before the
/// encoder inherits the file as stderr. It is the per-run, inspectable record
/// of what the map pinned (the same values `/api/status` reports).
fn spawn_encoder(
    words: &[String],
    dir: &Path,
    segment_secs: u32,
    profile: EncoderSetting,
    pids: &EncoderPids,
) -> Result<(Child, ChildStdin), String> {
    let segment_pattern = dir.join("seg%05d.ts");
    let playlist = dir.join("index.m3u8");
    let mut log = fs::File::create(dir.join("encoder.log")).ok();
    if let Some(file) = log.as_mut() {
        let maps = if pids.audio != 0 {
            format!("0:i:0x{:x},0:i:0x{:x}", pids.video, pids.audio)
        } else {
            format!("0:i:0x{:x}", pids.video)
        };
        let _ = writeln!(
            file,
            "# xit-hls profile={} program={} video_pid=0x{:x} audio_pid=0x{:x} maps={}",
            profile.as_str(),
            pids.program,
            pids.video,
            pids.audio,
            maps
        );
        let _ = file.flush();
    }
    let stderr = log.map(Stdio::from).unwrap_or(Stdio::null());
    let mut command = Command::new(&words[0]);
    command.args(encoder_args(
        words,
        &segment_pattern,
        &playlist,
        segment_secs,
        profile,
        pids,
    ));
    command
        .env("XIT_HLS_DIR", dir)
        .env("XIT_HLS_PLAYLIST", &playlist)
        .env("XIT_HLS_SEGMENT_PATTERN", &segment_pattern)
        .env("XIT_HLS_SEGMENT_SECS", segment_secs.to_string())
        .stdin(Stdio::piped())
        .stdout(Stdio::null())
        .stderr(stderr);
    let mut child = command.spawn().map_err(|error| {
        format!(
            "cannot start the encoder {}: {error}",
            words.first().map(String::as_str).unwrap_or("")
        )
    })?;
    match child.stdin.take() {
        Some(stdin) => Ok((child, stdin)),
        None => {
            let _ = child.kill();
            let _ = child.wait();
            Err("the encoder has no stdin pipe".to_string())
        }
    }
}

/// A bounded drop-oldest queue between the hub worker and the encoder writer.
struct EncoderInput {
    inner: Mutex<InputInner>,
    ready: Condvar,
}

struct InputInner {
    chunks: VecDeque<Vec<u8>>,
    bytes: usize,
    capacity: usize,
    finishing: bool,
    failed: bool,
}

impl EncoderInput {
    fn new(capacity: usize) -> Arc<Self> {
        Arc::new(Self {
            inner: Mutex::new(InputInner {
                chunks: VecDeque::new(),
                bytes: 0,
                capacity,
                finishing: false,
                failed: false,
            }),
            ready: Condvar::new(),
        })
    }

    fn lock(&self) -> MutexGuard<'_, InputInner> {
        self.inner
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
    }

    /// Queues one chunk, shedding the oldest bytes to stay within capacity.
    /// Returns the number of bytes shed for this push.
    fn push(&self, data: &[u8]) -> u64 {
        if data.is_empty() {
            return 0;
        }
        let mut inner = self.lock();
        if inner.finishing || inner.failed {
            return data.len() as u64;
        }
        let mut dropped = 0u64;
        if data.len() >= inner.capacity {
            dropped += inner.bytes as u64;
            dropped += (data.len() - inner.capacity) as u64;
            inner.chunks.clear();
            inner.bytes = 0;
            let tail = &data[data.len() - inner.capacity..];
            inner.chunks.push_back(tail.to_vec());
            inner.bytes = tail.len();
        } else {
            while inner.bytes + data.len() > inner.capacity {
                match inner.chunks.pop_front() {
                    Some(old) => {
                        inner.bytes -= old.len();
                        dropped += old.len() as u64;
                    }
                    None => break,
                }
            }
            inner.chunks.push_back(data.to_vec());
            inner.bytes += data.len();
        }
        drop(inner);
        self.ready.notify_one();
        dropped
    }

    /// The next chunk, or `None` once the queue is finished or failed.
    fn pop(&self) -> Option<Vec<u8>> {
        let mut inner = self.lock();
        loop {
            if let Some(chunk) = inner.chunks.pop_front() {
                inner.bytes -= chunk.len();
                return Some(chunk);
            }
            if inner.finishing || inner.failed {
                return None;
            }
            inner = self
                .ready
                .wait(inner)
                .unwrap_or_else(|poisoned| poisoned.into_inner());
        }
    }

    /// Drains the queue and closes the encoder's stdin.
    fn finish(&self) {
        self.lock().finishing = true;
        self.ready.notify_all();
    }

    /// Abandons the queue because the encoder's stdin is broken.
    fn fail(&self) {
        self.lock().failed = true;
        self.ready.notify_all();
    }

    fn failed(&self) -> bool {
        self.lock().failed
    }
}

/// One completed segment in the live window.
#[derive(Clone, Debug, Eq, PartialEq)]
struct Segment {
    seq: u64,
    name: String,
}

/// The bounded, ordered window of segments the playlist advertises.
#[derive(Clone, Debug)]
struct SegmentWindow {
    capacity: usize,
    /// The media sequence of this run's `seg00000.ts`.
    base_seq: u64,
    /// The next file number to admit; earlier numbers are already seen.
    next_number: u64,
    entries: VecDeque<Segment>,
}

impl SegmentWindow {
    fn new(capacity: usize, base_seq: u64) -> Self {
        Self {
            capacity: capacity.max(1),
            base_seq,
            next_number: 0,
            entries: VecDeque::new(),
        }
    }

    /// Admits any new numbers in order and evicts the oldest over capacity.
    /// Returns `(admitted, evicted file names)`.
    fn observe(&mut self, numbers: &[u64]) -> (usize, Vec<String>) {
        let mut admitted = 0usize;
        let mut evicted = Vec::new();
        for &number in numbers {
            if number < self.next_number {
                continue;
            }
            self.next_number = number + 1;
            self.entries.push_back(Segment {
                seq: self.base_seq + number,
                name: segment_name(number),
            });
            admitted += 1;
            while self.entries.len() > self.capacity {
                if let Some(old) = self.entries.pop_front() {
                    evicted.push(old.name);
                }
            }
        }
        (admitted, evicted)
    }

    fn len(&self) -> usize {
        self.entries.len()
    }

    fn contains(&self, name: &str) -> bool {
        self.entries.iter().any(|entry| entry.name == name)
    }

    fn first_seq(&self) -> u64 {
        self.entries
            .front()
            .map(|entry| entry.seq)
            .unwrap_or(self.base_seq)
    }

    /// The live playlist: `EXT-X-TARGETDURATION` is one second above the
    /// requested segment length, so a slightly long final GOP never violates
    /// the spec's "target duration >= every EXTINF" rule.
    ///
    /// A second run's timestamps restart at zero, so its first segment is
    /// marked `EXT-X-DISCONTINUITY` even though the media sequence continues.
    fn playlist(&self, segment_secs: u32) -> String {
        let duration = segment_secs.max(1);
        let mut out = String::with_capacity(128 + self.entries.len() * 32);
        out.push_str("#EXTM3U\n");
        // `EXT-X-INDEPENDENT-SEGMENTS` is a protocol-version-6 tag.
        out.push_str("#EXT-X-VERSION:6\n");
        out.push_str(&format!("#EXT-X-TARGETDURATION:{}\n", duration + 1));
        out.push_str(&format!("#EXT-X-MEDIA-SEQUENCE:{}\n", self.first_seq()));
        out.push_str("#EXT-X-INDEPENDENT-SEGMENTS\n");
        for entry in &self.entries {
            if entry.seq == self.base_seq && self.base_seq > 0 {
                out.push_str("#EXT-X-DISCONTINUITY\n");
            }
            out.push_str(&format!("#EXTINF:{}.000,\n{}\n", duration, entry.name));
        }
        out
    }
}

/// `seg00007.ts` for file number 7.
fn segment_name(number: u64) -> String {
    format!("seg{number:05}.ts")
}

/// True for the only names the stage ever serves.
fn valid_segment_name(name: &str) -> bool {
    let middle = match name
        .strip_prefix("seg")
        .and_then(|rest| rest.strip_suffix(".ts"))
    {
        Some(middle) => middle,
        None => return false,
    };
    !middle.is_empty() && middle.len() <= 12 && middle.bytes().all(|byte| byte.is_ascii_digit())
}

/// The completed `segNNNNN.ts` file numbers in `dir`, ascending.
fn scan_segment_numbers(dir: &Path) -> Vec<u64> {
    let mut numbers = Vec::new();
    if let Ok(entries) = fs::read_dir(dir) {
        for entry in entries.flatten() {
            let name = entry.file_name();
            let name = match name.to_str() {
                Some(name) => name,
                None => continue,
            };
            if let Some(middle) = name
                .strip_prefix("seg")
                .and_then(|rest| rest.strip_suffix(".ts"))
            {
                if let Ok(number) = middle.parse::<u64>() {
                    numbers.push(number);
                }
            }
        }
    }
    numbers.sort_unstable();
    numbers
}

/// Splits `--hls-cmd` into words, honouring single and double quotes and
/// backslash escapes, so a path with spaces can be passed as one argument.
pub(crate) fn split_command(text: &str) -> Vec<String> {
    let mut words = Vec::new();
    let mut word = String::new();
    let mut quote: Option<char> = None;
    let mut escaped = false;
    for character in text.chars() {
        if escaped {
            word.push(character);
            escaped = false;
            continue;
        }
        match character {
            '\\' if quote != Some('\'') => escaped = true,
            '\'' | '"' => match quote {
                Some(open) if open == character => quote = None,
                None => quote = Some(character),
                Some(_) => word.push(character),
            },
            character if character.is_whitespace() && quote.is_none() => {
                if !word.is_empty() {
                    words.push(std::mem::take(&mut word));
                }
            }
            character => word.push(character),
        }
    }
    if !word.is_empty() {
        words.push(word);
    }
    words
}

#[cfg(test)]
mod tests {
    use super::*;

    /// [LATCHFIX] One PID from the environment, decimal or 0x-prefixed hex,
    /// for the env-gated manual encoders's fixtures.
    fn env_pid(name: &str, fallback: u16) -> u16 {
        match std::env::var(name) {
            Ok(value) => {
                let parsed = if let Some(hex) = value
                    .strip_prefix("0x")
                    .or_else(|| value.strip_prefix("0X"))
                {
                    u16::from_str_radix(hex, 16)
                } else {
                    value.parse::<u16>()
                };
                parsed.unwrap_or(fallback)
            }
            Err(_) => fallback,
        }
    }

    /// [LATCHFIX] The PIDs the unit tests pin: programme 1448 (the one-seg
    /// H.264 service of the TBS ch22 multiplex), video 0x181, audio 0x182.
    fn pinned_pids() -> EncoderPids {
        EncoderPids {
            program: 1448,
            video: 0x181,
            audio: 0x182,
        }
    }

    #[test]
    fn a_window_keeps_the_newest_segments_and_evicts_the_rest() {
        let mut window = SegmentWindow::new(6, 0);
        let (admitted, evicted) = window.observe(&[0, 1, 2, 3, 4, 5, 6, 7]);
        assert_eq!(admitted, 8);
        assert_eq!(evicted, vec!["seg00000.ts", "seg00001.ts"]);
        assert_eq!(window.len(), 6);
        assert_eq!(window.first_seq(), 2);
        let playlist = window.playlist(4);
        assert!(playlist.contains("#EXT-X-MEDIA-SEQUENCE:2\n"), "{playlist}");
        assert!(playlist.contains("seg00002.ts\n"), "{playlist}");
        assert!(playlist.contains("seg00007.ts\n"), "{playlist}");
        assert!(!playlist.contains("seg00001.ts"), "{playlist}");
    }

    #[test]
    fn a_rescan_does_not_readmit_known_segments() {
        let mut window = SegmentWindow::new(3, 10);
        assert_eq!(window.observe(&[0, 1]).0, 2);
        assert_eq!(window.observe(&[0, 1]).0, 0, "seen numbers are ignored");
        assert_eq!(window.observe(&[0, 1, 2, 3]).0, 2);
        assert_eq!(window.len(), 3);
        assert_eq!(window.first_seq(), 11);
    }

    #[test]
    fn media_sequence_continues_across_runs() {
        let mut first = SegmentWindow::new(2, 0);
        let _ = first.observe(&[0, 1, 2]);
        let total = 3;
        let mut second = SegmentWindow::new(2, total);
        let _ = second.observe(&[0, 1]);
        assert_eq!(second.first_seq(), 3, "a new run continues the sequence");
        assert!(second.playlist(4).contains("#EXT-X-MEDIA-SEQUENCE:3\n"));
        assert!(
            second.playlist(4).contains("#EXT-X-DISCONTINUITY\n"),
            "the new run's timestamps restart at zero"
        );
        assert!(
            !first.playlist(4).contains("#EXT-X-DISCONTINUITY"),
            "the first run needs no discontinuity"
        );
    }

    #[test]
    fn an_empty_window_still_renders_a_valid_playlist() {
        let window = SegmentWindow::new(6, 12);
        let playlist = window.playlist(4);
        assert!(playlist.starts_with("#EXTM3U\n"), "{playlist}");
        assert!(playlist.contains("#EXT-X-TARGETDURATION:5\n"), "{playlist}");
        assert!(
            playlist.contains("#EXT-X-MEDIA-SEQUENCE:12\n"),
            "{playlist}"
        );
        assert!(!playlist.contains("#EXTINF"), "{playlist}");
    }

    #[test]
    fn only_generated_segment_names_are_served() {
        assert!(valid_segment_name("seg00000.ts"));
        assert!(valid_segment_name("seg123.ts"));
        assert!(!valid_segment_name("seg.ts"));
        assert!(!valid_segment_name("seg00a00.ts"));
        assert!(!valid_segment_name("../seg00000.ts"));
        assert!(!valid_segment_name("index.m3u8"));
        assert!(!valid_segment_name("seg00000.ts.tmp"));
    }

    #[test]
    fn the_encoder_selects_only_the_first_video_and_audio_streams() {
        let words = vec![
            "ffmpeg".to_string(),
            "-threads".to_string(),
            "2".to_string(),
        ];
        let dir = Path::new("/tmp/xit-encoder-args");
        let pattern = dir.join("seg%05d.ts");
        let playlist = dir.join("index.m3u8");
        let args: Vec<String> = encoder_args(
            &words,
            &pattern,
            &playlist,
            4,
            EncoderSetting::Software,
            &pinned_pids(),
        )
        .iter()
        .map(|arg| arg.to_string_lossy().into_owned())
        .collect();
        assert_eq!(
            args,
            vec![
                "-threads",
                "2",
                "-hide_banner",
                "-loglevel",
                "warning",
                "-nostdin",
                "-y",
                "-probesize",
                "1000000",
                "-analyzeduration",
                "1000000",
                "-i",
                "pipe:0",
                "-map",
                "0:i:0x181",
                "-map",
                "0:i:0x182",
                "-c:v",
                "libx264",
                "-preset",
                "veryfast",
                "-tune",
                "zerolatency",
                "-pix_fmt",
                "yuv420p",
                "-sc_threshold",
                "0",
                "-force_key_frames",
                "expr:gte(t,n_forced*4)",
                "-c:a",
                "aac",
                "-b:a",
                "128k",
                "-f",
                "hls",
                "-hls_time",
                "4",
                "-hls_list_size",
                "0",
                "-hls_flags",
                "temp_file+independent_segments",
                "-hls_segment_filename",
                "/tmp/xit-encoder-args/seg%05d.ts",
                "/tmp/xit-encoder-args/index.m3u8",
            ]
        );
        // The mapping must stay after the input and before the codecs: a
        // `-map` before `-i` refers to the previous (nonexistent) input, and
        // one after `-c:v` would not select the video stream.
        let input = args.iter().position(|arg| arg == "-i").expect("an -i");
        assert_eq!(args[input + 1], "pipe:0");
        assert_eq!(
            &args[input + 2..input + 6],
            ["-map", "0:i:0x181", "-map", "0:i:0x182"]
        );
        let codec = args.iter().position(|arg| arg == "-c:v").expect("a -c:v");
        assert!(input + 2 < codec, "the mapping precedes the codecs");
    }

    #[test]
    fn the_hardware_profile_argument_list_is_pinned() {
        let words = vec![
            "ffmpeg".to_string(),
            "-threads".to_string(),
            "2".to_string(),
        ];
        let dir = Path::new("/tmp/xit-encoder-args");
        let pattern = dir.join("seg%05d.ts");
        let playlist = dir.join("index.m3u8");
        let args: Vec<String> = encoder_args(
            &words,
            &pattern,
            &playlist,
            4,
            EncoderSetting::Hardware,
            &pinned_pids(),
        )
        .iter()
        .map(|arg| arg.to_string_lossy().into_owned())
        .collect();
        assert_eq!(
            args,
            vec![
                "-threads",
                "2",
                "-hide_banner",
                "-loglevel",
                "warning",
                "-nostdin",
                "-y",
                "-vaapi_device",
                "/dev/dri/card0",
                "-probesize",
                "1000000",
                "-analyzeduration",
                "1000000",
                "-i",
                "pipe:0",
                "-map",
                "0:i:0x181",
                "-map",
                "0:i:0x182",
                "-vf",
                "yadif=mode=send_frame,format=nv12,hwupload",
                "-c:v",
                "h264_vaapi",
                "-qp",
                "22",
                "-g",
                "120",
                "-force_key_frames",
                "expr:gte(t,n_forced*4)",
                "-c:a",
                "aac",
                "-b:a",
                "128k",
                "-f",
                "hls",
                "-hls_time",
                "4",
                "-hls_list_size",
                "0",
                "-hls_flags",
                "temp_file+independent_segments",
                "-hls_segment_filename",
                "/tmp/xit-encoder-args/seg%05d.ts",
                "/tmp/xit-encoder-args/index.m3u8",
            ]
        );
        // The device option is global and must precede its input.
        let device = args
            .iter()
            .position(|arg| arg == "-vaapi_device")
            .expect("a -vaapi_device");
        assert_eq!(args[device + 1], "/dev/dri/card0");
        let input = args.iter().position(|arg| arg == "-i").expect("an -i");
        assert!(device < input, "the VAAPI device precedes the input");
        assert_eq!(args[input + 1], "pipe:0");
        assert_eq!(
            &args[input + 2..input + 6],
            ["-map", "0:i:0x181", "-map", "0:i:0x182"]
        );
        // No software codec option, and none of the hardware options the host
        // rejected in HWENC1, may leak into the corrected list.
        for forbidden in [
            "libx264",
            "-preset",
            "-tune",
            "-pix_fmt",
            "-sc_threshold",
            "-b:v",
            "-maxrate",
            "-bufsize",
        ] {
            assert!(
                !args.iter().any(|arg| arg == forbidden),
                "the hardware profile must not contain {forbidden}: {args:?}"
            );
        }
        assert!(
            !args.iter().any(|arg| arg.contains("deinterlace_vaapi")),
            "the host's VAAPI VPP cannot deinterlace: {args:?}"
        );
        // CQP is the only rate-control mode this host's iHD driver offers.
        let qp = args.iter().position(|arg| arg == "-qp").expect("a -qp");
        assert_eq!(args[qp + 1], HARDWARE_QP.to_string());
        let software: Vec<String> = encoder_args(
            &words,
            &pattern,
            &playlist,
            4,
            EncoderSetting::Software,
            &pinned_pids(),
        )
        .iter()
        .map(|arg| arg.to_string_lossy().into_owned())
        .collect();
        let hardware_tail = args.iter().position(|arg| arg == "-c:a").expect("a -c:a");
        let software_tail = software
            .iter()
            .position(|arg| arg == "-c:a")
            .expect("a -c:a");
        assert_eq!(
            &args[hardware_tail..],
            &software[software_tail..],
            "both profiles share the audio and HLS tail"
        );
    }

    #[test]
    fn the_encoder_queue_drops_oldest_and_counts_bytes() {
        let queue = EncoderInput::new(10);
        assert_eq!(queue.push(&[1u8; 6]), 0);
        assert_eq!(queue.push(&[2u8; 6]), 6, "the oldest six bytes are shed");
        assert_eq!(queue.pop(), Some(vec![2u8; 6]));
        queue.finish();
        assert_eq!(queue.pop(), None);
    }

    #[test]
    fn finishing_lets_the_writer_drain_before_it_closes() {
        let queue = EncoderInput::new(10);
        assert_eq!(queue.push(&[7u8; 4]), 0);
        queue.finish();
        assert_eq!(queue.pop(), Some(vec![7u8; 4]));
        assert_eq!(queue.pop(), None);
        assert_eq!(queue.push(&[8u8; 4]), 4, "no data is queued after finish");
    }

    #[test]
    fn the_idle_timer_and_a_stale_run_id_both_stop_the_worker() {
        let stage = Hls::new(
            Config {
                enabled: true,
                cmd: Some(vec!["true".to_string()]),
                idle: Duration::from_secs(2),
                window: 3,
                segment_secs: 1,
                pid_wait: Duration::ZERO,
                dir: None,
            },
            EncoderSetting::Software,
            None,
        );
        {
            let mut inner = stage.locked();
            inner.running = true;
            inner.run_id = 7;
            inner.last_activity = Instant::now();
        }
        assert!(!stage.should_stop(7), "a fresh run is not idle");
        assert!(stage.should_stop(6), "a stale run id must stop");
        stage.touch();
        {
            let mut inner = stage.locked();
            inner.last_activity = Instant::now() - Duration::from_secs(3);
        }
        assert!(
            stage.should_stop(7),
            "three seconds is past a two-second idle"
        );
        stage.finish_run(7);
        assert!(!stage.locked().running);
    }

    #[test]
    fn the_command_splitter_honours_quotes() {
        assert_eq!(
            split_command("ffmpeg -hide_banner"),
            vec!["ffmpeg".to_string(), "-hide_banner".to_string()]
        );
        assert_eq!(
            split_command("'/opt/with space/ffmpeg' -x"),
            vec!["/opt/with space/ffmpeg".to_string(), "-x".to_string()]
        );
        assert_eq!(
            split_command(r#"a "b c" d\ e"#),
            vec!["a".to_string(), "b c".to_string(), "d e".to_string()]
        );
    }

    #[test]
    fn the_generated_maps_use_the_gate_supplied_pids() {
        // A different programme set than the pinned-list tests: the maps must
        // follow the argument, never a hard-coded table.
        let words = vec!["ffmpeg".to_string()];
        let dir = Path::new("/tmp/xit-encoder-args");
        let pattern = dir.join("seg%05d.ts");
        let playlist = dir.join("index.m3u8");
        let pids = EncoderPids {
            program: 1064,
            video: 0x111,
            audio: 0x112,
        };
        for profile in [EncoderSetting::Software, EncoderSetting::Hardware] {
            let args: Vec<String> = encoder_args(&words, &pattern, &playlist, 4, profile, &pids)
                .iter()
                .map(|arg| arg.to_string_lossy().into_owned())
                .collect();
            let maps: Vec<&String> = args
                .iter()
                .enumerate()
                .filter(|(index, _)| args.get(*index).map(String::as_str) == Some("-map"))
                .map(|(index, _)| args.get(index + 1).expect("a map value"))
                .collect();
            assert_eq!(maps, ["0:i:0x111", "0:i:0x112"], "{profile:?}: {args:?}");
            for legacy in ["0:v:0", "0:a:0"] {
                assert!(
                    !args.iter().any(|arg| arg == legacy),
                    "{profile:?} still contains {legacy}: {args:?}"
                );
            }
        }
    }

    #[test]
    fn a_programme_without_audio_gets_only_the_video_map() {
        let words = vec!["ffmpeg".to_string()];
        let dir = Path::new("/tmp/xit-encoder-args");
        let pattern = dir.join("seg%05d.ts");
        let playlist = dir.join("index.m3u8");
        let pids = EncoderPids {
            program: 1024,
            video: 0x101,
            audio: 0,
        };
        let args: Vec<String> = encoder_args(
            &words,
            &pattern,
            &playlist,
            4,
            EncoderSetting::Software,
            &pids,
        )
        .iter()
        .map(|arg| arg.to_string_lossy().into_owned())
        .collect();
        let maps: Vec<&String> = args
            .iter()
            .enumerate()
            .filter(|(index, _)| args.get(*index).map(String::as_str) == Some("-map"))
            .map(|(index, _)| args.get(index + 1).expect("a map value"))
            .collect();
        assert_eq!(maps, ["0:i:0x101"], "{args:?}");
        assert!(
            !args.iter().any(|arg| arg == "0:a:0"),
            "no audio map may be invented: {args:?}"
        );
    }

    #[test]
    fn the_primary_is_the_first_programme_the_gate_certifies() {
        #[allow(clippy::too_many_arguments)]
        fn record(
            program: u32,
            video: u32,
            audio: u32,
            decodable: bool,
            total: u64,
            undecrypted: u64,
            unpurchased: u32,
        ) -> crate::state::ProgramRecord {
            crate::state::ProgramRecord {
                program_number: program,
                flags: if decodable {
                    crate::state::PROGRAM_DECODABLE | crate::state::PROGRAM_WINDOW_READY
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
        fn live(service_id: u16, video: u16, audio: u16) -> LiveProgram {
            LiveProgram {
                service_id,
                video_pid: video,
                audio_pid: audio,
            }
        }

        // The TBS ch22 shape: programme 1064 is first in the PAT, carries
        // ancillary PIDs and a never-purchased ECM, so its whole window is
        // still scrambled; 1448 is the free one-seg service and is certified.
        let gate = [
            record(1064, 0x111, 0x112, false, 20_000, 18_000, 4),
            record(1448, 0x181, 0x182, true, 2_000, 0, 0),
        ];
        let services = [live(1064, 0x111, 0x112), live(1448, 0x181, 0x182)];
        assert_eq!(
            choose_pids(&gate, &services, true),
            Some(EncoderPids {
                program: 1448,
                video: 0x181,
                audio: 0x182
            })
        );

        // The live regression: the main programme has only 180 cumulative
        // packets in the whole capture and 16 of them were the pre-key warmup.
        // A total/zero-count criterion rejects it forever; the window verdict
        // (64 packets, none still scrambled, fresh start codes) certifies it.
        let warm = [
            record(1064, 0x111, 0x112, false, 1_000, 1_000, 9),
            record(1448, 0x181, 0x182, true, 180, 16, 0),
        ];
        assert_eq!(
            choose_pids(&warm, &services, true),
            Some(EncoderPids {
                program: 1448,
                video: 0x181,
                audio: 0x182
            })
        );

        // A programme whose PMT names no audio is still pinned; the encoder
        // then maps the video PID alone. A programme with no video PID is not
        // a candidate at all.
        let no_audio = [
            record(1064, 0x111, 0x112, false, 0, 0, 0),
            record(1448, 0x181, 0, true, 200, 0, 0),
        ];
        assert_eq!(
            choose_pids(&no_audio, &services, true),
            Some(EncoderPids {
                program: 1448,
                video: 0x181,
                audio: 0
            })
        );
        let no_video = [record(1448, 0, 0x182, true, 200, 0, 0)];
        assert_eq!(choose_pids(&no_video, &services, true), None);

        // Nothing decodable on the multiplex: wait for a verdict, never pick
        // the first live PAT entry (which is exactly the undecodable decoy).
        let all_unpurchased = [record(1064, 0x111, 0x112, false, 20_000, 18_000, 4)];
        assert_eq!(choose_pids(&all_unpurchased, &services, true), None);

        // The gate is responsible but has not reported yet: 503, not a guess.
        assert_eq!(choose_pids(&[], &services, true), None);

        // Descrambling is disabled (no card configured): the stream is clear,
        // so the first live programme with a video PID is the honest choice.
        assert_eq!(
            choose_pids(&[], &services, false),
            Some(EncoderPids {
                program: 1064,
                video: 0x111,
                audio: 0x112
            })
        );
        // ... and a video-only programme is still the fallback choice.
        assert_eq!(
            choose_pids(&[], &[live(1448, 0x181, 0)], false),
            Some(EncoderPids {
                program: 1448,
                video: 0x181,
                audio: 0
            })
        );
    }

    fn temporary_base(tag: &str) -> PathBuf {
        let base = std::env::temp_dir().join(format!(
            "xit-latchfix-{tag}-{}-{}",
            std::process::id(),
            Instant::now().elapsed().as_nanos()
        ));
        let _ = fs::remove_dir_all(&base);
        fs::create_dir_all(&base).expect("create the test base");
        base
    }

    #[test]
    fn the_disabled_config_never_spawns_a_child() {
        let stage = Arc::new(Hls::new(
            Config {
                enabled: false,
                cmd: Some(vec!["/bin/true".to_string()]),
                idle: Duration::from_secs(30),
                window: 6,
                segment_secs: 4,
                pid_wait: Duration::ZERO,
                dir: None,
            },
            EncoderSetting::Software,
            None,
        ));
        let hub = Arc::new(Hub::new(1024 * 1024));
        hub.begin_run();
        let log = Log::open(None, crate::logging::Level::Error).expect("a log sink");
        assert!(!stage.is_enabled());
        assert!(matches!(
            stage.ensure_running(&hub, &log, &|| None),
            Err(StartError::Disabled)
        ));
        let view = stage.view(&hub);
        assert!(!view.enabled);
        assert_eq!(view.state, "disabled");
        assert_eq!(view.encoder, "none");
        assert!(stage.locked().child.is_none());
    }

    #[test]
    fn an_unknown_programme_answers_waiting_and_never_spawns() {
        let base = temporary_base("waiting");
        let hub = Arc::new(Hub::new(1024 * 1024));
        hub.begin_run();
        let stage = Arc::new(Hls::new(
            Config {
                enabled: true,
                cmd: Some(vec!["/bin/true".to_string()]),
                idle: Duration::from_secs(30),
                window: 6,
                segment_secs: 4,
                pid_wait: Duration::ZERO,
                dir: Some(base.clone()),
            },
            EncoderSetting::Software,
            None,
        ));
        let log = Log::open(None, crate::logging::Level::Error).expect("a log sink");
        let provider = || None;
        match stage.ensure_running(&hub, &log, &provider) {
            Err(StartError::Waiting(message)) => {
                assert!(message.contains("decodable"), "{message}");
            }
            other => panic!("expected Waiting, got {other:?}"),
        }
        let view = stage.view(&hub);
        assert_eq!(view.state, "idle");
        assert_eq!(view.program, 0);
        assert_eq!(view.video_pid, 0);
        assert_eq!(view.audio_pid, 0);
        assert!(
            view.last_error
                .as_deref()
                .is_some_and(|text| text.contains("decodable")),
            "{:?}",
            view.last_error
        );
        let runs: Vec<_> = fs::read_dir(&base)
            .expect("read the base")
            .flatten()
            .filter(|entry| entry.file_name().to_string_lossy().starts_with("xit-hls-"))
            .collect();
        assert!(runs.is_empty(), "no run directory may be created: {runs:?}");
        stage.shutdown();
    }

    /// [INVESTIGATE] The waiting state must be left by a *gate transition*,
    /// not only by a new playlist request. `retry_waiting` is the watcher's one
    /// step: while the stage is waiting and the gate now names a decodable
    /// programme, it starts the encoder and clears the wait.
    #[cfg(unix)]
    #[test]
    fn the_waiting_state_leaves_when_the_gate_names_a_programme() {
        use std::os::unix::fs::PermissionsExt;

        let base = temporary_base("gate-exit");
        let script = base.join("hold.sh");
        fs::write(&script, "#!/bin/sh\nexec sleep 30\n").expect("write the holding encoder");
        let mut perms = fs::metadata(&script).expect("stat").permissions();
        perms.set_mode(0o755);
        fs::set_permissions(&script, perms).expect("chmod");

        let hub = Arc::new(Hub::new(1024 * 1024));
        hub.begin_run();
        let stage = Arc::new(Hls::new(
            Config {
                enabled: true,
                cmd: Some(vec![script.to_string_lossy().into_owned()]),
                idle: Duration::from_secs(30),
                window: 6,
                segment_secs: 4,
                pid_wait: Duration::ZERO,
                dir: Some(base.clone()),
            },
            EncoderSetting::Software,
            None,
        ));
        let log = Log::open(None, crate::logging::Level::Error).expect("a log sink");
        let none = || None;
        assert!(matches!(
            stage.ensure_running(&hub, &log, &none),
            Err(StartError::Waiting(_))
        ));
        assert!(stage.waiting(), "the 503 arms the waiting state");

        let pids = pinned_pids();
        let some = move || Some(pids);
        assert!(
            stage.retry_waiting(&hub, &log, &some),
            "the gate transition leaves the waiting state"
        );
        assert!(!stage.waiting());
        let view = stage.view(&hub);
        assert_eq!(view.state, "running");
        assert!(view.last_error.is_none(), "the waiting error is cleared");
        assert_eq!(view.video_pid, pids.video);

        stage.shutdown();
        let _ = fs::remove_dir_all(&base);
    }

    #[cfg(unix)]
    #[test]
    fn a_known_programme_spawns_pinned_and_the_fallback_keeps_the_pids() {
        use std::os::unix::fs::PermissionsExt;

        let base = temporary_base("spawn");
        // The script records its argv into the run directory and exits; the
        // hardware attempt therefore fails inside STARTUP_WINDOW and the
        // software fallback runs once.
        let script = base.join("encoder.sh");
        fs::write(
            &script,
            "#!/bin/sh
printf '%s\n' \"$*\" >> \"$XIT_HLS_DIR/argv.log\"\nexit 1\n",
        )
        .expect("write the fake encoder");
        let mut perms = fs::metadata(&script).expect("stat").permissions();
        perms.set_mode(0o755);
        fs::set_permissions(&script, perms).expect("chmod");

        let hub = Arc::new(Hub::new(1024 * 1024));
        hub.begin_run();
        let stage = Arc::new(Hls::new(
            Config {
                enabled: true,
                cmd: Some(vec![script.to_string_lossy().into_owned()]),
                idle: Duration::from_secs(30),
                window: 6,
                segment_secs: 4,
                pid_wait: Duration::ZERO,
                dir: Some(base.clone()),
            },
            EncoderSetting::Hardware,
            None,
        ));
        let log = Log::open(None, crate::logging::Level::Error).expect("a log sink");
        let pids = pinned_pids();
        let provider = move || Some(pids);
        stage.ensure_running(&hub, &log, &provider).expect("starts");

        let deadline = Instant::now() + Duration::from_secs(10);
        let mut argv_lines: Vec<String> = Vec::new();
        let mut run_dir = None;
        while Instant::now() < deadline {
            if let Ok(entries) = fs::read_dir(&base) {
                for entry in entries.flatten() {
                    let path = entry.path();
                    if path.is_dir() && entry.file_name().to_string_lossy().starts_with("xit-hls-")
                    {
                        let argv = path.join("argv.log");
                        if let Ok(text) = fs::read_to_string(&argv) {
                            let lines: Vec<String> = text.lines().map(str::to_string).collect();
                            if lines.len() >= 2 {
                                argv_lines = lines;
                                run_dir = Some(path);
                                break;
                            }
                        }
                    }
                }
            }
            if run_dir.is_some() {
                break;
            }
            thread::sleep(Duration::from_millis(25));
        }
        let run_dir = run_dir.expect("both encoder attempts recorded their argv");
        assert_eq!(argv_lines.len(), 2, "{argv_lines:?}");
        for line in &argv_lines {
            assert!(
                line.contains("-map 0:i:0x181 -map 0:i:0x182"),
                "both attempts must pin the gate PIDs: {line}"
            );
        }
        let hardware = fs::read_to_string(run_dir.join("encoder-hardware.log")).expect("hw log");
        assert!(
            hardware.starts_with(
                "# xit-hls profile=hardware program=1448 video_pid=0x181 audio_pid=0x182"
            ),
            "{hardware}"
        );
        let software = fs::read_to_string(run_dir.join("encoder.log")).expect("sw log");
        assert!(
            software.starts_with(
                "# xit-hls profile=software program=1448 video_pid=0x181 audio_pid=0x182"
            ),
            "{software}"
        );
        let view = stage.view(&hub);
        assert_eq!(view.program, 1448);
        assert_eq!(view.video_pid, 0x181);
        assert_eq!(view.audio_pid, 0x182);
        stage.shutdown();
        let _ = fs::remove_dir_all(&base);
    }

    /// The manual encoder-plumbing check: feed a clear TS through a real hub
    /// into a real ffmpeg, then prove the produced segment is H.264/AAC with
    /// ffprobe. Skipped unless `XIT_HLS_TS` (a TS path) and `XIT_HLS_FFMPEG`
    /// (the encoder binary) are set, because neither is a build dependency.
    #[test]
    fn ffmpeg_plumbing_with_a_clear_ts() {
        let ts = match std::env::var("XIT_HLS_TS") {
            Ok(path) => path,
            Err(_) => return,
        };
        let ffmpeg = match std::env::var("XIT_HLS_FFMPEG") {
            Ok(path) => path,
            Err(_) => return,
        };
        let ffprobe = std::env::var("XIT_HLS_FFPROBE").unwrap_or_else(|_| "ffprobe".to_string());
        let data = fs::read(&ts).expect("read the clear TS");
        assert_eq!(
            data.len() % crate::stream::PACKET_SIZE,
            0,
            "TS is packet aligned"
        );

        let hub = Arc::new(Hub::new(4 * 1024 * 1024));
        hub.begin_run();
        let stage = Arc::new(Hls::new(
            Config {
                enabled: true,
                cmd: Some(vec![ffmpeg]),
                idle: Duration::from_secs(30),
                window: 6,
                segment_secs: 1,
                pid_wait: Duration::from_secs(2),
                dir: None,
            },
            EncoderSetting::Software,
            None,
        ));
        let log = Log::open(None, crate::logging::Level::Error).expect("a log sink");
        // [LATCHFIX] The map is PID pinned, so the manual fixture must name its
        // elementary PIDs (defaults: the ch24 bench shape, video 0x100/audio
        // 0x101). XIT_HLS_VIDEO_PID / XIT_HLS_AUDIO_PID override them.
        let pids = EncoderPids {
            program: env_pid("XIT_HLS_PROGRAM", 1),
            video: env_pid("XIT_HLS_VIDEO_PID", 0x100),
            audio: env_pid("XIT_HLS_AUDIO_PID", 0x101),
        };
        let provider = move || Some(pids);
        stage
            .ensure_running(&hub, &log, &provider)
            .expect("the encoder starts on a running hub");
        // Feed at roughly a live pace. Offering the whole file in one burst
        // would shed most of it through the two drop-oldest queues, leaving
        // the encoder a fragment smaller than its probe window.
        for chunk in data.chunks(crate::stream::PACKET_SIZE * 512) {
            hub.offer(chunk);
            thread::sleep(Duration::from_millis(10));
        }
        let deadline = Instant::now() + Duration::from_secs(60);
        let mut segment = None;
        while Instant::now() < deadline {
            let playlist = stage.playlist();
            if let Some(name) = playlist
                .lines()
                .rev()
                .find(|line| line.ends_with(".ts"))
                .map(str::to_string)
            {
                if let Some(bytes) = stage.segment(&name) {
                    segment = Some((name, bytes));
                    break;
                }
            }
            thread::sleep(Duration::from_millis(100));
        }
        hub.end_run();
        stage.shutdown();
        let (name, bytes) = segment.expect("at least one segment was produced");
        let path = std::env::temp_dir().join(format!("xit-hls-check-{name}"));
        fs::write(&path, &bytes).expect("write the produced segment");
        let output = Command::new(ffprobe)
            .arg("-v")
            .arg("error")
            .arg("-show_entries")
            .arg("stream=codec_name,codec_type")
            .arg("-of")
            .arg("default=noprint_wrappers=1")
            .arg(&path)
            .output()
            .expect("run ffprobe");
        let text = String::from_utf8_lossy(&output.stdout).to_string();
        let _ = fs::remove_file(&path);
        assert!(
            output.status.success(),
            "ffprobe failed: {}",
            String::from_utf8_lossy(&output.stderr)
        );
        assert!(text.contains("codec_name=h264"), "no H.264 video: {text}");
        assert!(text.contains("codec_name=aac"), "no AAC audio: {text}");
        println!("hls segment {name}: {text}");
    }
    /// End-to-end oracle for the ISDB caption case. `XIT_HLS_CAPTION_TS` names
    /// a decoded transport stream that carries `arib_caption` and
    /// `bin_data`; `XIT_HLS_FFMPEG` names an ffmpeg with no arib_caption
    /// decoder. Without the explicit `-map` pair this exits 234 before writing
    /// a segment; with it the same bytes transcode to H.264/AAC HLS. Ignored
    /// unless both variables are set, so the ordinary suite stays offline.
    #[test]
    fn ffmpeg_with_explicit_maps_transcodes_a_caption_capture() {
        let ts = match std::env::var("XIT_HLS_CAPTION_TS") {
            Ok(path) => path,
            Err(_) => return,
        };
        let ffmpeg = match std::env::var("XIT_HLS_FFMPEG") {
            Ok(path) => path,
            Err(_) => return,
        };
        let ffprobe = std::env::var("XIT_HLS_FFPROBE").unwrap_or_else(|_| "ffprobe".to_string());
        let data = fs::read(&ts).expect("read the caption capture");
        assert_eq!(
            data.len() % crate::stream::PACKET_SIZE,
            0,
            "the capture is packet aligned"
        );
        let dir = std::env::temp_dir().join(format!(
            "xit-hls-caption-{}-{}",
            std::process::id(),
            Instant::now().elapsed().as_nanos()
        ));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).expect("create the run directory");

        // This is the server's own spawn path and therefore its exact argument
        // list, not a copy of it.
        // [LATCHFIX] The ch24 bench capture's own elementary PIDs. The
        // defaults are the capture's; env overrides select another fixture.
        let pids = EncoderPids {
            program: env_pid("XIT_HLS_PROGRAM", 1),
            video: env_pid("XIT_HLS_VIDEO_PID", 0x100),
            audio: env_pid("XIT_HLS_AUDIO_PID", 0x101),
        };
        let (mut child, mut stdin) =
            spawn_encoder(&[ffmpeg], &dir, 4, EncoderSetting::Software, &pids)
                .expect("start the encoder");
        let writer = thread::spawn(move || {
            let _ = stdin.write_all(&data);
        });
        let deadline = Instant::now() + Duration::from_secs(180);
        let status = loop {
            match child.try_wait() {
                Ok(Some(status)) => break status,
                Ok(None) if Instant::now() < deadline => {
                    thread::sleep(Duration::from_millis(50));
                }
                Ok(None) => {
                    let _ = child.kill();
                    let _ = child.wait();
                    panic!("the encoder did not finish within 180 s");
                }
                Err(error) => panic!("waiting for the encoder failed: {error}"),
            }
        };
        writer.join().expect("the stdin writer");
        let encoder_log = fs::read_to_string(dir.join("encoder.log")).unwrap_or_default();
        assert!(
            status.success(),
            "the encoder exited {status}: {encoder_log}"
        );
        let segments = scan_segment_numbers(&dir);
        assert!(
            !segments.is_empty(),
            "the encoder wrote no HLS segment: {encoder_log}"
        );
        let first = dir.join(format!("seg{:05}.ts", segments[0]));
        let output = Command::new(ffprobe)
            .arg("-v")
            .arg("error")
            .arg("-show_entries")
            .arg("stream=codec_name,codec_type")
            .arg("-of")
            .arg("default=noprint_wrappers=1")
            .arg(&first)
            .output()
            .expect("run ffprobe");
        let text = String::from_utf8_lossy(&output.stdout).to_string();
        assert!(
            output.status.success(),
            "ffprobe failed: {}",
            String::from_utf8_lossy(&output.stderr)
        );
        assert!(text.contains("codec_name=h264"), "no H.264 video: {text}");
        assert!(text.contains("codec_name=aac"), "no AAC audio: {text}");
        println!(
            "caption capture: {} segments {:?}, first segment {text}",
            segments.len(),
            segments
        );
        let _ = fs::remove_dir_all(&dir);
    }
}
