use std::cell::RefCell;
use std::collections::VecDeque;
use std::rc::Rc;

use js_sys::{Float32Array, Object, Reflect, Uint8Array};
use serde::Deserialize;
use wasm_bindgen::prelude::*;
use wasm_bindgen::JsCast;
use wasm_bindgen_futures::{spawn_local, JsFuture};
use web_sys::{
    AudioContext, Document, Element, GainNode, HtmlButtonElement, HtmlCanvasElement,
    MessageEvent, RequestCache, RequestInit, Response, UrlSearchParams, WebGlBuffer,
    WebGlProgram, WebGlRenderingContext as GL, WebGlShader, WebGlTexture, Window, Worker,
};

#[wasm_bindgen]
extern "C" {
    type AudioDecoder;
    type EncodedAudioChunk;
    type AudioData;

    #[wasm_bindgen(constructor, catch)]
    fn new(init: &JsValue) -> Result<AudioDecoder, JsValue>;

    #[wasm_bindgen(method, catch)]
    fn configure(this: &AudioDecoder, config: &JsValue) -> Result<(), JsValue>;

    #[wasm_bindgen(method, catch)]
    fn decode(this: &AudioDecoder, chunk: &EncodedAudioChunk) -> Result<(), JsValue>;

    #[wasm_bindgen(method)]
    fn close(this: &AudioDecoder);

    #[wasm_bindgen(method, getter)]
    fn state(this: &AudioDecoder) -> String;

    #[wasm_bindgen(constructor, catch)]
    fn new(init: &JsValue) -> Result<EncodedAudioChunk, JsValue>;

    #[wasm_bindgen(method, getter, js_name = numberOfFrames)]
    fn number_of_frames(this: &AudioData) -> u32;

    #[wasm_bindgen(method, getter, js_name = numberOfChannels)]
    fn number_of_channels(this: &AudioData) -> u32;

    #[wasm_bindgen(method, getter, js_name = sampleRate)]
    fn sample_rate(this: &AudioData) -> u32;

    #[wasm_bindgen(method, getter)]
    fn timestamp(this: &AudioData) -> f64;

    #[wasm_bindgen(method, catch, js_name = copyTo)]
    fn copy_to(this: &AudioData, dest: &Float32Array, opts: &JsValue) -> Result<(), JsValue>;

    #[wasm_bindgen(method)]
    fn close(this: &AudioData);

    type SrWebGpuRenderer;

    #[wasm_bindgen(method, getter)]
    fn active(this: &SrWebGpuRenderer) -> bool;

    #[wasm_bindgen(method)]
    fn draw(
        this: &SrWebGpuRenderer,
        w: i32,
        h: i32,
        cw: i32,
        ch: i32,
        y: &[u8],
        u: &[u8],
        v: &[u8],
        max_out_w: i32,
        max_out_h: i32,
    );
}

fn get_sr_renderer(window: &Window) -> Option<SrWebGpuRenderer> {
    let val = Reflect::get(window, &"__srWebGpu".into()).ok()?;
    if val.is_null() || val.is_undefined() {
        return None;
    }
    let sr: SrWebGpuRenderer = val.unchecked_into();
    if sr.active() {
        Some(sr)
    } else {
        None
    }
}

fn webcodecs_audio_available(window: &Window) -> bool {
    let ad = Reflect::get(window, &"AudioDecoder".into())
        .ok()
        .map(|v| v.is_function())
        .unwrap_or(false);
    let eac = Reflect::get(window, &"EncodedAudioChunk".into())
        .ok()
        .map(|v| v.is_function())
        .unwrap_or(false);
    ad && eac
}

struct FrameData {
    y: Vec<u8>,
    u: Vec<u8>,
    v: Vec<u8>,
    w: i32,
    h: i32,
    cw: i32,
    ch: i32,
    pts_sec: f64,
    decode_ms: f64,
}

struct AudioMsg {
    pcm: Vec<f32>,
    samples: u32,
    channels: u32,
    rate: u32,
    pts_sec: f64,
}

#[derive(Deserialize)]
struct LiveService {
    service_id: Option<u32>,
    service_name: Option<String>,
    now_title: Option<String>,
    title: Option<String>,
    active: Option<bool>,
}

#[derive(Deserialize)]
struct LiveResp {
    services: Option<Vec<LiveService>>,
    service_name: Option<String>,
    now_title: Option<String>,
    title: Option<String>,
}

struct GlRenderer {
    gl: GL,
    tex_y: Option<WebGlTexture>,
    tex_u: Option<WebGlTexture>,
    tex_v: Option<WebGlTexture>,
    tex_w: i32,
    tex_h: i32,
    tex_cw: i32,
    tex_ch: i32,
    view_w: i32,
    view_h: i32,
}

impl GlRenderer {
    fn new(canvas: &HtmlCanvasElement) -> Result<Self, JsValue> {
        let opts = Object::new();
        let _ = Reflect::set(&opts, &"alpha".into(), &false.into());
        let _ = Reflect::set(&opts, &"antialias".into(), &false.into());
        let _ = Reflect::set(&opts, &"preserveDrawingBuffer".into(), &false.into());
        let _ = Reflect::set(&opts, &"depth".into(), &false.into());
        let _ = Reflect::set(&opts, &"stencil".into(), &false.into());

        let ctx = canvas
            .get_context_with_context_options("webgl", &opts)?
            .ok_or_else(|| JsValue::from_str("WebGL unavailable"))?;
        let gl: GL = ctx.unchecked_into();

        let vs_src = r#"
            attribute vec2 aPos;
            varying vec2 vT;
            void main() {
                vT = vec2((aPos.x + 1.0) * 0.5, (1.0 - aPos.y) * 0.5);
                gl_Position = vec4(aPos, 0.0, 1.0);
            }
        "#;
        let fs_src = r#"
            precision mediump float;
            varying vec2 vT;
            uniform sampler2D uY, uU, uV;
            void main() {
                float y = texture2D(uY, vT).r;
                float u = texture2D(uU, vT).r - 0.5;
                float v = texture2D(uV, vT).r - 0.5;
                y = (y - 16.0 / 255.0) * 1.164383;
                float r = y + 1.792741 * v;
                float g = y - 0.213249 * u - 0.532909 * v;
                float b = y + 2.112402 * u;
                gl_FragColor = vec4(clamp(vec3(r, g, b), 0.0, 1.0), 1.0);
            }
        "#;

        let vs = compile_shader(&gl, GL::VERTEX_SHADER, vs_src)?;
        let fs = compile_shader(&gl, GL::FRAGMENT_SHADER, fs_src)?;
        let prog: WebGlProgram = gl.create_program().ok_or("create_program")?;
        gl.attach_shader(&prog, &vs);
        gl.attach_shader(&prog, &fs);
        gl.link_program(&prog);
        if !gl
            .get_program_parameter(&prog, GL::LINK_STATUS)
            .as_bool()
            .unwrap_or(false)
        {
            return Err(JsValue::from_str("WebGL link failed"));
        }
        gl.use_program(Some(&prog));

        let buf: WebGlBuffer = gl.create_buffer().ok_or("create_buffer")?;
        gl.bind_buffer(GL::ARRAY_BUFFER, Some(&buf));
        let verts: [f32; 8] = [-1.0, -1.0, 1.0, -1.0, -1.0, 1.0, 1.0, 1.0];
        unsafe {
            let view = Float32Array::view(&verts);
            gl.buffer_data_with_array_buffer_view(GL::ARRAY_BUFFER, &view, GL::STATIC_DRAW);
        }
        let loc = gl.get_attrib_location(&prog, "aPos") as u32;
        gl.enable_vertex_attrib_array(loc);
        gl.vertex_attrib_pointer_with_i32(loc, 2, GL::FLOAT, false, 0, 0);
        gl.pixel_storei(GL::UNPACK_ALIGNMENT, 1);

        gl.uniform1i(gl.get_uniform_location(&prog, "uY").as_ref(), 0);
        gl.uniform1i(gl.get_uniform_location(&prog, "uU").as_ref(), 1);
        gl.uniform1i(gl.get_uniform_location(&prog, "uV").as_ref(), 2);

        Ok(Self {
            gl,
            tex_y: None,
            tex_u: None,
            tex_v: None,
            tex_w: 0,
            tex_h: 0,
            tex_cw: 0,
            tex_ch: 0,
            view_w: 0,
            view_h: 0,
        })
    }

    fn new_tex(&self) -> Option<WebGlTexture> {
        let t = self.gl.create_texture()?;
        self.gl.bind_texture(GL::TEXTURE_2D, Some(&t));
        self.gl
            .tex_parameteri(GL::TEXTURE_2D, GL::TEXTURE_MIN_FILTER, GL::LINEAR as i32);
        self.gl
            .tex_parameteri(GL::TEXTURE_2D, GL::TEXTURE_MAG_FILTER, GL::LINEAR as i32);
        self.gl
            .tex_parameteri(GL::TEXTURE_2D, GL::TEXTURE_WRAP_S, GL::CLAMP_TO_EDGE as i32);
        self.gl
            .tex_parameteri(GL::TEXTURE_2D, GL::TEXTURE_WRAP_T, GL::CLAMP_TO_EDGE as i32);
        Some(t)
    }

    fn alloc_textures(&mut self, w: i32, h: i32, cw: i32, ch: i32) {
        if let Some(t) = self.tex_y.take() {
            self.gl.delete_texture(Some(&t));
        }
        if let Some(t) = self.tex_u.take() {
            self.gl.delete_texture(Some(&t));
        }
        if let Some(t) = self.tex_v.take() {
            self.gl.delete_texture(Some(&t));
        }
        self.tex_y = self.new_tex();
        self.tex_u = self.new_tex();
        self.tex_v = self.new_tex();
        self.tex_w = w;
        self.tex_h = h;
        self.tex_cw = cw;
        self.tex_ch = ch;

        self.gl.bind_texture(GL::TEXTURE_2D, self.tex_y.as_ref());
        let _ = self.gl.tex_image_2d_with_i32_and_i32_and_i32_and_format_and_type_and_opt_u8_array(
            GL::TEXTURE_2D,
            0,
            GL::LUMINANCE as i32,
            w,
            h,
            0,
            GL::LUMINANCE,
            GL::UNSIGNED_BYTE,
            None,
        );
        self.gl.bind_texture(GL::TEXTURE_2D, self.tex_u.as_ref());
        let _ = self.gl.tex_image_2d_with_i32_and_i32_and_i32_and_format_and_type_and_opt_u8_array(
            GL::TEXTURE_2D,
            0,
            GL::LUMINANCE as i32,
            cw,
            ch,
            0,
            GL::LUMINANCE,
            GL::UNSIGNED_BYTE,
            None,
        );
        self.gl.bind_texture(GL::TEXTURE_2D, self.tex_v.as_ref());
        let _ = self.gl.tex_image_2d_with_i32_and_i32_and_i32_and_format_and_type_and_opt_u8_array(
            GL::TEXTURE_2D,
            0,
            GL::LUMINANCE as i32,
            cw,
            ch,
            0,
            GL::LUMINANCE,
            GL::UNSIGNED_BYTE,
            None,
        );
    }

