use std::cell::RefCell;
use std::collections::VecDeque;
use std::rc::Rc;

use js_sys::{Array, Float32Array, Object, Reflect, Uint8Array};
use wasm_bindgen::prelude::*;
use wasm_bindgen::JsCast;
use wasm_bindgen_futures::{spawn_local, JsFuture};
use web_sys::{
    DedicatedWorkerGlobalScope, MessageEvent, ReadableStreamDefaultReader, RequestCache,
    RequestInit, Response,
};

use crate::core_ffi::Mpeg2Core;
use crate::demux::{find_start_code, AudioFrame, DemuxEvent, TsDemuxer, VideoAu};

// Live-edge buffer profile (WASM3 original)
const LIVE_EDGE_MAX_VIDEO_AUS: usize = 75;
const LIVE_EDGE_MAX_QUEUE_BYTES: usize = 4 * 1024 * 1024;

// Smooth buffer profile (WASM4/WASM5 default)
const DEFAULT_LIVE_DELAY_SEC: f64 = 5.0;
const SMOOTH_START_BUFFER_SEC: f64 = 1.75;
const SMOOTH_TARGET_BUFFER_SEC: f64 = 4.5;
const SMOOTH_HIGH_WATER_VIDEO_AUS: usize = 300;
const SMOOTH_HIGH_WATER_BYTES: usize = 24 * 1024 * 1024;
const LIVE_STALL_TIMEOUT_MS: i32 = 3000;

struct BufferPreset {
    start_sec: f64,
    target_sec: f64,
    high_aus: usize,
    high_bytes: usize,
}

fn buffer_preset(mode: &str) -> BufferPreset {
    match mode {
        "small" | "live-edge" => BufferPreset {
            start_sec: 0.5,
            target_sec: 1.2,
            high_aus: LIVE_EDGE_MAX_VIDEO_AUS,
            high_bytes: LIVE_EDGE_MAX_QUEUE_BYTES,
        },
        "medium" => BufferPreset {
            start_sec: 1.0,
            target_sec: 2.5,
            high_aus: 180,
            high_bytes: 12 * 1024 * 1024,
        },
        _ => BufferPreset {
            start_sec: SMOOTH_START_BUFFER_SEC,
            target_sec: SMOOTH_TARGET_BUFFER_SEC,
            high_aus: SMOOTH_HIGH_WATER_VIDEO_AUS,
            high_bytes: SMOOTH_HIGH_WATER_BYTES,
        },
    }
}

struct PtsNorm {
    base: Option<i64>,
    last_raw: i64,
    unwrap: i64,
}

impl PtsNorm {
    fn new() -> Self {
        Self {
            base: None,
            last_raw: 0,
            unwrap: 0,
        }
    }

    fn norm(&mut self, raw_u64: u64) -> (i32, bool) {
        let raw = raw_u64 as i64;
        if self.last_raw > 0 && raw > 0 && raw < self.last_raw - 0x2000_0000 {
            self.unwrap += 0x2_0000_0000;
        }
        if raw > 0 {
            self.last_raw = raw;
        }
        let abs = raw + self.unwrap;
        let base = *self.base.get_or_insert(abs);
        let mut v = abs - base;
        let mut reset = false;
        if v > 0x7ff0_0000 || v < -450_000 {
            self.base = Some(abs);
            v = 0;
            reset = true;
        }
        (v as i32, reset)
    }

    fn denorm(&self, v: i32) -> f64 {
        (v as i64 + self.base.unwrap_or(0)) as f64
    }
}

struct WorkerState {
    core: Mpeg2Core,
    scope: DedicatedWorkerGlobalScope,
    mode: String,
    buffer_mode: String,
    url: String,
    started: bool,
    paused: bool,
    eof: bool,
    prebuffer_done: bool,
    target_delay_sec: f64,
    video_fps: f64,
    last_buf_report_ms: f64,
    newest_video_pts_sec: Option<f64>,

    need_video: i32,
    need_audio: f64,
    need_seq: bool,

    in_ptr: i32,
    in_cap: i32,
    audio_inited: bool,
    core_audio_inited: bool,
    use_webcodecs_audio: bool,
    audio_send_errors: u32,

    decoded_frames: u64,
    decoded_audio_frames: u64,
    total_decode_ms: f64,
    resync_count: u64,
    gop_drops: u64,

    pts_norm: PtsNorm,
    demux_pts_norm: PtsNorm,
    demux: TsDemuxer,
    video_q: VecDeque<VideoAu>,
    video_q_bytes: usize,
    audio_q: VecDeque<AudioFrame>,
    plane_scratch: Vec<u8>,
    pcm_scratch: Vec<f32>,
    lowres: i32,
    stopped: bool,
    target_program: Option<u16>,
}

impl WorkerState {
    fn new(core: Mpeg2Core, scope: DedicatedWorkerGlobalScope) -> Self {
        Self {
            core,
            scope,
            mode: "live".to_string(),
            buffer_mode: "big".to_string(),
            url: "stream.ts?trim=1".to_string(),
            started: false,
            paused: false,
            eof: false,
            prebuffer_done: false,
            target_delay_sec: DEFAULT_LIVE_DELAY_SEC,
            video_fps: 29.97,
            last_buf_report_ms: 0.0,
            newest_video_pts_sec: None,
            need_video: 0,
            need_audio: 0.0,
            need_seq: true,
            in_ptr: 0,
            in_cap: 0,
            audio_inited: false,
            core_audio_inited: false,
            use_webcodecs_audio: false,
            audio_send_errors: 0,
            decoded_frames: 0,
            decoded_audio_frames: 0,
            total_decode_ms: 0.0,
            resync_count: 0,
            gop_drops: 0,
            pts_norm: PtsNorm::new(),
            demux_pts_norm: PtsNorm::new(),
            demux: TsDemuxer::new(),
            video_q: VecDeque::new(),
            video_q_bytes: 0,
            audio_q: VecDeque::new(),
            plane_scratch: Vec::new(),
            pcm_scratch: Vec::new(),
            lowres: 0,
            stopped: false,
            target_program: None,
        }
    }