    fn draw(&mut self, canvas: &HtmlCanvasElement, f: &FrameData, max_out: Option<(i32, i32)>) {
        if self.tex_y.is_none() || f.w != self.tex_w || f.h != self.tex_h {
            self.alloc_textures(f.w, f.h, f.cw, f.ch);
        }
        let (out_w, out_h) = match max_out {
            Some((mw, mh)) => (f.w.min(mw), f.h.min(mh)),
            None => (f.w, f.h),
        };
        if out_w != self.view_w
            || out_h != self.view_h
            || canvas.width() != out_w as u32
            || canvas.height() != out_h as u32
        {
            canvas.set_width(out_w as u32);
            canvas.set_height(out_h as u32);
            self.gl.viewport(0, 0, out_w, out_h);
            self.view_w = out_w;
            self.view_h = out_h;
        }
        self.gl.active_texture(GL::TEXTURE0);
        self.gl.bind_texture(GL::TEXTURE_2D, self.tex_y.as_ref());
        let _ = self.gl.tex_sub_image_2d_with_i32_and_i32_and_u32_and_type_and_opt_u8_array(
            GL::TEXTURE_2D,
            0,
            0,
            0,
            f.w,
            f.h,
            GL::LUMINANCE,
            GL::UNSIGNED_BYTE,
            Some(&f.y),
        );
        self.gl.active_texture(GL::TEXTURE1);
        self.gl.bind_texture(GL::TEXTURE_2D, self.tex_u.as_ref());
        let _ = self.gl.tex_sub_image_2d_with_i32_and_i32_and_u32_and_type_and_opt_u8_array(
            GL::TEXTURE_2D,
            0,
            0,
            0,
            f.cw,
            f.ch,
            GL::LUMINANCE,
            GL::UNSIGNED_BYTE,
            Some(&f.u),
        );
        self.gl.active_texture(GL::TEXTURE2);
        self.gl.bind_texture(GL::TEXTURE_2D, self.tex_v.as_ref());
        let _ = self.gl.tex_sub_image_2d_with_i32_and_i32_and_u32_and_type_and_opt_u8_array(
            GL::TEXTURE_2D,
            0,
            0,
            0,
            f.cw,
            f.ch,
            GL::LUMINANCE,
            GL::UNSIGNED_BYTE,
            Some(&f.v),
        );
        self.gl.draw_arrays(GL::TRIANGLE_STRIP, 0, 4);
    }
}

fn compile_shader(gl: &GL, typ: u32, src: &str) -> Result<WebGlShader, JsValue> {
    let sh = gl.create_shader(typ).ok_or("create_shader")?;
    gl.shader_source(&sh, src);
    gl.compile_shader(&sh);
    if !gl
        .get_shader_parameter(&sh, GL::COMPILE_STATUS)
        .as_bool()
        .unwrap_or(false)
    {
        return Err(JsValue::from_str("shader compile failed"));
    }
    Ok(sh)
}

struct PlayerState {
    window: Window,
    doc: Document,
    canvas: HtmlCanvasElement,
    gl: Option<GlRenderer>,
    sr: Option<SrWebGpuRenderer>,
    sr_active: bool,
    worker: Option<Worker>,

    mode: String,
    res_mode: String,
    buffer_mode: String,
    target_delay_sec: f64,
    file_url: String,
    buffered_sec: f64,
    delay_sec: f64,
    newest_video_pts_sec: Option<f64>,
    displayed_pts_sec: Option<f64>,
    buffering: bool,
    state_str: String,
    started: bool,
    armed: bool,
    playing: bool,
    eof: bool,
    error: Option<String>,

    started_at_ms: f64,
    first_frame_ms: Option<f64>,

    audio_ctx: Option<AudioContext>,
    gain: Option<GainNode>,
    muted: bool,
    audio_started: bool,
    audio_start_ctx: f64,
    first_audio_pts: f64,
    audio_next: f64,
    pending_audio: VecDeque<AudioMsg>,
    audio_path: String,
    audio_decoder: Option<AudioDecoder>,
    wc_configured: bool,
    wc_rate: u32,
    wc_channels: u32,
    av_offset_ms: Option<f64>,

    video_start_ms: f64,
    first_video_pts: f64,
    frames: VecDeque<FrameData>,
    last_pts_sec: f64,

    decoded: u64,
    displayed: u64,
    dropped: u64,
    dropped_late: u64,
    dropped_overflow: u64,
    raf_count: u64,
    raf_last_ms: f64,
    raf_max_gap_ms: f64,
    tick_count: u64,
    tick_max_ms: f64,
    tick_last_ms: f64,
    frame_queue_peak: usize,
    clock_trace: VecDeque<(f64, f64)>,
    arrivals: VecDeque<(f64, f64)>,
    drop_events: VecDeque<(f64, f64)>,
    clock_step_ms: f64,
    clock_fix_enabled: bool,
    est_anchor_ctx: f64,
    est_anchor_perf_ms: f64,
    est_anchored: bool,
    last_obs_ctx: f64,
    last_raw_clock_step_ms: f64,
    last_clock_est_err_ms: f64,
    video_in_flight: i32,
    last_video_frame_ms: f64,
    last_decoded_progress_ms: f64,
    last_displayed_progress_ms: f64,
    last_recover_ms: f64,
    recover_pending_since_ms: f64,
    tier1_recover_ms: f64,
    tier1_decoded_at_recover: u64,
    trickle_window_start_ms: f64,
    trickle_start_displayed: u64,
    trickle_start_underruns: u64,
    last_trickle_recover_ms: f64,
    trickle_recoveries: u64,
    need_worker_respawn: bool,
    service_id: Option<u16>,
    decode_ms_sum: f64,
    render_ms_sum: f64,
    last_render_ms: f64,
    audio_frames: u64,
    audio_underruns: u64,
    resyncs: u64,
    worker_resync_offset: u64,
    gop_drops: u64,
    draw_times: VecDeque<f64>,
    last_hud_ms: f64,

    video_width: i32,
    video_height: i32,
    stream_width: u32,
    stream_height: u32,
    stream_fps: f64,
    raf_running: bool,
    poll_running: bool,

    program_number: u32,
    video_pid: u32,
    audio_pid: u32,
    station: String,
    title: String,
}

struct AudioSchedulePlan {
    when: f64,
    new_audio_next: f64,
    new_start_ctx: f64,
    new_first_pts: f64,
    underrun: bool,
}

/// Computes WebAudio scheduling time and re-anchors the audio master clock
/// when an underrun gap occurs so media_clock() does not permanently skew ahead.
fn plan_audio_schedule(
    audio_started: bool,
    audio_start_ctx: f64,
    first_audio_pts: f64,
    audio_next: f64,
    now: f64,
    pts_sec: f64,
    duration_sec: f64,
) -> AudioSchedulePlan {
    if !audio_started {
        let when = now + 0.20;
        return AudioSchedulePlan {
            when,
            new_audio_next: when + duration_sec,
            new_start_ctx: when,
            new_first_pts: pts_sec,
            underrun: false,
        };
    }
    let when = audio_next.max(now + 0.05);
    let underrun = when > audio_next + 0.06;
    let (new_start_ctx, new_first_pts) = if underrun {
        (when, pts_sec)
    } else {
        (audio_start_ctx, first_audio_pts)
    };
    AudioSchedulePlan {
        when,
        new_audio_next: when + duration_sec,
        new_start_ctx,
        new_first_pts,
        underrun,
    }
}

/// Evaluates whether sustained trickle throughput collapse warrants bounded recovery.
fn should_trigger_trickle_recover(
    elapsed_ms: f64,
    displayed_delta: u64,
    buffered_sec: f64,
    underrun_delta: u64,
    since_last_recover_ms: f64,
) -> bool {
    if elapsed_ms < 6000.0 || since_last_recover_ms < 15000.0 {
        return false;
    }
    let fps = (displayed_delta as f64) / (elapsed_ms / 1000.0);
    fps < 15.0 && buffered_sec < 0.25 && underrun_delta >= 5
}

impl PlayerState {
    fn now_ms(&self) -> f64 {
        self.window
            .performance()
            .map(|p| p.now())
            .unwrap_or(0.0)
    }

    fn set_text(&self, id: &str, text: &str) {
        if let Some(el) = self.doc.get_element_by_id(id) {
            el.set_text_content(Some(text));
        }
    }

    fn set_status(&mut self, s: &str, cls: &str) {
        self.state_str = s.to_string();
        if let Some(el) = self.doc.get_element_by_id("status") {
            el.set_text_content(Some(s));
            el.set_class_name(&format!("badge {}", cls));
        }
    }

    fn reset_playback_clock_queues(&mut self) {
        self.frames.clear();
        self.pending_audio.clear();
        self.audio_started = false;
        self.audio_start_ctx = 0.0;
        self.first_audio_pts = 0.0;
        self.audio_next = 0.0;
        self.est_anchored = false;
        self.video_start_ms = 0.0;
        self.first_video_pts = 0.0;
        self.last_pts_sec = 0.0;
        self.displayed_pts_sec = None;
        self.armed = false;
        self.playing = false;
        self.av_offset_ms = None;
        self.video_in_flight = 0;
        let now_ts = self.now_ms();
        self.last_video_frame_ms = now_ts;
        self.last_decoded_progress_ms = now_ts;
        self.last_displayed_progress_ms = now_ts;
        self.recover_pending_since_ms = 0.0;
        self.tier1_recover_ms = 0.0;
        self.trickle_window_start_ms = 0.0;
    }

    fn update_res_ui(&self) {
        let btn_label = match self.res_mode.as_str() {
            "720p" => "Res: 720p (1280×720)",
            "half" => "Res: HALF (720×540)",
            _ => "Res: HD (1440×1080)",
        };
        self.set_text("res-toggle", btn_label);
        let res_label = if self.video_width > 0 && self.video_height > 0 {
            if self.res_mode == "720p" {
                format!("720p ({}×{})", self.canvas.width(), self.canvas.height())
            } else {
                format!("{} ({}×{})", self.res_mode, self.video_width, self.video_height)
            }
        } else {
            self.res_mode.clone()
        };
        self.set_text("s-res", &res_label);
    }

    fn update_meta_text(&self) {
        let tag = if self.mode == "live" { "LIVE MT" } else { "FILE MT" };
        let dims = if self.video_width > 0 && self.video_height > 0 {
            let cw = self.canvas.width();
            let ch = self.canvas.height();
            if self.res_mode == "720p"
                && (cw != self.video_width as u32 || ch != self.video_height as u32)
            {
                format!(
                    "{}×{} (canvas {}×{})",
                    self.video_width, self.video_height, cw, ch
                )
            } else if self.stream_width > 0
                && (self.video_width as u32 != self.stream_width
                    || self.video_height as u32 != self.stream_height)
            {
                format!(
                    "{}×{} (decoded {}×{})",
                    self.stream_width, self.stream_height, self.video_width, self.video_height
                )
            } else {
                format!("{}×{}", self.video_width, self.video_height)
            }
        } else if self.stream_width > 0 {
            format!("{}×{}", self.stream_width, self.stream_height)
        } else {
            return;
        };
        let fps = if self.stream_fps > 0.0 { self.stream_fps } else { 29.97 };
        self.set_text("meta", &format!("{} · {:.2} fps · MPEG-2 · {}", dims, fps, tag));
    }

    fn stop_for_restart(&mut self) {
        if let Some(w) = self.worker.take() {
            w.terminate();
        }
        if let Some(dec) = self.audio_decoder.take() {
            let _ = dec.close();
        }
        if let Some(ctx) = self.audio_ctx.take() {
            let _ = ctx.close();
        }
        self.gain = None;
        self.wc_configured = false;
        self.wc_rate = 0;
        self.wc_channels = 0;
        self.started = false;
        self.armed = false;
        self.playing = false;
        self.eof = false;
        self.error = None;
        self.buffering = false;
        self.buffered_sec = 0.0;
        self.delay_sec = 0.0;
        self.newest_video_pts_sec = None;
        self.displayed_pts_sec = None;
        self.first_frame_ms = None;
        self.audio_started = false;
        self.audio_start_ctx = 0.0;
        self.first_audio_pts = 0.0;
        self.audio_next = 0.0;
        self.pending_audio.clear();
        self.av_offset_ms = None;
        self.video_start_ms = 0.0;
        self.first_video_pts = 0.0;
        self.frames.clear();
        self.last_pts_sec = 0.0;
        self.decoded = 0;
        self.displayed = 0;
        self.dropped = 0;
        self.dropped_late = 0;
        self.dropped_overflow = 0;
        self.raf_count = 0;
        self.raf_last_ms = 0.0;
        self.raf_max_gap_ms = 0.0;
        self.tick_count = 0;
        self.tick_max_ms = 0.0;
        self.tick_last_ms = 0.0;
        self.frame_queue_peak = 0;
        self.clock_trace.clear();
        self.arrivals.clear();
        self.drop_events.clear();
        self.est_anchor_ctx = 0.0;
        self.est_anchor_perf_ms = 0.0;
        self.est_anchored = false;
        self.last_obs_ctx = 0.0;
        self.last_raw_clock_step_ms = 0.0;
        self.last_clock_est_err_ms = 0.0;
        self.video_in_flight = 0;
        self.last_video_frame_ms = 0.0;
        self.last_decoded_progress_ms = 0.0;
        self.last_displayed_progress_ms = 0.0;
        self.last_recover_ms = 0.0;
        self.recover_pending_since_ms = 0.0;
        self.tier1_recover_ms = 0.0;
        self.tier1_decoded_at_recover = 0;
        self.trickle_window_start_ms = 0.0;
        self.trickle_start_displayed = 0;
        self.trickle_start_underruns = 0;
        self.last_trickle_recover_ms = 0.0;
        self.trickle_recoveries = 0;
        self.need_worker_respawn = false;
        self.decode_ms_sum = 0.0;
        self.audio_frames = 0;
        self.audio_underruns = 0;
        self.resyncs = 0;
        self.worker_resync_offset = 0;
        self.gop_drops = 0;
        self.draw_times.clear();
        self.video_width = 0;
        self.video_height = 0;
        self.stream_width = 0;
        self.stream_height = 0;
        self.program_number = 0;
        self.video_pid = 0;
        self.audio_pid = 0;
    }