    fn ensure_input(&mut self, n: usize) {
        let need = n as i32;
        if need <= self.in_cap {
            return;
        }
        if self.in_ptr != 0 {
            self.core.free(self.in_ptr);
        }
        self.in_cap = need.max(256 * 1024);
        self.in_ptr = self.core.malloc(self.in_cap);
    }

    fn write_input(&mut self, data: &[u8]) {
        self.ensure_input(data.len() + 64);
        let heap = self.core.heap_u8();
        let dst = heap.subarray(self.in_ptr as u32, (self.in_ptr as u32) + (data.len() as u32));
        dst.copy_from(data);
    }

    fn post_obj(&self, obj: &Object) {
        let _ = self.scope.post_message(obj);
    }

    fn post_msg(&self, typ: &str, msg: &str) {
        let obj = Object::new();
        let _ = Reflect::set(&obj, &"type".into(), &typ.into());
        let _ = Reflect::set(&obj, &"message".into(), &msg.into());
        self.post_obj(&obj);
    }

    fn copy_plane_to_js(&mut self, ptr: i32, stride: i32, w: i32, h: i32) -> Uint8Array {
        let wu = w.max(0) as usize;
        let hu = h.max(0) as usize;
        let su = stride.max(0) as usize;
        let total = wu * hu;
        self.plane_scratch.resize(total, 0);
        let heap = self.core.heap_u8();
        let base = ptr as u32;
        if su == wu {
            let sub = heap.subarray(base, base + total as u32);
            sub.copy_to(&mut self.plane_scratch[..]);
        } else {
            for y in 0..hu {
                let row_start = base + (y * su) as u32;
                let sub = heap.subarray(row_start, row_start + wu as u32);
                sub.copy_to(&mut self.plane_scratch[y * wu..(y + 1) * wu]);
            }
        }
        let out = Uint8Array::new_with_length(total as u32);
        out.copy_from(&self.plane_scratch[..]);
        out
    }

    fn emit_video_frame(&mut self, decode_ms: f64) {
        let w = self.core.w_video_width();
        let h = self.core.w_video_height();
        let fmt = self.core.w_video_format();
        let (cw, ch) = match fmt {
            0 | 12 => ((w + 1) >> 1, (h + 1) >> 1),
            4 | 13 => ((w + 1) >> 1, h),
            _ => (w, h),
        };
        let y = self.copy_plane_to_js(self.core.w_video_plane(0), self.core.w_video_stride(0), w, h);
        let u = self.copy_plane_to_js(self.core.w_video_plane(1), self.core.w_video_stride(1), cw, ch);
        let v = self.copy_plane_to_js(self.core.w_video_plane(2), self.core.w_video_stride(2), cw, ch);
        let fpts = self.pts_norm.denorm(self.core.w_video_pts());
        let interlaced = self.core.w_video_interlaced() != 0;

        self.decoded_frames += 1;
        self.total_decode_ms += decode_ms;
        self.need_video -= 1;

        let obj = Object::new();
        let _ = Reflect::set(&obj, &"type".into(), &"frame".into());
        let _ = Reflect::set(&obj, &"y".into(), &y.buffer());
        let _ = Reflect::set(&obj, &"u".into(), &u.buffer());
        let _ = Reflect::set(&obj, &"v".into(), &v.buffer());
        let _ = Reflect::set(&obj, &"w".into(), &w.into());
        let _ = Reflect::set(&obj, &"h".into(), &h.into());
        let _ = Reflect::set(&obj, &"cw".into(), &cw.into());
        let _ = Reflect::set(&obj, &"ch".into(), &ch.into());
        let _ = Reflect::set(&obj, &"pixFmt".into(), &fmt.into());
        let _ = Reflect::set(&obj, &"pts".into(), &fpts.into());
        let _ = Reflect::set(&obj, &"interlaced".into(), &interlaced.into());
        let _ = Reflect::set(&obj, &"decodeMs".into(), &decode_ms.into());
        if let Some(npts) = self.newest_video_pts_sec {
            let _ = Reflect::set(&obj, &"newestVideoPtsSec".into(), &npts.into());
        }

        let xfer = Array::new();
        xfer.push(&y.buffer());
        xfer.push(&u.buffer());
        xfer.push(&v.buffer());
        let _ = self.scope.post_message_with_transfer(&obj, &xfer);
    }

    fn emit_audio_frame(&mut self) {
        let n = self.core.w_audio_samples();
        let ch = self.core.w_audio_channels();
        let rate = self.core.w_audio_rate();
        let total = (n * ch).max(0) as usize;
        self.pcm_scratch.resize(total, 0.0);
        let ptr_elems = (self.core.w_audio_data() as u32) / 4;
        let heap = self.core.heap_f32();
        let sub = heap.subarray(ptr_elems, ptr_elems + total as u32);
        sub.copy_to(&mut self.pcm_scratch[..]);

        let pcm = Float32Array::new_with_length(total as u32);
        pcm.copy_from(&self.pcm_scratch[..]);

        self.decoded_audio_frames += 1;
        if rate > 0 {
            self.need_audio -= (n as f64) / (rate as f64);
        }

        let obj = Object::new();
        let _ = Reflect::set(&obj, &"type".into(), &"audio".into());
        let _ = Reflect::set(&obj, &"pcm".into(), &pcm.buffer());
        let _ = Reflect::set(&obj, &"samples".into(), &n.into());
        let _ = Reflect::set(&obj, &"channels".into(), &ch.into());
        let _ = Reflect::set(&obj, &"rate".into(), &rate.into());
        let _ = Reflect::set(
            &obj,
            &"pts".into(),
            &self.pts_norm.denorm(self.core.w_audio_pts()).into(),
        );

        let xfer = Array::new();
        xfer.push(&pcm.buffer());
        let _ = self.scope.post_message_with_transfer(&obj, &xfer);
    }