    fn update_delay(&mut self) {
        if let (Some(newest), Some(disp)) = (self.newest_video_pts_sec, self.displayed_pts_sec) {
            self.delay_sec = (newest - disp).max(0.0);
        }
    }

    fn show_error(&mut self, msg: &str) {
        self.error = Some(msg.to_string());
        self.set_status("ERROR", "bad");
        if let Some(el) = self.doc.get_element_by_id("error") {
            el.set_text_content(Some(msg));
            let _ = el.set_attribute("style", "display:block");
        }
    }

    fn observe_raw_ctx(&self, raw: f64) -> f64 {
        if self.clock_step_ms > 0.0 {
            let step = self.clock_step_ms / 1000.0;
            (raw / step).floor() * step
        } else {
            raw
        }
    }

    fn observe_audio_clock(&mut self, now_ms: f64) {
        if !self.audio_started {
            return;
        }
        let Some(ctx) = &self.audio_ctx else {
            return;
        };
        let obs_ctx = self.observe_raw_ctx(ctx.current_time());
        if !self.est_anchored {
            self.est_anchor_ctx = obs_ctx;
            self.est_anchor_perf_ms = now_ms;
            self.est_anchored = true;
            self.last_obs_ctx = obs_ctx;
            self.last_raw_clock_step_ms = 0.0;
            self.last_clock_est_err_ms = 0.0;
            return;
        }
        if (obs_ctx - self.last_obs_ctx).abs() > 1e-9 {
            self.last_raw_clock_step_ms = (obs_ctx - self.last_obs_ctx) * 1000.0;
            self.last_obs_ctx = obs_ctx;
            let est_ctx = self.est_anchor_ctx + (now_ms - self.est_anchor_perf_ms) / 1000.0;
            let err_sec = est_ctx - obs_ctx;
            self.last_clock_est_err_ms = err_sec * 1000.0;
            if err_sec.abs() <= 0.250 {
                let corr = (-0.25 * err_sec).clamp(-0.020, 0.020);
                self.est_anchor_ctx = est_ctx + corr;
                self.est_anchor_perf_ms = now_ms;
            } else {
                self.est_anchor_ctx = obs_ctx;
                self.est_anchor_perf_ms = now_ms;
            }
        }
    }

    fn media_clock(&self) -> Option<f64> {
        if self.eof && self.frames.is_empty() {
            return Some(self.last_pts_sec);
        }
        if self.audio_started {
            if let Some(ctx) = &self.audio_ctx {
                let ctx_time = if !self.clock_fix_enabled {
                    self.observe_raw_ctx(ctx.current_time())
                } else if self.est_anchored {
                    self.est_anchor_ctx + (self.now_ms() - self.est_anchor_perf_ms) / 1000.0
                } else {
                    self.observe_raw_ctx(ctx.current_time())
                };
                return Some(self.first_audio_pts + (ctx_time - self.audio_start_ctx));
            }
        }
        if self.video_start_ms > 0.0 {
            return Some(self.first_video_pts + (self.now_ms() - self.video_start_ms) / 1000.0);
        }
        None
    }

    fn schedule_audio(&mut self, m: AudioMsg) {
        let Some(ctx) = &self.audio_ctx else {
            return;
        };
        let Some(gain) = &self.gain else {
            return;
        };
        let Ok(buf) = ctx.create_buffer(m.channels, m.samples, m.rate as f32) else {
            return;
        };
        let ch = m.channels as usize;
        let n = m.samples as usize;
        if ch == 1 {
            let _ = buf.copy_to_channel(&m.pcm, 0);
        } else {
            let mut ch_buf = vec![0.0f32; n];
            for k in 0..ch {
                for i in 0..n {
                    ch_buf[i] = m.pcm[i * ch + k];
                }
                let _ = buf.copy_to_channel(&ch_buf, k as i32);
            }
        }
        let Ok(src) = ctx.create_buffer_source() else {
            return;
        };
        src.set_buffer(Some(&buf));
        let _ = src.connect_with_audio_node(gain);

        let now = ctx.current_time();
        let duration_sec = (m.samples as f64) / (m.rate.max(1) as f64);
        let plan = plan_audio_schedule(
            self.audio_started,
            self.audio_start_ctx,
            self.first_audio_pts,
            self.audio_next,
            now,
            m.pts_sec,
            duration_sec,
        );
        self.audio_started = true;
        self.audio_start_ctx = plan.new_start_ctx;
        self.first_audio_pts = plan.new_first_pts;
        if plan.underrun {
            self.audio_underruns += 1;
        }
        let _ = src.start_with_when(plan.when);
        self.audio_next = plan.new_audio_next;
        self.audio_frames += 1;
    }

    fn push_decoded_audio(&mut self, msg: AudioMsg) {
        if !self.armed {
            // Keep pre-arm audio intact (bounded only as a safety net) so first_audio_pts
            // anchors on the first audio frame near first-video rather than ~0.9s later.
            if self.pending_audio.len() < 256 {
                self.pending_audio.push_back(msg);
            }
        } else if self.playing {
            self.schedule_audio(msg);
        }
    }

    fn fallback_to_ffmpeg_audio(&mut self, reason: &str) {
        if self.audio_path == "ffmpeg" {
            return;
        }
        web_sys::console::warn_1(&JsValue::from_str(&format!(
            "WebCodecs AudioDecoder fallback to FFmpeg: {}",
            reason
        )));
        self.audio_path = "ffmpeg".to_string();
        self.wc_configured = false;
        if let Some(dec) = self.audio_decoder.take() {
            dec.close();
        }
        if let Some(w) = &self.worker {
            let msg = Object::new();
            let _ = Reflect::set(&msg, &"type".into(), &"audio-fallback".into());
            let _ = w.post_message(&msg);
        }
        self.set_text("s-audiopath", &self.audio_path);
    }

    fn arm(&mut self) {
        self.armed = true;
        self.playing = true;
        self.set_status("PLAYING", "ok");
        if let Some(f0) = self.frames.front() {
            let min_pts = f0.pts_sec - 0.15;
            while let Some(m) = self.pending_audio.front() {
                if m.pts_sec < min_pts {
                    self.pending_audio.pop_front();
                } else {
                    break;
                }
            }
        }
        while let Some(m) = self.pending_audio.pop_front() {
            self.schedule_audio(m);
        }
        if !self.audio_started {
            if let Some(f) = self.frames.front() {
                self.first_video_pts = f.pts_sec;
                self.video_start_ms = self.now_ms();
            }
        }
    }

    fn request_more(&mut self) {
        let now = self.now_ms();
        if self.video_in_flight > 0
            && self.buffered_sec > 0.2
            && self.last_video_frame_ms > 0.0
            && now - self.last_video_frame_ms > 1500.0
        {
            self.video_in_flight = 0;
            self.last_video_frame_ms = now;
        }
        let Some(w) = &self.worker else {
            return;
        };
        let need_v = (12i32 - (self.frames.len() as i32 + self.video_in_flight)).max(0);
        let ahead_a = if self.audio_started {
            self.audio_ctx
                .as_ref()
                .map(|c| (self.audio_next - c.current_time()).max(0.0))
                .unwrap_or(0.0)
        } else {
            0.0
        };
        let need_a = (2.0 - ahead_a).max(0.0);
        if need_v > 0 || need_a > 0.25 {
            self.video_in_flight += need_v;
            let msg = Object::new();
            let _ = Reflect::set(&msg, &"type".into(), &"demand".into());
            let _ = Reflect::set(&msg, &"video".into(), &need_v.into());
            let _ = Reflect::set(&msg, &"audio".into(), &need_a.into());
            let _ = w.post_message(&msg);
        }
    }

    fn tick(&mut self) {
        let now = self.now_ms();
        while let Some(t) = self.draw_times.front() {
            if now - *t > 1000.0 {
                self.draw_times.pop_front();
            } else {
                break;
            }
        }

        if self.playing {
            self.observe_audio_clock(now);
            if let Some(clock) = self.media_clock() {
                if self.clock_trace.len() >= 10800 {
                    self.clock_trace.pop_front();
                }
                self.clock_trace.push_back((now, clock));
                // Drop late video frames so video stays aligned with the audio master clock.
                while let Some(front) = self.frames.front() {
                    if front.pts_sec < clock - 0.045 {
                        let fpts = front.pts_sec;
                        self.frames.pop_front();
                        self.dropped += 1;
                        self.dropped_late += 1;
                        if self.drop_events.len() >= 3600 {
                            self.drop_events.pop_front();
                        }
                        self.drop_events.push_back((now, fpts));
                    } else {
                        break;
                    }
                }
                if let Some(front) = self.frames.front() {
                    let ahead = front.pts_sec - clock;
                    if (ahead > 2.0 && self.frames.len() >= 4)
                        || (ahead > 0.5 && self.frames.len() >= 12)
                    {
                        if self.audio_started {
                            self.first_audio_pts += ahead;
                        } else if self.video_start_ms > 0.0 {
                            self.first_video_pts += ahead;
                        }
                    }
                }
                if let Some(front) = self.frames.front() {
                    if front.pts_sec <= self.media_clock().unwrap_or(clock) + 0.020 {
                        let f = self.frames.pop_front().unwrap();
                        self.last_pts_sec = f.pts_sec;
                        self.displayed_pts_sec = Some(f.pts_sec);
                        self.update_delay();
                        if self.audio_started {
                            self.av_offset_ms = Some((f.pts_sec - clock) * 1000.0);
                        }
                        let max_out = if self.res_mode == "720p" {
                            Some((1280, 720))
                        } else {
                            None
                        };
                        let t_ren0 = self.now_ms();
                        if self.sr_active {
                            if let Some(sr) = &self.sr {
                                let (mw, mh) = max_out.unwrap_or((0, 0));
                                sr.draw(f.w, f.h, f.cw, f.ch, &f.y, &f.u, &f.v, mw, mh);
                            }
                        } else if let Some(gl) = &mut self.gl {
                            gl.draw(&self.canvas, &f, max_out);
                        }
                        let ren_ms = (self.now_ms() - t_ren0).max(0.0);
                        self.last_render_ms = ren_ms;
                        self.render_ms_sum += ren_ms;
                        self.displayed += 1;
                        self.last_displayed_progress_ms = now;
                        self.draw_times.push_back(now);
                        if self.first_frame_ms.is_none() {
                            self.first_frame_ms = Some(now - self.started_at_ms);
                        }
                    }
                }
            }
            if self.eof && self.frames.is_empty() {
                self.playing = false;
                self.set_status("ENDED", "");
            } else {
                self.request_more();
            }
        } else if self.started && !self.eof && !self.buffering && self.frames.len() < 4 {
            self.request_more();
        }

        // Active decode/display supervision for live mode:
        // Tier 1: (a) Evidence 6: buffer full (>1.0s, !buffering), queued==0, zero decoded progress >3s;
        //         (b) Evidence 7: playing starvation, queued==0, zero displayed progress >3s;
        //         (c) pre-arm empty-queue stall >3.5s;
        //         (d) Evidence 8 trickle collapse: sustained fps < 15, buf < 0.25s, underruns climbing (>=5 / 6s).
        // Tier 2: (a) worker fails to respond to "recover" within 2.5s (hung WASM/pthread), OR
        //         (b) Tier-1 responded ("resync") but zero new frames decoded within 5s (if buf>1s) / 6s.
        if self.started && !self.eof && self.mode == "live" {
            let tier1_ineffective = self.tier1_recover_ms > 0.0
                && self.decoded == self.tier1_decoded_at_recover
                && ((self.buffered_sec > 1.0 && now - self.tier1_recover_ms > 5000.0)
                    || now - self.tier1_recover_ms > 6000.0);
            if (self.recover_pending_since_ms > 0.0
                && now - self.recover_pending_since_ms > 2500.0)
                || tier1_ineffective
            {
                self.need_worker_respawn = true;
                self.recover_pending_since_ms = 0.0;
                self.tier1_recover_ms = 0.0;
                self.trickle_window_start_ms = 0.0;
                self.last_recover_ms = now;
                self.last_decoded_progress_ms = now;
                self.last_displayed_progress_ms = now;
            } else if now - self.last_recover_ms > 3000.0 {
                let full_buf_stall = !self.buffering
                    && self.buffered_sec > 1.0
                    && self.frames.is_empty()
                    && self.last_decoded_progress_ms > 0.0
                    && now - self.last_decoded_progress_ms > 3000.0;
                let empty_disp_stall = self.playing
                    && !self.buffering
                    && self.frames.is_empty()
                    && self.last_displayed_progress_ms > 0.0
                    && now - self.last_displayed_progress_ms > 3000.0;
                let prearm_stall = !self.playing
                    && !self.buffering
                    && self.frames.is_empty()
                    && self.buffered_sec > 0.5
                    && self.last_decoded_progress_ms > 0.0
                    && now - self.last_decoded_progress_ms > 3500.0;

                let mut trickle_stall = false;
                if self.playing && !self.buffering {
                    if self.trickle_window_start_ms <= 0.0 {
                        self.trickle_window_start_ms = now;
                        self.trickle_start_displayed = self.displayed;
                        self.trickle_start_underruns = self.audio_underruns;
                    } else if now - self.trickle_window_start_ms >= 6000.0 {
                        let elapsed_ms = now - self.trickle_window_start_ms;
                        let disp_delta = self.displayed.saturating_sub(self.trickle_start_displayed);
                        let underrun_delta = self
                            .audio_underruns
                            .saturating_sub(self.trickle_start_underruns);
                        let since_last = now - self.last_recover_ms.max(self.last_trickle_recover_ms);
                        trickle_stall = should_trigger_trickle_recover(
                            elapsed_ms,
                            disp_delta,
                            self.buffered_sec,
                            underrun_delta,
                            since_last,
                        );
                        self.trickle_window_start_ms = now;
                        self.trickle_start_displayed = self.displayed;
                        self.trickle_start_underruns = self.audio_underruns;
                    }
                } else {
                    self.trickle_window_start_ms = 0.0;
                }

                if full_buf_stall || empty_disp_stall || prearm_stall || trickle_stall {
                    self.last_recover_ms = now;
                    self.recover_pending_since_ms = now;
                    self.tier1_recover_ms = now;
                    self.tier1_decoded_at_recover = self.decoded;
                    self.last_decoded_progress_ms = now;
                    self.last_displayed_progress_ms = now;
                    if trickle_stall {
                        self.trickle_recoveries += 1;
                        self.last_trickle_recover_ms = now;
                        let avg_dec = if self.decoded > 0 {
                            self.decode_ms_sum / (self.decoded as f64)
                        } else {
                            0.0
                        };
                        let avg_ren = if self.displayed > 0 {
                            self.render_ms_sum / (self.displayed as f64)
                        } else {
                            0.0
                        };
                        if (self.trickle_recoveries >= 2 || avg_dec > 28.0 || avg_ren > 16.0)
                            && self.res_mode != "half"
                        {
                            self.res_mode = "half".to_string();
                            self.update_res_ui();
                            self.update_meta_text();
                        }
                        web_sys::console::warn_1(&JsValue::from_str(&format!(
                            "trickle supervision recover #{}, resMode={}, buf={:.2}s, underruns={}",
                            self.trickle_recoveries, self.res_mode, self.buffered_sec, self.audio_underruns
                        )));
                    }
                    if let Some(w) = &self.worker {
                        let msg = Object::new();
                        let _ = Reflect::set(&msg, &"type".into(), &"recover".into());
                        let _ = Reflect::set(&msg, &"resMode".into(), &self.res_mode.as_str().into());
                        let _ = w.post_message(&msg);
                    }
                }
            }
        }

        self.publish_stats(now);
        if now - self.last_hud_ms >= 200.0 {
            self.last_hud_ms = now;
            self.update_hud(now);
        }
    }

    fn update_hud(&self, now: f64) {
        let fps = self.draw_times.len() as f64;
        let dec_fps = if self.decode_ms_sum > 0.0 {
            (self.decoded as f64) / (self.decode_ms_sum / 1000.0)
        } else {
            0.0
        };
        self.set_text("s-fps", &format!("{:.1}", fps));
        self.set_text("s-decodefps", &format!("{:.0}", dec_fps));
        self.set_text("s-decoded", &self.decoded.to_string());
        self.set_text("s-displayed", &self.displayed.to_string());
        self.set_text(
            "s-dropped",
            &format!(
                "{} (late {} / ovf {})",
                self.dropped, self.dropped_late, self.dropped_overflow
            ),
        );
        let tick_label = if self.started && self.started_at_ms > 0.0 {
            let elapsed_s = ((now - self.started_at_ms) / 1000.0).max(0.001);
            format!(
                "{:.0}/s max gap {:.0} ms",
                (self.raf_count as f64) / elapsed_s,
                self.raf_max_gap_ms
            )
        } else {
            "0/s max gap 0 ms".to_string()
        };
        self.set_text("s-tick", &tick_label);
        self.set_text("s-underruns", &self.audio_underruns.to_string());
        self.set_text("s-resyncs", &self.resyncs.to_string());
        self.set_text("s-buffer", &format!("{:.1}s ({})", self.buffered_sec, self.buffer_mode));
        let delay_label = if self.buffer_mode == "small" || self.buffer_mode == "live-edge" {
            format!("{:.1}s (small)", self.delay_sec)
        } else {
            format!("{:.1}s / {:.1}s", self.delay_sec, self.target_delay_sec)
        };
        self.set_text("s-delay", &delay_label);
        self.set_text("s-audiopath", &self.audio_path);
        self.update_res_ui();
        if let Some(ttff) = self.first_frame_ms {
            self.set_text("s-ttff", &format!("{:.0} ms", ttff));
        }
    }

    fn publish_stats(&self, _now: f64) {
        let fps = self.draw_times.len() as f64;
        let dec_fps = if self.decode_ms_sum > 0.0 {
            (self.decoded as f64) / (self.decode_ms_sum / 1000.0)
        } else {
            0.0
        };
        let avg_dec = if self.decoded > 0 {
            self.decode_ms_sum / (self.decoded as f64)
        } else {
            0.0
        };
        let obj = Object::new();
        let _ = Reflect::set(&obj, &"mode".into(), &self.mode.as_str().into());
        let _ = Reflect::set(&obj, &"resMode".into(), &self.res_mode.as_str().into());
        let _ = Reflect::set(&obj, &"width".into(), &(self.video_width as f64).into());
        let _ = Reflect::set(&obj, &"height".into(), &(self.video_height as f64).into());
        let _ = Reflect::set(&obj, &"decodedWidth".into(), &(self.video_width as f64).into());
        let _ = Reflect::set(&obj, &"decodedHeight".into(), &(self.video_height as f64).into());
        let _ = Reflect::set(&obj, &"canvasWidth".into(), &(self.canvas.width() as f64).into());
        let _ = Reflect::set(&obj, &"canvasHeight".into(), &(self.canvas.height() as f64).into());
        let _ = Reflect::set(&obj, &"bufferMode".into(), &self.buffer_mode.as_str().into());
        let _ = Reflect::set(&obj, &"targetDelaySec".into(), &self.target_delay_sec.into());
        let _ = Reflect::set(&obj, &"bufferedSec".into(), &self.buffered_sec.into());
        let _ = Reflect::set(&obj, &"delaySec".into(), &self.delay_sec.into());
        let _ = Reflect::set(&obj, &"audioPath".into(), &self.audio_path.as_str().into());
        let _ = Reflect::set(
            &obj,
            &"avOffsetMs".into(),
            &self
                .av_offset_ms
                .map(JsValue::from_f64)
                .unwrap_or(JsValue::NULL),
        );
        let _ = Reflect::set(&obj, &"state".into(), &self.state_str.as_str().into());
        let _ = Reflect::set(&obj, &"started".into(), &self.started.into());
        let _ = Reflect::set(&obj, &"playing".into(), &self.playing.into());
        let _ = Reflect::set(&obj, &"eof".into(), &self.eof.into());
        let _ = Reflect::set(
            &obj,
            &"error".into(),
            &self
                .error
                .as_deref()
                .map(JsValue::from_str)
                .unwrap_or(JsValue::NULL),
        );
        let _ = Reflect::set(&obj, &"decoded".into(), &(self.decoded as f64).into());
        let _ = Reflect::set(&obj, &"displayed".into(), &(self.displayed as f64).into());
        let _ = Reflect::set(&obj, &"dropped".into(), &(self.dropped as f64).into());
        let _ = Reflect::set(&obj, &"droppedLate".into(), &(self.dropped_late as f64).into());
        let _ = Reflect::set(&obj, &"droppedOverflow".into(), &(self.dropped_overflow as f64).into());
        let _ = Reflect::set(&obj, &"rafCount".into(), &(self.raf_count as f64).into());
        let _ = Reflect::set(&obj, &"rafMaxGapMs".into(), &self.raf_max_gap_ms.into());
        let _ = Reflect::set(&obj, &"tickCount".into(), &(self.tick_count as f64).into());
        let _ = Reflect::set(&obj, &"tickMaxMs".into(), &self.tick_max_ms.into());
        let _ = Reflect::set(&obj, &"tickLastMs".into(), &self.tick_last_ms.into());
        let _ = Reflect::set(&obj, &"queuedFrames".into(), &(self.frames.len() as f64).into());
        let _ = Reflect::set(&obj, &"frameQueuePeak".into(), &(self.frame_queue_peak as f64).into());
        let vis_val = Reflect::get(&self.doc, &"visibilityState".into())
            .unwrap_or_else(|_| JsValue::from_str("unknown"));
        let _ = Reflect::set(&obj, &"visibility".into(), &vis_val);
        let _ = Reflect::set(
            &obj,
            &"audioCtxTime".into(),
            &self
                .audio_ctx
                .as_ref()
                .map(|c| c.current_time())
                .unwrap_or(-1.0)
                .into(),
        );
        let front_lateness_sec = match (self.frames.front(), self.media_clock()) {
            (Some(front), Some(clock)) => clock - front.pts_sec,
            _ => -1.0,
        };
        let _ = Reflect::set(&obj, &"frontLatenessSec".into(), &front_lateness_sec.into());
        let _ = Reflect::set(&obj, &"rawClockStepMs".into(), &self.last_raw_clock_step_ms.into());
        let _ = Reflect::set(&obj, &"clockEstErrMs".into(), &self.last_clock_est_err_ms.into());
        let _ = Reflect::set(&obj, &"fps".into(), &fps.into());
        let _ = Reflect::set(&obj, &"decodeFps".into(), &dec_fps.into());
        let _ = Reflect::set(&obj, &"avgDecodeMs".into(), &avg_dec.into());
        let avg_ren = if self.displayed > 0 {
            self.render_ms_sum / (self.displayed as f64)
        } else {
            0.0
        };
        let renderer_name = if self.sr_active {
            "webgpu-fsrcnn-s"
        } else if self.gl.is_some() {
            "webgl"
        } else {
            "none"
        };
        let _ = Reflect::set(&obj, &"srActive".into(), &self.sr_active.into());
        let _ = Reflect::set(&obj, &"renderer".into(), &renderer_name.into());
        let _ = Reflect::set(&obj, &"lastRenderMs".into(), &self.last_render_ms.into());
        let _ = Reflect::set(&obj, &"avgRenderMs".into(), &avg_ren.into());
        let _ = Reflect::set(&obj, &"audioFrames".into(), &(self.audio_frames as f64).into());
        let _ = Reflect::set(
            &obj,
            &"audioUnderruns".into(),
            &(self.audio_underruns as f64).into(),
        );
        let _ = Reflect::set(&obj, &"resyncs".into(), &(self.resyncs as f64).into());
        let _ = Reflect::set(
            &obj,
            &"trickleRecoveries".into(),
            &(self.trickle_recoveries as f64).into(),
        );
        let _ = Reflect::set(&obj, &"gopDrops".into(), &(self.gop_drops as f64).into());
        let _ = Reflect::set(
            &obj,
            &"timeToFirstFrameMs".into(),
            &self
                .first_frame_ms
                .map(JsValue::from_f64)
                .unwrap_or(JsValue::NULL),
        );
        let _ = Reflect::set(&obj, &"programNumber".into(), &(self.program_number as f64).into());
        let _ = Reflect::set(&obj, &"videoPid".into(), &(self.video_pid as f64).into());
        let _ = Reflect::set(&obj, &"audioPid".into(), &(self.audio_pid as f64).into());
        let _ = Reflect::set(&obj, &"station".into(), &self.station.as_str().into());
        let _ = Reflect::set(&obj, &"title".into(), &self.title.as_str().into());
        let _ = Reflect::set(&self.window, &"__playerStats".into(), &obj);
    }
}