    fn decode_one_video(&mut self, au: VideoAu) {
        if self.need_seq {
            if find_start_code(&au.data, 0xb3, 0).is_none() {
                return;
            }
            self.need_seq = false;
        }
        self.write_input(&au.data);
        let (npts, reset) = self.pts_norm.norm(au.pts);
        if reset {
            // Drop stale audio_q frames from the previous PTS epoch so audio_pts
            // cannot anchor ahead of the post-reset video PTS.
            while let Some(af) = self.audio_q.front() {
                if af.pts > au.pts + 450_000 || au.pts > af.pts + 450_000 {
                    self.audio_q.pop_front();
                } else {
                    break;
                }
            }
            let obj = Object::new();
            let _ = Reflect::set(&obj, &"type".into(), &"pts-reset".into());
            self.post_obj(&obj);
            if find_start_code(&au.data, 0xb3, 0).is_none() {
                self.need_seq = true;
                return;
            }
            self.need_seq = false;
        }
        let ndts = npts + ((au.dts as i64 - au.pts as i64) as i32);
        let perf = self.scope.performance();
        let t0 = perf.as_ref().map(|p| p.now()).unwrap_or(0.0);
        let r = self
            .core
            .w_send_video(self.in_ptr, au.data.len() as i32, npts, ndts);
        if r < 0 && r != -11 {
            self.post_msg("warn", &format!("video send {} at pts {}", r, au.pts));
        }
        while self.core.w_receive_video() == 1 {
            let t1 = perf.as_ref().map(|p| p.now()).unwrap_or(t0);
            self.emit_video_frame((t1 - t0).max(0.0));
        }
    }

    fn decode_one_audio(&mut self, af: AudioFrame) {
        if !self.audio_inited {
            self.audio_inited = true;
            let asc = af.audio_specific_config();
            let obj = Object::new();
            let _ = Reflect::set(&obj, &"type".into(), &"audio-meta".into());
            let _ = Reflect::set(&obj, &"rate".into(), &(af.rate as i32).into());
            let _ = Reflect::set(&obj, &"channels".into(), &(af.channels as i32).into());
            let _ = Reflect::set(&obj, &"profile".into(), &(af.profile as i32).into());
            let _ = Reflect::set(&obj, &"asc0".into(), &(asc[0] as i32).into());
            let _ = Reflect::set(&obj, &"asc1".into(), &(asc[1] as i32).into());
            self.post_obj(&obj);
        }

        let (napts, _) = self.pts_norm.norm(af.pts);
        if self.use_webcodecs_audio {
            let asc = af.audio_specific_config();
            let data_u8 = Uint8Array::new_with_length(af.data.len() as u32);
            data_u8.copy_from(&af.data);
            let asc_u8 = Uint8Array::new_with_length(2);
            asc_u8.copy_from(&asc);
            let fpts = self.pts_norm.denorm(napts);

            let obj = Object::new();
            let _ = Reflect::set(&obj, &"type".into(), &"audio-aac".into());
            let _ = Reflect::set(&obj, &"data".into(), &data_u8.buffer());
            let _ = Reflect::set(&obj, &"asc".into(), &asc_u8.buffer());
            let _ = Reflect::set(&obj, &"rate".into(), &(af.rate as i32).into());
            let _ = Reflect::set(&obj, &"channels".into(), &(af.channels as i32).into());
            let _ = Reflect::set(&obj, &"pts".into(), &fpts.into());

            let xfer = Array::new();
            xfer.push(&data_u8.buffer());
            xfer.push(&asc_u8.buffer());
            let _ = self.scope.post_message_with_transfer(&obj, &xfer);

            self.decoded_audio_frames += 1;
            if af.rate > 0 {
                self.need_audio -= 1024.0 / (af.rate as f64);
            }
            return;
        }

        if !self.core_audio_inited {
            let r = self
                .core
                .w_init_audio(af.profile as i32, af.rate as i32, af.channels as i32);
            if r != 0 {
                self.post_msg("error", &format!("audio init failed {}", r));
                return;
            }
            self.core_audio_inited = true;
        }
        self.write_input(&af.data);
        let r = self
            .core
            .w_send_audio(self.in_ptr, af.data.len() as i32, napts);
        if r < 0 && r != -11 {
            self.audio_send_errors += 1;
            if self.audio_send_errors == 1 || self.audio_send_errors % 200 == 0 {
                self.post_msg(
                    "warn",
                    &format!("audio send {} ({} so far)", r, self.audio_send_errors),
                );
            }
        }
        let mut got = 0;
        while self.core.w_receive_audio() == 1 {
            self.emit_audio_frame();
            got += 1;
        }
        if got == 0 {
            self.need_audio -= 1024.0 / (af.rate.max(1) as f64);
        }
    }