async fn poll_live_once(st: Rc<RefCell<PlayerState>>) {
    let (window, expected_sid) = {
        let s = st.borrow();
        (s.window.clone(), s.service_id)
    };
    let opts = RequestInit::new();
    opts.set_cache(RequestCache::NoStore);
    let Ok(resp_val) = JsFuture::from(window.fetch_with_str_and_init("api/live", &opts)).await
    else {
        return;
    };
    let resp: Response = resp_val.unchecked_into();
    if !resp.ok() {
        return;
    }
    let Ok(txt_prom) = resp.text() else {
        return;
    };
    let Ok(txt_val) = JsFuture::from(txt_prom).await else {
        return;
    };
    let Some(txt) = txt_val.as_string() else {
        return;
    };
    let Ok(parsed) = serde_json::from_str::<LiveResp>(&txt) else {
        return;
    };

    let mut s = st.borrow_mut();
    if s.service_id != expected_sid {
        return;
    }
    let mut station = parsed.service_name.unwrap_or_default();
    let mut title = parsed.now_title.or(parsed.title).unwrap_or_default();
    if let Some(services) = parsed.services {
        let target_sid = s.service_id.map(u32::from).unwrap_or(s.program_number);
        let picked = services
            .iter()
            .find(|svc| svc.service_id == Some(target_sid))
            .or_else(|| services.iter().find(|svc| svc.service_id == Some(s.program_number)))
            .or_else(|| services.iter().find(|svc| svc.active == Some(true)))
            .or_else(|| services.first());
        if let Some(svc) = picked {
            if let Some(n) = &svc.service_name {
                station = n.clone();
            }
            if let Some(t) = svc.now_title.as_ref().or(svc.title.as_ref()) {
                title = t.clone();
            }
        }
    }
    if !station.is_empty() {
        s.station = station.clone();
        s.set_text("now-station", &station);
    }
    if !title.is_empty() {
        s.title = title.clone();
        s.set_text("now-title", &title);
    }
}

fn start_raf_loop(st: Rc<RefCell<PlayerState>>) {
    let f: Rc<RefCell<Option<Closure<dyn FnMut()>>>> = Rc::new(RefCell::new(None));
    let g = f.clone();
    let win = st.borrow().window.clone();
    *g.borrow_mut() = Some(Closure::wrap(Box::new(move || {
        let t0 = st.borrow().now_ms();
        {
            let mut s = st.borrow_mut();
            s.raf_count += 1;
            if s.raf_last_ms > 0.0 {
                let gap = t0 - s.raf_last_ms;
                if gap > s.raf_max_gap_ms {
                    s.raf_max_gap_ms = gap;
                }
            }
            s.raf_last_ms = t0;
        }
        st.borrow_mut().tick();
        let do_respawn = {
            let mut s = st.borrow_mut();
            let r = s.need_worker_respawn;
            s.need_worker_respawn = false;
            r
        };
        if do_respawn {
            respawn_worker(st.clone());
        }
        let dt = st.borrow().now_ms() - t0;
        {
            let mut s = st.borrow_mut();
            s.tick_count += 1;
            s.tick_last_ms = dt;
            if dt > s.tick_max_ms {
                s.tick_max_ms = dt;
            }
        }
        if let Some(cb) = f.borrow().as_ref() {
            let _ = win.request_animation_frame(cb.as_ref().unchecked_ref());
        }
    }) as Box<dyn FnMut()>));
    let win2 = g.borrow();
    if let Some(cb) = win2.as_ref() {
        let _ = web_sys::window()
            .unwrap()
            .request_animation_frame(cb.as_ref().unchecked_ref());
    }
}

fn start_playback(st: Rc<RefCell<PlayerState>>) {
    {
        let mut s = st.borrow_mut();
        if s.started {
            return;
        }
        s.started = true;
        let now0 = s.now_ms();
        s.started_at_ms = now0;
        s.last_decoded_progress_ms = now0;
        s.last_displayed_progress_ms = now0;
        s.last_recover_ms = now0;
        if let Some(btn) = s.doc.get_element_by_id("start") {
            let _ = btn.set_attribute("style", "display:none");
        }
        if let Ok(ctx) = AudioContext::new() {
            if let Ok(gain) = ctx.create_gain() {
                gain.gain().set_value(if s.muted { 0.0 } else { 0.9 });
                let _ = gain.connect_with_audio_node(&ctx.destination());
                let _ = ctx.resume();
                s.audio_ctx = Some(ctx);
                s.gain = Some(gain);
            }
        }
        let status_label = if s.mode == "live" {
            "CONNECTING"
        } else {
            "DECODING"
        };
        s.set_status(status_label, "warn");
    }
    spawn_worker(st);
}

fn respawn_worker(st: Rc<RefCell<PlayerState>>) {
    {
        let mut s = st.borrow_mut();
        if let Some(old_w) = s.worker.take() {
            old_w.terminate();
        }
        if let Some(dec) = s.audio_decoder.take() {
            let _ = dec.close();
        }
        s.wc_configured = false;
        s.wc_rate = 0;
        s.wc_channels = 0;
        s.audio_started = false;
        s.audio_start_ctx = 0.0;
        s.first_audio_pts = 0.0;
        s.audio_next = 0.0;
        s.pending_audio.clear();
        s.av_offset_ms = None;
        s.video_start_ms = 0.0;
        s.first_video_pts = 0.0;
        s.frames.clear();
        s.last_pts_sec = 0.0;
        s.newest_video_pts_sec = None;
        s.displayed_pts_sec = None;
        s.delay_sec = 0.0;
        s.buffered_sec = 0.0;
        s.armed = false;
        s.playing = false;
        s.eof = false;
        s.buffering = false;
        s.est_anchored = false;
        s.video_in_flight = 10;
        let now_ts = s.now_ms();
        s.last_video_frame_ms = now_ts;
        s.last_decoded_progress_ms = now_ts;
        s.last_displayed_progress_ms = now_ts;
        s.last_recover_ms = now_ts;
        s.recover_pending_since_ms = 0.0;
        s.tier1_recover_ms = 0.0;
        s.tier1_decoded_at_recover = 0;
        s.trickle_window_start_ms = 0.0;
        s.resyncs += 1;
        s.worker_resync_offset = s.resyncs;
        s.set_status("RECONNECTING", "warn");
        s.publish_stats(now_ts);
    }
    spawn_worker(st);
}

fn spawn_worker(st: Rc<RefCell<PlayerState>>) {
    let worker = match Worker::new("worker-boot.js") {
        Ok(w) => w,
        Err(e) => {
            st.borrow_mut()
                .show_error(&format!("Worker spawn failed: {:?}", e));
            return;
        }
    };

    let st_msg = st.clone();
    let worker_for_start = worker.clone();
    let onmsg = Closure::wrap(Box::new(move |ev: MessageEvent| {
        let d = ev.data();
        let typ = Reflect::get(&d, &"type".into())
            .ok()
            .and_then(|v| v.as_string())
            .unwrap_or_default();
        match typ.as_str() {
            "ready" => {
                let mut s = st_msg.borrow_mut();
                s.video_in_flight = 10;
                let msg = Object::new();
                let _ = Reflect::set(&msg, &"type".into(), &"start".into());
                let _ = Reflect::set(&msg, &"mode".into(), &s.mode.as_str().into());
                let _ = Reflect::set(&msg, &"resMode".into(), &s.res_mode.as_str().into());
                let _ = Reflect::set(&msg, &"bufferMode".into(), &s.buffer_mode.as_str().into());
                let _ = Reflect::set(&msg, &"targetDelaySec".into(), &s.target_delay_sec.into());
                if let Some(sid) = s.service_id {
                    let _ = Reflect::set(&msg, &"serviceId".into(), &(sid as f64).into());
                }
                let url = if s.mode == "live" {
                    "stream.ts?trim=1"
                } else {
                    s.file_url.as_str()
                };
                let _ = Reflect::set(&msg, &"url".into(), &url.into());
                let _ = Reflect::set(&msg, &"video".into(), &10.into());
                let _ = Reflect::set(&msg, &"audio".into(), &1.5.into());
                let _ = Reflect::set(
                    &msg,
                    &"useWebCodecsAudio".into(),
                    &(s.audio_path == "webcodecs").into(),
                );
                let _ = worker_for_start.post_message(&msg);
            }
            "frame" => {
                let w = Reflect::get(&d, &"w".into()).ok().and_then(|v| v.as_f64()).unwrap_or(0.0) as i32;
                let h = Reflect::get(&d, &"h".into()).ok().and_then(|v| v.as_f64()).unwrap_or(0.0) as i32;
                let cw = Reflect::get(&d, &"cw".into()).ok().and_then(|v| v.as_f64()).unwrap_or(0.0) as i32;
                let ch = Reflect::get(&d, &"ch".into()).ok().and_then(|v| v.as_f64()).unwrap_or(0.0) as i32;
                let pts = Reflect::get(&d, &"pts".into()).ok().and_then(|v| v.as_f64()).unwrap_or(0.0);
                let decode_ms = Reflect::get(&d, &"decodeMs".into()).ok().and_then(|v| v.as_f64()).unwrap_or(0.0);
                let newest_pts = Reflect::get(&d, &"newestVideoPtsSec".into())
                    .ok()
                    .and_then(|v| v.as_f64());

                let yb = Uint8Array::new(&Reflect::get(&d, &"y".into()).unwrap()).to_vec();
                let ub = Uint8Array::new(&Reflect::get(&d, &"u".into()).unwrap()).to_vec();
                let vb = Uint8Array::new(&Reflect::get(&d, &"v".into()).unwrap()).to_vec();

                let mut s = st_msg.borrow_mut();
                s.video_in_flight = (s.video_in_flight - 1).max(0);
                s.last_video_frame_ms = s.now_ms();
                if s.video_width != w || s.video_height != h {
                    s.video_width = w;
                    s.video_height = h;
                    s.update_res_ui();
                    s.update_meta_text();
                }
                if let Some(npts) = newest_pts {
                    s.newest_video_pts_sec = Some(npts);
                    s.update_delay();
                }
                let recv_ms = s.now_ms();
                let fpts_sec = pts / 90000.0;
                if s.arrivals.len() >= 10800 {
                    s.arrivals.pop_front();
                }
                s.arrivals.push_back((recv_ms, fpts_sec));
                s.decoded += 1;
                s.last_decoded_progress_ms = recv_ms;
                s.recover_pending_since_ms = 0.0;
                if s.decoded > s.tier1_decoded_at_recover {
                    s.tier1_recover_ms = 0.0;
                }
                s.decode_ms_sum += decode_ms;
                s.frames.push_back(FrameData {
                    y: yb,
                    u: ub,
                    v: vb,
                    w,
                    h,
                    cw,
                    ch,
                    pts_sec: fpts_sec,
                    decode_ms,
                });
                let cap = if s.mode == "live" {
                    match s.buffer_mode.as_str() {
                        "small" | "live-edge" => 16,
                        "medium" => 24,
                        _ => 32,
                    }
                } else {
                    40
                };
                while s.frames.len() > cap {
                    s.frames.pop_front();
                    s.dropped += 1;
                    s.dropped_overflow += 1;
                }
                if s.frames.len() > s.frame_queue_peak {
                    s.frame_queue_peak = s.frames.len();
                }
                if !s.armed
                    && (s.frames.len() >= 4
                        || ((s.buffer_mode == "small" || s.buffer_mode == "live-edge")
                            && s.now_ms() - s.started_at_ms > 2000.0))
                {
                    s.arm();
                }
            }
            "buffer" => {
                let bsec = Reflect::get(&d, &"bufferedSec".into())
                    .ok()
                    .and_then(|v| v.as_f64())
                    .unwrap_or(0.0);
                let buffering = Reflect::get(&d, &"buffering".into())
                    .ok()
                    .and_then(|v| v.as_bool())
                    .unwrap_or(false);
                let newest_pts = Reflect::get(&d, &"newestVideoPtsSec".into())
                    .ok()
                    .and_then(|v| v.as_f64());
                let mut s = st_msg.borrow_mut();
                let was_buffering = s.buffering;
                s.buffered_sec = bsec;
                s.buffering = buffering;
                if was_buffering && !buffering {
                    let now_ts = s.now_ms();
                    s.last_decoded_progress_ms = now_ts;
                    s.last_displayed_progress_ms = now_ts;
                }
                if let Some(npts) = newest_pts {
                    s.newest_video_pts_sec = Some(npts);
                    s.update_delay();
                }
                if !s.armed && s.buffering {
                    let msg = if s.mode == "live" && s.target_delay_sec > 0.0 {
                        format!("BUFFERING {:.1}/{:.1}s", bsec, s.target_delay_sec)
                    } else {
                        "BUFFERING".to_string()
                    };
                    s.set_status(&msg, "warn");
                }
            }
            "audio" => {
                let samples = Reflect::get(&d, &"samples".into()).ok().and_then(|v| v.as_f64()).unwrap_or(0.0) as u32;
                let channels = Reflect::get(&d, &"channels".into()).ok().and_then(|v| v.as_f64()).unwrap_or(1.0) as u32;
                let rate = Reflect::get(&d, &"rate".into()).ok().and_then(|v| v.as_f64()).unwrap_or(48000.0) as u32;
                let pts = Reflect::get(&d, &"pts".into()).ok().and_then(|v| v.as_f64()).unwrap_or(0.0);
                let pcm = Float32Array::new(&Reflect::get(&d, &"pcm".into()).unwrap()).to_vec();
                let msg = AudioMsg {
                    pcm,
                    samples,
                    channels,
                    rate,
                    pts_sec: pts / 90000.0,
                };
                st_msg.borrow_mut().push_decoded_audio(msg);
            }
            "audio-aac" => {
                let rate = Reflect::get(&d, &"rate".into()).ok().and_then(|v| v.as_f64()).unwrap_or(48000.0) as u32;
                let channels = Reflect::get(&d, &"channels".into()).ok().and_then(|v| v.as_f64()).unwrap_or(2.0) as u32;
                let pts = Reflect::get(&d, &"pts".into()).ok().and_then(|v| v.as_f64()).unwrap_or(0.0);
                let data_u8 = Uint8Array::new(&Reflect::get(&d, &"data".into()).unwrap());
                let asc_u8 = Uint8Array::new(&Reflect::get(&d, &"asc".into()).unwrap());

                let mut s = st_msg.borrow_mut();
                if s.audio_path != "webcodecs" {
                    return;
                }
                if s.audio_decoder.is_none() {
                    let st_out = st_msg.clone();
                    let on_out = Closure::wrap(Box::new(move |ad: AudioData| {
                        let n = ad.number_of_frames();
                        let ch = ad.number_of_channels();
                        let sr = ad.sample_rate();
                        let pts_sec = ad.timestamp() / 1_000_000.0;
                        let nu = n as usize;
                        let chu = ch as usize;
                        let mut pcm = vec![0.0f32; nu * chu];
                        let plane = Float32Array::new_with_length(n);
                        let mut tmp = vec![0.0f32; nu];
                        let mut ok = true;
                        for k in 0..chu {
                            let opts = Object::new();
                            let _ = Reflect::set(&opts, &"planeIndex".into(), &(k as u32).into());
                            let _ = Reflect::set(&opts, &"format".into(), &"f32-planar".into());
                            if ad.copy_to(&plane, &opts).is_err() {
                                ok = false;
                                break;
                            }
                            plane.copy_to(&mut tmp);
                            for i in 0..nu {
                                pcm[i * chu + k] = tmp[i];
                            }
                        }
                        ad.close();
                        if ok {
                            st_out.borrow_mut().push_decoded_audio(AudioMsg {
                                pcm,
                                samples: n,
                                channels: ch,
                                rate: sr,
                                pts_sec,
                            });
                        }
                    }) as Box<dyn FnMut(AudioData)>);

                    let st_err = st_msg.clone();
                    let on_err = Closure::wrap(Box::new(move |err: JsValue| {
                        st_err
                            .borrow_mut()
                            .fallback_to_ffmpeg_audio(&format!("{:?}", err));
                    }) as Box<dyn FnMut(JsValue)>);

                    let init = Object::new();
                    let _ = Reflect::set(&init, &"output".into(), on_out.as_ref());
                    let _ = Reflect::set(&init, &"error".into(), on_err.as_ref());
                    on_out.forget();
                    on_err.forget();

                    match AudioDecoder::new(&init) {
                        Ok(dec) => s.audio_decoder = Some(dec),
                        Err(e) => {
                            s.fallback_to_ffmpeg_audio(&format!("AudioDecoder::new failed: {:?}", e));
                            return;
                        }
                    }
                }

                if !s.wc_configured || s.wc_rate != rate || s.wc_channels != channels {
                    let cfg = Object::new();
                    let _ = Reflect::set(&cfg, &"codec".into(), &"mp4a.40.2".into());
                    let _ = Reflect::set(&cfg, &"sampleRate".into(), &rate.into());
                    let _ = Reflect::set(&cfg, &"numberOfChannels".into(), &channels.into());
                    let _ = Reflect::set(&cfg, &"description".into(), &asc_u8);
                    let res = s.audio_decoder.as_ref().unwrap().configure(&cfg);
                    if let Err(e) = res {
                        s.fallback_to_ffmpeg_audio(&format!("configure failed: {:?}", e));
                        return;
                    }
                    s.wc_configured = true;
                    s.wc_rate = rate;
                    s.wc_channels = channels;
                }

                let chunk_init = Object::new();
                let ts_us = ((pts / 90000.0) * 1_000_000.0).round();
                let _ = Reflect::set(&chunk_init, &"type".into(), &"key".into());
                let _ = Reflect::set(&chunk_init, &"timestamp".into(), &ts_us.into());
                let _ = Reflect::set(&chunk_init, &"data".into(), &data_u8);
                match EncodedAudioChunk::new(&chunk_init) {
                    Ok(chunk) => {
                        if let Some(dec) = &s.audio_decoder {
                            if dec.state() != "configured" {
                                s.fallback_to_ffmpeg_audio("decoder not configured");
                                return;
                            }
                            if let Err(e) = dec.decode(&chunk) {
                                s.fallback_to_ffmpeg_audio(&format!("decode failed: {:?}", e));
                            }
                        }
                    }
                    Err(e) => {
                        s.fallback_to_ffmpeg_audio(&format!("EncodedAudioChunk::new failed: {:?}", e));
                    }
                }
            }
            "streams" => {
                let pnum = Reflect::get(&d, &"programNumber".into())
                    .ok()
                    .and_then(|v| v.as_f64())
                    .unwrap_or(0.0) as u32;
                let vpid = Reflect::get(&d, &"videoPid".into())
                    .ok()
                    .and_then(|v| v.as_f64())
                    .unwrap_or(0.0) as u32;
                let apid = Reflect::get(&d, &"audioPid".into())
                    .ok()
                    .and_then(|v| v.as_f64())
                    .unwrap_or(0.0) as u32;
                let mut s = st_msg.borrow_mut();
                s.program_number = pnum;
                s.video_pid = vpid;
                s.audio_pid = apid;
            }
            "video-meta" => {
                let w = Reflect::get(&d, &"width".into()).ok().and_then(|v| v.as_f64()).unwrap_or(0.0) as u32;
                let h = Reflect::get(&d, &"height".into()).ok().and_then(|v| v.as_f64()).unwrap_or(0.0) as u32;
                let fps = Reflect::get(&d, &"fps".into()).ok().and_then(|v| v.as_f64()).unwrap_or(25.0);
                let mut s = st_msg.borrow_mut();
                s.stream_width = w;
                s.stream_height = h;
                s.stream_fps = fps;
                s.update_meta_text();
            }
            "resync" => {
                let mut s = st_msg.borrow_mut();
                s.recover_pending_since_ms = 0.0;
                let w_resyncs = Reflect::get(&d, &"resyncs".into())
                    .ok()
                    .and_then(|v| v.as_f64())
                    .unwrap_or(0.0) as u64;
                if w_resyncs > 0 {
                    s.resyncs = s.resyncs.max(s.worker_resync_offset + w_resyncs);
                } else {
                    s.resyncs += 1;
                    s.worker_resync_offset = s.resyncs;
                }
                s.gop_drops = Reflect::get(&d, &"gopDrops".into())
                    .ok()
                    .and_then(|v| v.as_f64())
                    .unwrap_or(s.gop_drops as f64) as u64;
            }
            "pts-reset" => {
                let mut s = st_msg.borrow_mut();
                if s.started {
                    s.reset_playback_clock_queues();
                }
            }
            "buffer-rebuffer" => {
                let mut s = st_msg.borrow_mut();
                if s.started {
                    s.reset_playback_clock_queues();
                    s.set_status("BUFFERING", "warn");
                    let now_ts = s.now_ms();
                    s.publish_stats(now_ts);
                }
            }
            "reconnecting" => {
                let mut s = st_msg.borrow_mut();
                if s.mode == "live" && s.started {
                    if let Some(dec) = s.audio_decoder.take() {
                        let _ = dec.close();
                    }
                    s.wc_configured = false;
                    s.wc_rate = 0;
                    s.wc_channels = 0;
                    s.audio_started = false;
                    s.audio_start_ctx = 0.0;
                    s.first_audio_pts = 0.0;
                    s.audio_next = 0.0;
                    s.pending_audio.clear();
                    s.av_offset_ms = None;
                    s.video_start_ms = 0.0;
                    s.first_video_pts = 0.0;
                    s.frames.clear();
                    s.last_pts_sec = 0.0;
                    s.newest_video_pts_sec = None;
                    s.displayed_pts_sec = None;
                    s.delay_sec = 0.0;
                    s.buffered_sec = 0.0;
                    s.armed = false;
                    s.playing = false;
                    s.eof = false;
                    s.buffering = false;
                    s.est_anchor_ctx = 0.0;
                    s.est_anchor_perf_ms = 0.0;
                    s.est_anchored = false;
                    s.last_obs_ctx = 0.0;
                    s.last_raw_clock_step_ms = 0.0;
                    s.last_clock_est_err_ms = 0.0;
                    s.video_in_flight = 10;
                    let now_ts = s.now_ms();
                    s.last_video_frame_ms = now_ts;
                    s.last_decoded_progress_ms = now_ts;
                    s.last_displayed_progress_ms = now_ts;
                    s.recover_pending_since_ms = 0.0;
                    s.program_number = 0;
                    s.video_pid = 0;
                    s.audio_pid = 0;
                    s.set_status("RECONNECTING", "warn");
                    let now = s.now_ms();
                    s.publish_stats(now);
                }
            }
            "eof" => {
                let mut s = st_msg.borrow_mut();
                s.eof = true;
                if s.frames.is_empty() {
                    s.set_status("ENDED", "");
                } else {
                    s.set_status("DRAINING", "");
                }
            }
            "error" => {
                let msg = Reflect::get(&d, &"message".into())
                    .ok()
                    .and_then(|v| v.as_string())
                    .unwrap_or_else(|| "worker error".to_string());
                st_msg.borrow_mut().show_error(&msg);
            }
            _ => {}
        }
    }) as Box<dyn FnMut(MessageEvent)>);

    worker.set_onmessage(Some(onmsg.as_ref().unchecked_ref()));
    onmsg.forget();

    let (start_raf, start_poll) = {
        let mut s = st.borrow_mut();
        s.worker = Some(worker);
        let sr = !s.raf_running;
        if sr {
            s.raf_running = true;
        }
        let sp = s.mode == "live" && !s.poll_running;
        if sp {
            s.poll_running = true;
        }
        (sr, sp)
    };
    if start_raf {
        start_raf_loop(st.clone());
    }

    if start_poll {
        let st_poll = st.clone();
        spawn_local(async move {
            poll_live_once(st_poll).await;
        });
        let win = st.borrow().window.clone();
        let st_int = st.clone();
        let cb = Closure::wrap(Box::new(move || {
            let st_p = st_int.clone();
            spawn_local(async move {
                poll_live_once(st_p).await;
            });
        }) as Box<dyn FnMut()>);
        let _ = win.set_interval_with_callback_and_timeout_and_arguments_0(
            cb.as_ref().unchecked_ref(),
            15_000,
        );
        cb.forget();
    }
}