    fn handle_demux_events(&mut self, events: Vec<DemuxEvent>) {
        for ev in events {
            match ev {
                DemuxEvent::Streams(s) => {
                    let obj = Object::new();
                    let _ = Reflect::set(&obj, &"type".into(), &"streams".into());
                    let _ = Reflect::set(&obj, &"programNumber".into(), &(s.program_number as i32).into());
                    let _ = Reflect::set(&obj, &"videoPid".into(), &(s.video_pid as i32).into());
                    let _ = Reflect::set(&obj, &"audioPid".into(), &(s.audio_pid as i32).into());
                    self.post_obj(&obj);
                }
                DemuxEvent::VideoInfo(info) => {
                    self.video_fps = info.fps.max(1.0);
                    let obj = Object::new();
                    let _ = Reflect::set(&obj, &"type".into(), &"video-meta".into());
                    let _ = Reflect::set(&obj, &"width".into(), &(info.width as i32).into());
                    let _ = Reflect::set(&obj, &"height".into(), &(info.height as i32).into());
                    let _ = Reflect::set(&obj, &"fps".into(), &info.fps.into());
                    self.post_obj(&obj);
                }
                DemuxEvent::VideoAu(au) => {
                    if !self.prebuffer_done
                        && self.video_q.is_empty()
                        && self.need_seq
                        && find_start_code(&au.data, 0xb3, 0).is_none()
                    {
                        continue;
                    }
                    let (npts, reset) = self.demux_pts_norm.norm(au.pts);
                    let pts_sec = self.demux_pts_norm.denorm(npts) / 90000.0;
                    self.newest_video_pts_sec = Some(if reset {
                        pts_sec
                    } else {
                        self.newest_video_pts_sec.map_or(pts_sec, |p| p.max(pts_sec))
                    });
                    self.video_q_bytes += au.data.len();
                    self.video_q.push_back(au);
                }
                DemuxEvent::AudioFrame(af) => {
                    self.audio_q.push_back(af);
                }
            }
        }
        if !self.prebuffer_done {
            if let Some(v0) = self.video_q.front() {
                let target_pts = v0.pts;
                while let Some(af) = self.audio_q.front() {
                    if af.pts + 4500 < target_pts && target_pts.saturating_sub(af.pts) < 90_000 * 10 {
                        self.audio_q.pop_front();
                    } else {
                        break;
                    }
                }
            }
        }
        if self.mode == "live" {
            let p = buffer_preset(&self.buffer_mode);
            if self.buffer_mode == "small" || self.buffer_mode == "live-edge" {
                self.enforce_queue_cap(p.high_aus, p.high_bytes);
            } else {
                let high_aus = p.high_aus
                    .max((self.target_delay_sec * 35.0) as usize + 150);
                let high_bytes = p.high_bytes
                    .max(((self.target_delay_sec * 3.0) as usize) * 1024 * 1024);
                self.enforce_queue_cap(high_aus, high_bytes);
            }
        }
    }

    fn buffered_sec(&self) -> f64 {
        let v_sec = (self.video_q.len() as f64) / self.video_fps.max(1.0);
        if self.audio_q.is_empty() {
            return v_sec;
        }
        let a_sec: f64 = self
            .audio_q
            .iter()
            .map(|af| 1024.0 / (af.rate.max(1) as f64))
            .sum();
        v_sec.min(a_sec)
    }

    fn maybe_report_buffer(&mut self, force: bool) {
        let now = self
            .scope
            .performance()
            .map(|p| p.now())
            .unwrap_or(0.0);
        if !force && now - self.last_buf_report_ms < 100.0 {
            return;
        }
        self.last_buf_report_ms = now;
        let obj = Object::new();
        let _ = Reflect::set(&obj, &"type".into(), &"buffer".into());
        let _ = Reflect::set(&obj, &"bufferedSec".into(), &self.buffered_sec().into());
        let _ = Reflect::set(&obj, &"buffering".into(), &(!self.prebuffer_done).into());
        if let Some(npts) = self.newest_video_pts_sec {
            let _ = Reflect::set(&obj, &"newestVideoPtsSec".into(), &npts.into());
        }
        self.post_obj(&obj);
    }

    /// Queue-cap policy: when the input queue overflows, drop WHOLE GOPs at
    /// keyframe/PES boundaries (never mid-frame byte tearing), then resync.
    fn enforce_queue_cap(&mut self, max_aus: usize, max_bytes: usize) {
        if self.video_q.len() <= max_aus && self.video_q_bytes <= max_bytes {
            return;
        }
        // Find the newest keyframe so we jump cleanly to the latest GOP.
        let kf_idx = self.video_q.iter().rposition(|au| au.is_keyframe);
        let drop_count = match kf_idx {
            Some(idx) if idx > 0 => idx,
            _ => return,
        };
        let mut dropped_bytes = 0usize;
        for _ in 0..drop_count {
            if let Some(au) = self.video_q.pop_front() {
                dropped_bytes += au.data.len();
            }
        }
        self.video_q_bytes = self.video_q_bytes.saturating_sub(dropped_bytes);
        if let Some(front) = self.video_q.front() {
            let target_pts = front.pts;
            while let Some(af) = self.audio_q.front() {
                if af.pts < target_pts && target_pts.saturating_sub(af.pts) < 90_000 * 10 {
                    self.audio_q.pop_front();
                } else {
                    break;
                }
            }
        }
        self.need_seq = true;
        self.resync_count += 1;
        self.gop_drops += 1;

        let obj = Object::new();
        let _ = Reflect::set(&obj, &"type".into(), &"resync".into());
        let _ = Reflect::set(&obj, &"resyncs".into(), &(self.resync_count as f64).into());
        let _ = Reflect::set(&obj, &"gopDrops".into(), &(self.gop_drops as f64).into());
        self.post_obj(&obj);
    }

    fn trim_queues_to_target(&mut self, keep_sec: f64) {
        if keep_sec <= 0.0 || self.video_q.is_empty() {
            return;
        }
        let fps = self.video_fps.max(1.0);
        let min_keep_aus = (keep_sec * fps).ceil() as usize;
        if self.video_q.len() <= min_keep_aus {
            return;
        }
        let max_drop = self.video_q.len() - min_keep_aus;
        if let Some(idx) = self
            .video_q
            .iter()
            .take(max_drop + 1)
            .rposition(|au| au.is_keyframe && find_start_code(&au.data, 0xb3, 0).is_some())
        {
            if idx > 0 {
                for _ in 0..idx {
                    if let Some(au) = self.video_q.pop_front() {
                        self.video_q_bytes = self.video_q_bytes.saturating_sub(au.data.len());
                    }
                }
                if let Some(front) = self.video_q.front() {
                    let target_pts = front.pts;
                    while let Some(af) = self.audio_q.front() {
                        if af.pts < target_pts && target_pts.saturating_sub(af.pts) < 90_000 * 10
                        {
                            self.audio_q.pop_front();
                        } else {
                            break;
                        }
                    }
                }
            }
        }
    }