thread_local! {
    static PLAYER_STATE: RefCell<Option<Rc<RefCell<PlayerState>>>> = RefCell::new(None);
}

fn pairs_to_js(buf: &VecDeque<(f64, f64)>) -> js_sys::Array {
    let arr = js_sys::Array::new_with_length(buf.len() as u32);
    for (i, &(a, b)) in buf.iter().enumerate() {
        let pair = js_sys::Array::new_with_length(2);
        pair.set(0, a.into());
        pair.set(1, b.into());
        arr.set(i as u32, pair.into());
    }
    arr
}

#[wasm_bindgen]
pub fn get_player_traces() -> JsValue {
    let obj = Object::new();
    PLAYER_STATE.with(|slot| {
        if let Some(st) = slot.borrow().as_ref() {
            let s = st.borrow();
            let _ = Reflect::set(&obj, &"clockTrace".into(), &pairs_to_js(&s.clock_trace));
            let _ = Reflect::set(&obj, &"arrivals".into(), &pairs_to_js(&s.arrivals));
            let _ = Reflect::set(&obj, &"dropEvents".into(), &pairs_to_js(&s.drop_events));
        } else {
            let _ = Reflect::set(&obj, &"clockTrace".into(), &js_sys::Array::new());
            let _ = Reflect::set(&obj, &"arrivals".into(), &js_sys::Array::new());
            let _ = Reflect::set(&obj, &"dropEvents".into(), &js_sys::Array::new());
        }
    });
    obj.into()
}

fn normalize_buffer_preset(raw: Option<&str>, liveedge: Option<&str>) -> String {
    if liveedge == Some("1")
        || matches!(raw, Some("live") | Some("live-edge") | Some("small"))
    {
        "small".to_string()
    } else if raw == Some("medium") {
        "medium".to_string()
    } else {
        "big".to_string()
    }
}

fn buffer_preset_delay(preset: &str) -> f64 {
    match preset {
        "small" | "live-edge" => 1.2,
        "medium" => 2.5,
        _ => 5.0,
    }
}

#[wasm_bindgen]
pub fn start_playback_js() {
    PLAYER_STATE.with(|slot| {
        if let Some(st) = slot.borrow().as_ref().cloned() {
            start_playback(st);
        }
    });
}

#[wasm_bindgen]
pub fn prepare_cross_mux_switch(service_id: u32) {
    let sid = if service_id > 0 && service_id <= u16::MAX as u32 {
        Some(service_id as u16)
    } else {
        None
    };
    PLAYER_STATE.with(|slot| {
        if let Some(st) = slot.borrow().as_ref() {
            let mut s = st.borrow_mut();
            s.service_id = sid;
            if let Some(n) = sid {
                s.program_number = u32::from(n);
            }
            if s.started {
                s.reset_playback_clock_queues();
                s.set_status("CONNECTING", "warn");
                if let Some(w) = &s.worker {
                    let msg = Object::new();
                    let _ = Reflect::set(&msg, &"type".into(), &"prepare-tune".into());
                    let _ = Reflect::set(
                        &msg,
                        &"serviceId".into(),
                        &(sid.unwrap_or(0) as f64).into(),
                    );
                    let _ = w.post_message(&msg);
                }
                let now = s.now_ms();
                s.publish_stats(now);
            }
        }
    });
}

#[wasm_bindgen]
pub fn complete_cross_mux_switch(service_id: u32) {
    let sid = if service_id > 0 && service_id <= u16::MAX as u32 {
        Some(service_id as u16)
    } else {
        None
    };
    PLAYER_STATE.with(|slot| {
        if let Some(st) = slot.borrow().as_ref() {
            let mut s = st.borrow_mut();
            s.service_id = sid;
            if let Some(n) = sid {
                s.program_number = u32::from(n);
            }
            if s.started {
                if let Some(w) = &s.worker {
                    let msg = Object::new();
                    let _ = Reflect::set(&msg, &"type".into(), &"resume-tune".into());
                    let _ = Reflect::set(
                        &msg,
                        &"serviceId".into(),
                        &(sid.unwrap_or(0) as f64).into(),
                    );
                    let _ = w.post_message(&msg);
                }
            }
        }
    });
}

#[wasm_bindgen]
pub fn set_service(service_id: u32) {
    let sid = if service_id > 0 && service_id <= u16::MAX as u32 {
        Some(service_id as u16)
    } else {
        None
    };
    PLAYER_STATE.with(|slot| {
        if let Some(st) = slot.borrow().as_ref() {
            let mut s = st.borrow_mut();
            let changed = s.service_id != sid;
            s.service_id = sid;
            if let Some(n) = sid {
                s.program_number = u32::from(n);
            }
            if s.started && changed {
                s.reset_playback_clock_queues();
                s.set_status("BUFFERING", "warn");
                if let Some(w) = &s.worker {
                    let msg = Object::new();
                    let _ = Reflect::set(&msg, &"type".into(), &"set-service".into());
                    let _ = Reflect::set(
                        &msg,
                        &"serviceId".into(),
                        &(sid.unwrap_or(0) as f64).into(),
                    );
                    let _ = w.post_message(&msg);
                }
            }
        }
    });
}

#[wasm_bindgen]
pub fn set_buffer_preset(preset: &str) {
    let norm = normalize_buffer_preset(Some(preset), None);
    let delay = buffer_preset_delay(&norm);
    PLAYER_STATE.with(|slot| {
        if let Some(st) = slot.borrow().as_ref() {
            let mut s = st.borrow_mut();
            s.buffer_mode = norm.clone();
            s.target_delay_sec = delay;
            if let Some(w) = &s.worker {
                let msg = Object::new();
                let _ = Reflect::set(&msg, &"type".into(), &"set-buffer".into());
                let _ = Reflect::set(&msg, &"bufferMode".into(), &s.buffer_mode.as_str().into());
                let _ = Reflect::set(&msg, &"targetDelaySec".into(), &s.target_delay_sec.into());
                if let Some(sid) = s.service_id {
                    let _ = Reflect::set(&msg, &"serviceId".into(), &(sid as f64).into());
                }
                let _ = w.post_message(&msg);
            }
            let now = s.now_ms();
            s.publish_stats(now);
        }
    });
}

#[wasm_bindgen]
pub fn audio_state() -> JsValue {
    let obj = Object::new();
    PLAYER_STATE.with(|slot| {
        if let Some(st) = slot.borrow().as_ref() {
            let s = st.borrow();
            let ctx_state = match &s.audio_ctx {
                Some(ctx) => match ctx.state() {
                    web_sys::AudioContextState::Running => "running",
                    web_sys::AudioContextState::Suspended => "suspended",
                    web_sys::AudioContextState::Closed => "closed",
                    _ => "unknown",
                },
                None => "none",
            };
            let dec_state = match &s.audio_decoder {
                Some(dec) => dec.state(),
                None => "none".to_string(),
            };
            let _ = Reflect::set(&obj, &"ctxState".into(), &ctx_state.into());
            let _ = Reflect::set(&obj, &"audioPath".into(), &s.audio_path.as_str().into());
            let _ = Reflect::set(&obj, &"decoderState".into(), &dec_state.into());
            let _ = Reflect::set(&obj, &"muted".into(), &s.muted.into());
            let _ = Reflect::set(&obj, &"audioFrames".into(), &(s.audio_frames as f64).into());
            let _ = Reflect::set(&obj, &"started".into(), &s.started.into());
        } else {
            let _ = Reflect::set(&obj, &"ctxState".into(), &"none".into());
            let _ = Reflect::set(&obj, &"audioPath".into(), &"none".into());
            let _ = Reflect::set(&obj, &"decoderState".into(), &"none".into());
            let _ = Reflect::set(&obj, &"muted".into(), &false.into());
            let _ = Reflect::set(&obj, &"audioFrames".into(), &0.0.into());
            let _ = Reflect::set(&obj, &"started".into(), &false.into());
        }
    });
    obj.into()
}

#[wasm_bindgen]
pub fn resume_audio() -> bool {
    let mut resumed = false;
    PLAYER_STATE.with(|slot| {
        if let Some(st) = slot.borrow().as_ref() {
            let mut s = st.borrow_mut();
            if let Some(ctx) = &s.audio_ctx {
                if ctx.state() != web_sys::AudioContextState::Running {
                    let _ = ctx.resume();
                    let now = ctx.current_time();
                    if s.audio_started && s.audio_next > now + 1.0 {
                        s.audio_next = now + 0.05;
                    }
                    resumed = true;
                }
            }
            if s.started && s.audio_path == "webcodecs" {
                let dec_bad = match &s.audio_decoder {
                    Some(dec) => dec.state() == "closed",
                    None => s.wc_configured,
                };
                if dec_bad {
                    if let Some(dec) = s.audio_decoder.take() {
                        let _ = dec.close();
                    }
                    s.wc_configured = false;
                    s.wc_rate = 0;
                    s.wc_channels = 0;
                    resumed = true;
                }
            }
        }
    });
    resumed
}

#[wasm_bindgen]
pub fn stop_playback() {
    PLAYER_STATE.with(|slot| {
        if let Some(st) = slot.borrow().as_ref() {
            let mut s = st.borrow_mut();
            if s.started {
                s.stop_for_restart();
                if let Some(btn) = s.doc.get_element_by_id("start") {
                    let _ = btn.remove_attribute("style");
                }
                s.set_status("STOPPED", "");
                s.publish_stats(0.0);
            }
        }
    });
}