    fn drain_demuxed(&mut self) {
        if self.paused {
            return;
        }
        if !self.prebuffer_done {
            let p = buffer_preset(&self.buffer_mode);
            let start_sec = if self.mode == "live" {
                self.target_delay_sec
            } else {
                p.start_sec
            };
            let ready = self.eof
                || (start_sec <= 0.0 && !self.video_q.is_empty())
                || (self.buffered_sec() >= start_sec
                    && !self.video_q.is_empty()
                    && !self.audio_q.is_empty());
            if ready {
                if self.mode == "live" && start_sec > 0.0 && self.buffered_sec() > start_sec + 1.5 {
                    self.trim_queues_to_target(start_sec);
                }
                self.prebuffer_done = true;
                self.maybe_report_buffer(true);
            } else {
                self.maybe_report_buffer(false);
                return;
            }
        }
        // Always prioritize audio so the master audio clock never starves.
        while self.need_audio > 0.0 {
            let Some(af) = self.audio_q.pop_front() else {
                break;
            };
            self.decode_one_audio(af);
        }
        while self.need_video > 0 {
            let Some(au) = self.video_q.pop_front() else {
                break;
            };
            self.video_q_bytes = self.video_q_bytes.saturating_sub(au.data.len());
            self.decode_one_video(au);
        }
        self.maybe_report_buffer(false);
    }

    fn finish_eof(&mut self) {
        let mut events = Vec::new();
        self.demux.flush(&mut events);
        self.handle_demux_events(events);
        while let Some(af) = self.audio_q.pop_front() {
            self.decode_one_audio(af);
        }
        while let Some(au) = self.video_q.pop_front() {
            self.video_q_bytes = self.video_q_bytes.saturating_sub(au.data.len());
            self.decode_one_video(au);
        }
        self.core.w_drain_video();
        while self.core.w_receive_video() == 1 {
            self.emit_video_frame(0.0);
        }
        self.core.w_drain_audio();
        while self.core.w_receive_audio() == 1 {
            self.emit_audio_frame();
        }
        self.eof = true;
        let obj = Object::new();
        let _ = Reflect::set(&obj, &"type".into(), &"eof".into());
        let _ = Reflect::set(&obj, &"decodedFrames".into(), &(self.decoded_frames as f64).into());
        let _ = Reflect::set(
            &obj,
            &"avgDecodeMs".into(),
            &(if self.decoded_frames > 0 {
                self.total_decode_ms / (self.decoded_frames as f64)
            } else {
                0.0
            })
            .into(),
        );
        self.post_obj(&obj);
    }
}

async fn run_stream_loop(st: Rc<RefCell<WorkerState>>) {
    let mut backoff_ms: i32 = 1000;
    loop {
        if st.borrow().stopped {
            return;
        }
        let (mode, url, scope) = {
            let s = st.borrow();
            (s.mode.clone(), s.url.clone(), s.scope.clone())
        };

        let opts = RequestInit::new();
        opts.set_cache(RequestCache::NoStore);
        let resp_val = match JsFuture::from(scope.fetch_with_str_and_init(&url, &opts)).await {
            Ok(v) => v,
            Err(e) => {
                st.borrow()
                    .post_msg("warn", &format!("fetch error: {:?}", e));
                if mode == "file" {
                    st.borrow().post_msg("error", "file fetch failed");
                    return;
                }
                if st.borrow().stopped {
                    return;
                }
                st.borrow()
                    .post_msg("reconnecting", "fetch failed, reconnecting");
                sleep_ms(backoff_ms).await;
                backoff_ms = (backoff_ms * 2).min(5000);
                continue;
            }
        };
        let resp: Response = resp_val.unchecked_into();
        if !resp.ok() {
            let status = resp.status();
            st.borrow()
                .post_msg("warn", &format!("HTTP {} for {}", status, url));
            if mode == "file" {
                st.borrow()
                    .post_msg("error", &format!("HTTP {} for {}", status, url));
                return;
            }
            if st.borrow().stopped {
                return;
            }
            st.borrow()
                .post_msg("reconnecting", &format!("HTTP {}, reconnecting", status));
            sleep_ms(backoff_ms).await;
            backoff_ms = (backoff_ms * 2).min(5000);
            continue;
        }
        let Some(body) = resp.body() else {
            if mode == "file" {
                st.borrow().post_msg("error", "response has no body");
                return;
            }
            if st.borrow().stopped {
                return;
            }
            st.borrow()
                .post_msg("reconnecting", "response has no body, reconnecting");
            sleep_ms(backoff_ms).await;
            backoff_ms = (backoff_ms * 2).min(5000);
            continue;
        };
        let reader: ReadableStreamDefaultReader = body.get_reader().unchecked_into();
        let mut got_bytes = false;

        loop {
            if st.borrow().stopped {
                let _ = reader.cancel();
                return;
            }
            // In file mode, backpressure the reader when enough frames are queued.
            loop {
                let wait = {
                    let mut s = st.borrow_mut();
                    s.drain_demuxed();
                    if s.mode != "file" {
                        false
                    } else {
                        let p = buffer_preset(&s.buffer_mode);
                        s.buffered_sec() >= p.target_sec
                            && s.need_video <= 0
                            && s.need_audio <= 0.0
                    }
                };
                if !wait {
                    break;
                }
                sleep_ms(8).await;
            }

            let read_prom = reader.read();
            let read_res = if mode == "live" {
                let timeout_prom = sleep_ms_tag(LIVE_STALL_TIMEOUT_MS, "timeout");
                let arr = Array::new();
                arr.push(&read_prom);
                arr.push(&timeout_prom);
                JsFuture::from(js_sys::Promise::race(&arr)).await
            } else {
                JsFuture::from(read_prom).await
            };
            if st.borrow().stopped {
                let _ = reader.cancel();
                return;
            }
            let read_res = match read_res {
                Ok(v) => {
                    if v.as_string().as_deref() == Some("timeout") {
                        let _ = reader.cancel();
                        st.borrow().post_msg("warn", "stream stalled (>3s no bytes), reconnecting");
                        break;
                    }
                    v
                }
                Err(e) => {
                    st.borrow().post_msg("warn", &format!("stream read err: {:?}", e));
                    break;
                }
            };
            let done = Reflect::get(&read_res, &"done".into())
                .ok()
                .and_then(|v| v.as_bool())
                .unwrap_or(false);
            if done {
                if mode == "file" {
                    st.borrow_mut().finish_eof();
                    return;
                }
                break;
            }
            let val = Reflect::get(&read_res, &"value".into()).unwrap_or(JsValue::UNDEFINED);
            if val.is_undefined() || val.is_null() {
                continue;
            }
            let chunk: Uint8Array = val.unchecked_into();
            if chunk.length() == 0 {
                continue;
            }
            got_bytes = true;
            backoff_ms = 1000;
            let mut buf = vec![0u8; chunk.length() as usize];
            chunk.copy_to(&mut buf[..]);

            {
                let mut s = st.borrow_mut();
                if s.paused {
                    continue;
                }
                let mut events = Vec::new();
                s.demux.push(&buf, &mut events);
                s.handle_demux_events(events);
                s.drain_demuxed();
            }
        }

        if mode == "file" || st.borrow().stopped {
            return;
        }
        // [F1] If a cross-mux tune is in flight, wait until complete_cross_mux_switch
        // clears `paused` before resetting the decoder and reconnecting /stream.ts once.
        while st.borrow().paused && !st.borrow().stopped {
            sleep_ms(50).await;
            backoff_ms = 1000;
        }
        if st.borrow().stopped {
            return;
        }
        {
            let mut s = st.borrow_mut();
            s.core.w_close();
            if s.core.w_init_video_ex(2, s.lowres) != 0 {
                s.post_msg("error", "video decoder re-init failed");
                return;
            }
            let tp = s.target_program;
            s.demux = TsDemuxer::new();
            s.demux.set_target_program(tp);
            s.pts_norm = PtsNorm::new();
            s.demux_pts_norm = PtsNorm::new();
            s.video_q.clear();
            s.video_q_bytes = 0;
            s.audio_q.clear();
            s.audio_inited = false;
            s.core_audio_inited = false;
            s.newest_video_pts_sec = None;
            s.need_seq = true;
            s.need_video = 10;
            s.need_audio = 1.5;
            s.prebuffer_done = s.buffer_mode == "live-edge";
            s.resync_count += 1;
            let obj = Object::new();
            let _ = Reflect::set(&obj, &"type".into(), &"resync".into());
            let _ = Reflect::set(&obj, &"resyncs".into(), &(s.resync_count as f64).into());
            let _ = Reflect::set(&obj, &"gopDrops".into(), &(s.gop_drops as f64).into());
            s.post_obj(&obj);
            s.post_msg("reconnecting", "stream disconnected, reconnecting");
        }
        let wait_ms = if got_bytes { 1000 } else { backoff_ms };
        sleep_ms(wait_ms).await;
        if got_bytes {
            backoff_ms = 2000;
        } else {
            backoff_ms = (backoff_ms * 2).min(5000);
        }
    }
}