#[wasm_bindgen]
pub fn main_start() {
    let window = web_sys::window().expect("window");
    let doc = window.document().expect("document");
    let canvas: HtmlCanvasElement = doc
        .get_element_by_id("video")
        .expect("#video")
        .unchecked_into();
    let search = window.location().search().unwrap_or_default();
    let params = UrlSearchParams::new_with_str(&search).ok();
    let file_param = params.as_ref().and_then(|p| p.get("file"));
    let mode_param = params.as_ref().and_then(|p| p.get("mode"));
    let buf_param = params.as_ref().and_then(|p| p.get("buffer"));
    let liveedge_param = params.as_ref().and_then(|p| p.get("liveedge"));
    let delay_param = params.as_ref().and_then(|p| p.get("delay"));
    let res_param = params.as_ref().and_then(|p| p.get("res"));

    let res_mode = match res_param
        .as_deref()
        .map(|s| s.to_ascii_lowercase())
        .as_deref()
    {
        Some("half") => "half".to_string(),
        Some("720p") => "720p".to_string(),
        _ => "hd".to_string(),
    };

    let sr = get_sr_renderer(&window);
    let sr_active = sr.is_some();

    let (init_w, init_h) = match res_mode.as_str() {
        "half" if sr_active => (1440, 1080),
        "half" => (720, 540),
        "720p" => (1280, 720),
        _ => (1440, 1080),
    };
    canvas.set_width(init_w);
    canvas.set_height(init_h);

    let gl = if sr_active {
        None
    } else {
        GlRenderer::new(&canvas).ok()
    };
    if let Some(el) = doc.get_element_by_id("renderer") {
        el.set_text_content(Some(if sr_active {
            "WebGPU FSRCNN-s 2x (Rust glue + MT core)"
        } else if gl.is_some() {
            "WebGL YUV shader (Rust glue + MT core)"
        } else {
            "WebGL unavailable"
        }));
    }

    let buffer_mode = normalize_buffer_preset(buf_param.as_deref(), liveedge_param.as_deref());

    let target_delay_sec = delay_param
        .as_deref()
        .and_then(|s| s.parse::<f64>().ok())
        .filter(|v| v.is_finite())
        .unwrap_or_else(|| buffer_preset_delay(&buffer_mode))
        .clamp(0.0, 15.0);

    let (mode, file_url) = if let Some(f) = file_param {
        ("file".to_string(), f)
    } else if mode_param.as_deref() == Some("file") {
        ("file".to_string(), "demo.ts".to_string())
    } else {
        ("live".to_string(), "stream.ts?trim=1".to_string())
    };

    let audio_param = params.as_ref().and_then(|p| p.get("audio"));
    let audio_path = if audio_param.as_deref() == Some("ffmpeg") {
        "ffmpeg".to_string()
    } else if webcodecs_audio_available(&window) {
        "webcodecs".to_string()
    } else {
        "ffmpeg".to_string()
    };

    let clock_step_ms = params
        .as_ref()
        .and_then(|p| p.get("clockstep"))
        .and_then(|s| s.parse::<f64>().ok())
        .filter(|v| v.is_finite() && *v > 0.0)
        .unwrap_or(0.0);
    let clock_fix_enabled = params
        .as_ref()
        .and_then(|p| p.get("clockfix"))
        .map(|s| s.to_ascii_lowercase() != "off")
        .unwrap_or(true);

    let st = Rc::new(RefCell::new(PlayerState {
        window: window.clone(),
        doc: doc.clone(),
        canvas,
        gl,
        sr,
        sr_active,
        worker: None,
        mode: mode.clone(),
        res_mode,
        buffer_mode,
        target_delay_sec,
        file_url,
        buffered_sec: 0.0,
        delay_sec: 0.0,
        newest_video_pts_sec: None,
        displayed_pts_sec: None,
        buffering: false,
        state_str: "IDLE".to_string(),
        started: false,
        armed: false,
        playing: false,
        eof: false,
        error: None,
        started_at_ms: 0.0,
        first_frame_ms: None,
        audio_ctx: None,
        gain: None,
        muted: false,
        audio_started: false,
        audio_start_ctx: 0.0,
        first_audio_pts: 0.0,
        audio_next: 0.0,
        pending_audio: VecDeque::new(),
        audio_path,
        audio_decoder: None,
        wc_configured: false,
        wc_rate: 0,
        wc_channels: 0,
        av_offset_ms: None,
        video_start_ms: 0.0,
        first_video_pts: 0.0,
        frames: VecDeque::new(),
        last_pts_sec: 0.0,
        decoded: 0,
        displayed: 0,
        dropped: 0,
        dropped_late: 0,
        dropped_overflow: 0,
        raf_count: 0,
        raf_last_ms: 0.0,
        raf_max_gap_ms: 0.0,
        tick_count: 0,
        tick_max_ms: 0.0,
        tick_last_ms: 0.0,
        frame_queue_peak: 0,
        clock_trace: VecDeque::with_capacity(10800),
        arrivals: VecDeque::with_capacity(10800),
        drop_events: VecDeque::with_capacity(3600),
        clock_step_ms,
        clock_fix_enabled,
        est_anchor_ctx: 0.0,
        est_anchor_perf_ms: 0.0,
        est_anchored: false,
        last_obs_ctx: 0.0,
        last_raw_clock_step_ms: 0.0,
        last_clock_est_err_ms: 0.0,
        video_in_flight: 0,
        last_video_frame_ms: 0.0,
        last_decoded_progress_ms: 0.0,
        last_displayed_progress_ms: 0.0,
        last_recover_ms: 0.0,
        recover_pending_since_ms: 0.0,
        tier1_recover_ms: 0.0,
        tier1_decoded_at_recover: 0,
        trickle_window_start_ms: 0.0,
        trickle_start_displayed: 0,
        trickle_start_underruns: 0,
        last_trickle_recover_ms: 0.0,
        trickle_recoveries: 0,
        need_worker_respawn: false,
        service_id: params
            .as_ref()
            .and_then(|p| p.get("sid"))
            .and_then(|s| s.parse::<u16>().ok())
            .filter(|&v| v > 0),
        decode_ms_sum: 0.0,
        render_ms_sum: 0.0,
        last_render_ms: 0.0,
        audio_frames: 0,
        audio_underruns: 0,
        resyncs: 0,
        worker_resync_offset: 0,
        gop_drops: 0,
        draw_times: VecDeque::new(),
        last_hud_ms: 0.0,
        video_width: 0,
        video_height: 0,
        stream_width: 0,
        stream_height: 0,
        stream_fps: 29.97,
        raf_running: false,
        poll_running: false,
        program_number: 0,
        video_pid: 0,
        audio_pid: 0,
        station: String::new(),
        title: String::new(),
    }));
    st.borrow().update_res_ui();
    st.borrow().publish_stats(0.0);
    PLAYER_STATE.with(|slot| {
        *slot.borrow_mut() = Some(st.clone());
    });

    if let Some(btn) = doc.get_element_by_id("start") {
        let st_c = st.clone();
        let cb = Closure::wrap(Box::new(move || {
            start_playback(st_c.clone());
        }) as Box<dyn FnMut()>);
        let btn_el: HtmlButtonElement = btn.unchecked_into();
        btn_el.set_onclick(Some(cb.as_ref().unchecked_ref()));
        cb.forget();
    }

    if let Some(btn) = doc.get_element_by_id("mute") {
        let st_c = st.clone();
        let btn_el: HtmlButtonElement = btn.unchecked_into();
        let btn_text_el: Element = btn_el.clone().unchecked_into();
        let cb = Closure::wrap(Box::new(move || {
            let mut s = st_c.borrow_mut();
            s.muted = !s.muted;
            if let Some(ctx) = &s.audio_ctx {
                if ctx.state() != web_sys::AudioContextState::Running {
                    let _ = ctx.resume();
                }
            }
            if let Some(g) = &s.gain {
                g.gain().set_value(if s.muted { 0.0 } else { 0.9 });
            }
            btn_text_el.set_text_content(Some(if s.muted { "UNMUTE" } else { "MUTE" }));
        }) as Box<dyn FnMut()>);
        btn_el.set_onclick(Some(cb.as_ref().unchecked_ref()));
        cb.forget();
    }

    if let Some(btn) = doc.get_element_by_id("mode-live") {
        let st_c = st.clone();
        let cb = Closure::wrap(Box::new(move || {
            let mut s = st_c.borrow_mut();
            if !s.started {
                s.mode = "live".to_string();
                s.publish_stats(0.0);
            }
        }) as Box<dyn FnMut()>);
        let btn_el: HtmlButtonElement = btn.unchecked_into();
        btn_el.set_onclick(Some(cb.as_ref().unchecked_ref()));
        cb.forget();
    }

    if let Some(btn) = doc.get_element_by_id("mode-file") {
        let st_c = st.clone();
        let cb = Closure::wrap(Box::new(move || {
            let mut s = st_c.borrow_mut();
            if s.started {
                s.stop_for_restart();
                if let Some(btn) = s.doc.get_element_by_id("start") {
                    let _ = btn.remove_attribute("style");
                }
                s.set_status("IDLE", "");
            }
            s.mode = "file".to_string();
            if s.file_url == "stream.ts" {
                s.file_url = "demo.ts".to_string();
            }
            s.publish_stats(0.0);
        }) as Box<dyn FnMut()>);
        let btn_el: HtmlButtonElement = btn.unchecked_into();
        btn_el.set_onclick(Some(cb.as_ref().unchecked_ref()));
        cb.forget();
    }

    if let Some(btn) = doc.get_element_by_id("res-toggle") {
        let st_c = st.clone();
        let cb = Closure::wrap(Box::new(move || {
            let was_started = {
                let mut s = st_c.borrow_mut();
                s.res_mode = match s.res_mode.as_str() {
                    "hd" => "720p".to_string(),
                    "720p" => "half".to_string(),
                    _ => "hd".to_string(),
                };
                let (cw, ch) = match s.res_mode.as_str() {
                    "720p" => (1280, 720),
                    "half" if s.sr_active => (1440, 1080),
                    "half" => (720, 540),
                    _ => (1440, 1080),
                };
                s.canvas.set_width(cw);
                s.canvas.set_height(ch);
                let started = s.started;
                if started {
                    s.stop_for_restart();
                }
                s.update_res_ui();
                s.publish_stats(0.0);
                started
            };
            if was_started {
                start_playback(st_c.clone());
            }
        }) as Box<dyn FnMut()>);
        let btn_el: HtmlButtonElement = btn.unchecked_into();
        btn_el.set_onclick(Some(cb.as_ref().unchecked_ref()));
        cb.forget();
    }
}

#[cfg(test)]
mod tests {
    use super::{plan_audio_schedule, should_trigger_trickle_recover};

    #[test]
    fn audio_underrun_reanchors_media_clock_without_drift() {
        // Initial start when audioCtxTime is already 20.18s (IPHONE-AUDIO shape)
        let p0 = plan_audio_schedule(false, 0.0, 0.0, 0.0, 20.18, 100.0, 0.021333);
        assert!(!p0.underrun);
        assert!((p0.when - 20.38).abs() < 1e-9);
        assert!((p0.new_start_ctx - 20.38).abs() < 1e-9);
        assert!((p0.new_first_pts - 100.0).abs() < 1e-9);

        // Normal contiguous frame: anchor stays unchanged
        let p1 = plan_audio_schedule(
            true,
            p0.new_start_ctx,
            p0.new_first_pts,
            p0.new_audio_next,
            20.20,
            100.021333,
            0.021333,
        );
        assert!(!p1.underrun);
        assert!((p1.new_start_ctx - p0.new_start_ctx).abs() < 1e-9);
        assert!((p1.new_first_pts - p0.new_first_pts).abs() < 1e-9);

        // Underrun gap: now jumps 1.5s past audio_next; media_clock must re-anchor to m.pts_sec at when
        let gap_now = p1.new_audio_next + 1.5;
        let m_pts = 100.042666;
        let p2 = plan_audio_schedule(
            true,
            p1.new_start_ctx,
            p1.new_first_pts,
            p1.new_audio_next,
            gap_now,
            m_pts,
            0.021333,
        );
        assert!(p2.underrun);
        assert!((p2.when - (gap_now + 0.05)).abs() < 1e-9);
        assert!((p2.new_start_ctx - p2.when).abs() < 1e-9);
        assert!((p2.new_first_pts - m_pts).abs() < 1e-9);
        // At ctx_time == p2.when, media_clock() == new_first_pts + (when - new_start_ctx) == m_pts (0 drift)
        let media_clock_at_when = p2.new_first_pts + (p2.when - p2.new_start_ctx);
        assert!((media_clock_at_when - m_pts).abs() < 1e-9);
    }

    #[test]
    fn trickle_supervision_triggers_with_cooldown_and_ignores_normal_fps() {
        // Normal 28 fps with 0 underruns does NOT trigger
        assert!(!should_trigger_trickle_recover(6000.0, 168, 0.1, 0, 20000.0));
        // Transient 1s dip inside 6s window (24 fps avg) does NOT trigger
        assert!(!should_trigger_trickle_recover(6000.0, 144, 0.2, 6, 20000.0));
        // Short window (<6s) does NOT trigger
        assert!(!should_trigger_trickle_recover(3000.0, 20, 0.0, 10, 20000.0));
        // Sustained trickle (8 fps, buf=0.05, +12 underruns over 6s) triggers when cooldown elapsed
        assert!(should_trigger_trickle_recover(6000.0, 48, 0.05, 12, 16000.0));
        // Same trickle inside 15s cooldown does NOT thrash
        assert!(!should_trigger_trickle_recover(6000.0, 48, 0.05, 12, 8000.0));
    }
}