fn sleep_ms_tag(ms: i32, tag: &'static str) -> js_sys::Promise {
    js_sys::Promise::new(&mut |resolve, _| {
        let global = js_sys::global();
        let scope: DedicatedWorkerGlobalScope = global.unchecked_into();
        let val = JsValue::from_str(tag);
        let cb = Closure::once_into_js(move || {
            let _ = resolve.call1(&JsValue::NULL, &val);
        });
        let _ = scope.set_timeout_with_callback_and_timeout_and_arguments_0(
            cb.as_ref().unchecked_ref(),
            ms,
        );
    })
}

async fn sleep_ms(ms: i32) {
    let promise = js_sys::Promise::new(&mut |resolve, _| {
        let global = js_sys::global();
        let scope: DedicatedWorkerGlobalScope = global.unchecked_into();
        let _ = scope.set_timeout_with_callback_and_timeout_and_arguments_0(&resolve, ms);
    });
    let _ = JsFuture::from(promise).await;
}

#[wasm_bindgen]
pub fn worker_main(core: Mpeg2Core) {
    let scope: DedicatedWorkerGlobalScope = js_sys::global().unchecked_into();
    let st = Rc::new(RefCell::new(WorkerState::new(core, scope.clone())));

    let st_cb = st.clone();
    let onmessage = Closure::wrap(Box::new(move |ev: MessageEvent| {
        let data = ev.data();
        let typ = Reflect::get(&data, &"type".into())
            .ok()
            .and_then(|v| v.as_string())
            .unwrap_or_default();
        match typ.as_str() {
            "start" => {
                let mut s = st_cb.borrow_mut();
                if s.started {
                    return;
                }
                s.started = true;
                s.mode = Reflect::get(&data, &"mode".into())
                    .ok()
                    .and_then(|v| v.as_string())
                    .unwrap_or_else(|| "live".to_string());
                s.buffer_mode = Reflect::get(&data, &"bufferMode".into())
                    .ok()
                    .and_then(|v| v.as_string())
                    .unwrap_or_else(|| "big".to_string());
                let p = buffer_preset(&s.buffer_mode);
                s.target_delay_sec = if s.buffer_mode == "live-edge" {
                    0.0
                } else {
                    Reflect::get(&data, &"targetDelaySec".into())
                        .ok()
                        .and_then(|v| v.as_f64())
                        .filter(|v| v.is_finite())
                        .unwrap_or(if s.buffer_mode == "big" {
                            DEFAULT_LIVE_DELAY_SEC
                        } else {
                            p.target_sec
                        })
                        .clamp(0.0, 15.0)
                };
                s.prebuffer_done = s.buffer_mode == "live-edge";
                s.url = Reflect::get(&data, &"url".into())
                    .ok()
                    .and_then(|v| v.as_string())
                    .unwrap_or_else(|| "stream.ts?trim=1".to_string());
                s.need_video = Reflect::get(&data, &"video".into())
                    .ok()
                    .and_then(|v| v.as_f64())
                    .unwrap_or(8.0) as i32;
                s.need_audio = Reflect::get(&data, &"audio".into())
                    .ok()
                    .and_then(|v| v.as_f64())
                    .unwrap_or(1.5);
                s.use_webcodecs_audio = Reflect::get(&data, &"useWebCodecsAudio".into())
                    .ok()
                    .and_then(|v| v.as_bool())
                    .unwrap_or(false);
                let res_mode = Reflect::get(&data, &"resMode".into())
                    .ok()
                    .and_then(|v| v.as_string())
                    .unwrap_or_else(|| "hd".to_string());
                let lowres = if res_mode == "half" { 1 } else { 0 };
                s.lowres = lowres;
                s.stopped = false;
                let tp = Reflect::get(&data, &"serviceId".into())
                    .ok()
                    .and_then(|v| v.as_f64())
                    .filter(|&v| v > 0.0 && v <= u16::MAX as f64)
                    .map(|v| v as u16);
                s.target_program = tp;
                s.demux.set_target_program(tp);
                if s.core.w_init_video_ex(2, lowres) != 0 {
                    s.post_msg("error", "video decoder init failed");
                    return;
                }
                drop(s);
                spawn_local(run_stream_loop(st_cb.clone()));
            }
            "demand" => {
                let mut s = st_cb.borrow_mut();
                if let Some(v) = Reflect::get(&data, &"video".into()).ok().and_then(|v| v.as_f64()) {
                    s.need_video = (s.need_video + v as i32).min(24);
                }
                if let Some(a) = Reflect::get(&data, &"audio".into()).ok().and_then(|v| v.as_f64()) {
                    s.need_audio = (s.need_audio + a).min(2.0);
                }
                s.drain_demuxed();
            }
            "audio-fallback" => {
                let mut s = st_cb.borrow_mut();
                s.use_webcodecs_audio = false;
            }
            "pause" => {
                let mut s = st_cb.borrow_mut();
                s.paused = true;
            }
            "resume" => {
                let mut s = st_cb.borrow_mut();
                s.paused = false;
                s.demux.reset_for_resync();
                s.video_q.clear();
                s.video_q_bytes = 0;
                s.audio_q.clear();
                s.need_seq = true;
            }
            "set-service" => {
                let mut s = st_cb.borrow_mut();
                let next = Reflect::get(&data, &"serviceId".into())
                    .ok()
                    .and_then(|v| v.as_f64())
                    .filter(|&v| v > 0.0 && v <= u16::MAX as f64)
                    .map(|v| v as u16);
                if next != s.target_program {
                    s.target_program = next;
                    s.core.w_close();
                    if s.core.w_init_video_ex(2, s.lowres) != 0 {
                        s.post_msg("error", "video decoder re-init failed");
                        return;
                    }
                    s.demux = TsDemuxer::new();
                    s.demux.set_target_program(next);
                    s.pts_norm = PtsNorm::new();
                    s.demux_pts_norm = PtsNorm::new();
                    s.video_q.clear();
                    s.video_q_bytes = 0;
                    s.audio_q.clear();
                    s.audio_inited = false;
                    s.core_audio_inited = false;
                    s.newest_video_pts_sec = None;
                    s.need_seq = true;
                    s.need_video = 10;
                    s.need_audio = 1.5;
                    s.prebuffer_done = s.buffer_mode == "live-edge";
                    s.post_msg("reconnecting", "switching service");
                }
            }
            "recover" => {
                let mut s = st_cb.borrow_mut();
                if s.stopped {
                    return;
                }
                if let Some(res_mode) = Reflect::get(&data, &"resMode".into())
                    .ok()
                    .and_then(|v| v.as_string())
                {
                    s.lowres = if res_mode == "half" { 1 } else { 0 };
                }
                s.core.w_close();
                if s.core.w_init_video_ex(2, s.lowres) != 0 {
                    s.post_msg("error", "video decoder re-init failed");
                    return;
                }
                // Unconditionally re-align to the newest 0xb3 sequence-header keyframe
                // regardless of buffered_sec; if none is queued, clear queues and reset
                // the demuxer so decode resumes on the very next GOP start.
                let seq_idx = s.video_q.iter().rposition(|au| {
                    au.is_keyframe && find_start_code(&au.data, 0xb3, 0).is_some()
                });
                if let Some(idx) = seq_idx {
                    for _ in 0..idx {
                        if let Some(au) = s.video_q.pop_front() {
                            s.video_q_bytes = s.video_q_bytes.saturating_sub(au.data.len());
                        }
                    }
                    if let Some(front) = s.video_q.front() {
                        let target_pts = front.pts;
                        while let Some(af) = s.audio_q.front() {
                            if af.pts < target_pts && target_pts.saturating_sub(af.pts) < 90_000 * 10
                            {
                                s.audio_q.pop_front();
                            } else {
                                break;
                            }
                        }
                    }
                } else {
                    s.video_q.clear();
                    s.video_q_bytes = 0;
                    s.audio_q.clear();
                    s.demux.reset_for_resync();
                }
                s.pts_norm = PtsNorm::new();
                s.demux_pts_norm = PtsNorm::new();
                s.audio_inited = false;
                s.core_audio_inited = false;
                s.newest_video_pts_sec = None;
                s.need_seq = true;
                s.need_video = 12;
                s.need_audio = 1.5;
                s.prebuffer_done = true;
                s.resync_count += 1;
                let obj = Object::new();
                let _ = Reflect::set(&obj, &"type".into(), &"resync".into());
                let _ = Reflect::set(&obj, &"resyncs".into(), &(s.resync_count as f64).into());
                let _ = Reflect::set(&obj, &"gopDrops".into(), &(s.gop_drops as f64).into());
                s.post_obj(&obj);
                s.post_msg("reconnecting", "recovering stalled decoder");
                if s.demux.program_number > 0 {
                    let sobj = Object::new();
                    let _ = Reflect::set(&sobj, &"type".into(), &"streams".into());
                    let _ = Reflect::set(
                        &sobj,
                        &"programNumber".into(),
                        &(s.demux.program_number as i32).into(),
                    );
                    let _ = Reflect::set(
                        &sobj,
                        &"videoPid".into(),
                        &(s.demux.video_pid.unwrap_or(0) as i32).into(),
                    );
                    let _ = Reflect::set(
                        &sobj,
                        &"audioPid".into(),
                        &(s.demux.audio_pid.unwrap_or(0) as i32).into(),
                    );
                    s.post_obj(&sobj);
                }
                s.drain_demuxed();
            }
            "stop" => {
                let mut s = st_cb.borrow_mut();
                s.stopped = true;
            }
            "prepare-tune" => {
                let mut s = st_cb.borrow_mut();
                let next = Reflect::get(&data, &"serviceId".into())
                    .ok()
                    .and_then(|v| v.as_f64())
                    .filter(|&v| v > 0.0 && v <= u16::MAX as f64)
                    .map(|v| v as u16);
                s.target_program = next;
                s.paused = true;
                s.video_q.clear();
                s.video_q_bytes = 0;
                s.audio_q.clear();
                s.post_msg("reconnecting", "tuning mux");
            }
            "resume-tune" => {
                let mut s = st_cb.borrow_mut();
                let next = Reflect::get(&data, &"serviceId".into())
                    .ok()
                    .and_then(|v| v.as_f64())
                    .filter(|&v| v > 0.0 && v <= u16::MAX as f64)
                    .map(|v| v as u16);
                s.target_program = next;
                s.paused = false;
                s.core.w_close();
                if s.core.w_init_video_ex(2, s.lowres) != 0 {
                    s.post_msg("error", "video decoder re-init failed");
                    return;
                }
                s.demux = TsDemuxer::new();
                s.demux.set_target_program(next);
                s.pts_norm = PtsNorm::new();
                s.demux_pts_norm = PtsNorm::new();
                s.video_q.clear();
                s.video_q_bytes = 0;
                s.audio_q.clear();
                s.audio_inited = false;
                s.core_audio_inited = false;
                s.newest_video_pts_sec = None;
                s.need_seq = true;
                s.need_video = 10;
                s.need_audio = 1.5;
                s.prebuffer_done = s.buffer_mode == "live-edge";
            }
            "set-buffer" => {
                let mut s = st_cb.borrow_mut();
                let prev_target = s.target_delay_sec;
                if let Some(bm) = Reflect::get(&data, &"bufferMode".into())
                    .ok()
                    .and_then(|v| v.as_string())
                {
                    s.buffer_mode = bm;
                }
                if let Some(td) = Reflect::get(&data, &"targetDelaySec".into())
                    .ok()
                    .and_then(|v| v.as_f64())
                    .filter(|v| v.is_finite())
                {
                    s.target_delay_sec = td.clamp(0.0, 15.0);
                }
                let next_target = s.target_delay_sec;
                match plan_buffer_transition(prev_target, next_target, &s.buffer_mode) {
                    BufferTransition::Grow | BufferTransition::Shrink => {
                        // [F2] On shrink, trim any excess GOPs/audio above next_target first;
                        // on both grow and shrink, re-arm prebuffer so delaySec converges
                        // cleanly to target_delay_sec without dropping to IDLE.
                        if s.buffered_sec() > next_target + 0.3 {
                            s.trim_queues_to_target(next_target);
                        }
                        s.prebuffer_done = s.buffer_mode == "live-edge" || next_target <= 0.0;
                        s.maybe_report_buffer(false);
                        let msg = Object::new();
                        let _ = Reflect::set(&msg, &"type".into(), &"buffer-rebuffer".into());
                        let _ = Reflect::set(&msg, &"bufferMode".into(), &s.buffer_mode.as_str().into());
                        let _ = Reflect::set(&msg, &"targetDelaySec".into(), &next_target.into());
                        s.post_obj(&msg);
                    }
                    BufferTransition::Unchanged => {}
                }
                s.drain_demuxed();
            }
            _ => {}
        }
    }) as Box<dyn FnMut(MessageEvent)>);

    scope.set_onmessage(Some(onmessage.as_ref().unchecked_ref()));
    onmessage.forget();

    let obj = Object::new();
    let _ = Reflect::set(&obj, &"type".into(), &"ready".into());
    st.borrow().post_obj(&obj);
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum BufferTransition {
    Grow,
    Shrink,
    Unchanged,
}

fn plan_buffer_transition(prev_target_sec: f64, next_target_sec: f64, next_mode: &str) -> BufferTransition {
    if next_mode == "live-edge" || next_target_sec + 0.05 < prev_target_sec {
        BufferTransition::Shrink
    } else if next_target_sec > prev_target_sec + 0.05 {
        BufferTransition::Grow
    } else {
        BufferTransition::Unchanged
    }
}

#[cfg(test)]
mod tests {
    use super::{plan_buffer_transition, BufferTransition};

    #[test]
    fn buffer_transition_plans_grow_shrink_and_unchanged() {
        assert_eq!(plan_buffer_transition(1.2, 2.5, "medium"), BufferTransition::Grow);
        assert_eq!(plan_buffer_transition(2.5, 5.0, "big"), BufferTransition::Grow);
        assert_eq!(plan_buffer_transition(5.0, 2.5, "medium"), BufferTransition::Shrink);
        assert_eq!(plan_buffer_transition(5.0, 1.2, "small"), BufferTransition::Shrink);
        assert_eq!(plan_buffer_transition(2.5, 2.5, "medium"), BufferTransition::Unchanged);
    }
}
