use js_sys::{Float32Array, Uint8Array};
use wasm_bindgen::prelude::*;

/// Extern bindings to the Emscripten-compiled FFmpeg 6.1.2 core (`mpeg2core-mt.js` or `mpeg2core.js`).
#[wasm_bindgen]
extern "C" {
    pub type Mpeg2Core;

    #[wasm_bindgen(method, js_name = "_malloc")]
    pub fn malloc(this: &Mpeg2Core, size: i32) -> i32;

    #[wasm_bindgen(method, js_name = "_free")]
    pub fn free(this: &Mpeg2Core, ptr: i32);

    #[wasm_bindgen(method, js_name = "_w_init_video")]
    pub fn w_init_video(this: &Mpeg2Core, codec_id: i32) -> i32;

    #[wasm_bindgen(method, js_name = "_w_init_video_ex")]
    pub fn w_init_video_ex(this: &Mpeg2Core, codec_id: i32, lowres: i32) -> i32;

    #[wasm_bindgen(method, js_name = "_w_send_video")]
    pub fn w_send_video(this: &Mpeg2Core, data: i32, len: i32, pts: i32, dts: i32) -> i32;

    #[wasm_bindgen(method, js_name = "_w_receive_video")]
    pub fn w_receive_video(this: &Mpeg2Core) -> i32;

    #[wasm_bindgen(method, js_name = "_w_drain_video")]
    pub fn w_drain_video(this: &Mpeg2Core) -> i32;

    #[wasm_bindgen(method, js_name = "_w_video_width")]
    pub fn w_video_width(this: &Mpeg2Core) -> i32;

    #[wasm_bindgen(method, js_name = "_w_video_height")]
    pub fn w_video_height(this: &Mpeg2Core) -> i32;

    #[wasm_bindgen(method, js_name = "_w_video_format")]
    pub fn w_video_format(this: &Mpeg2Core) -> i32;

    #[wasm_bindgen(method, js_name = "_w_video_pts")]
    pub fn w_video_pts(this: &Mpeg2Core) -> i32;

    #[wasm_bindgen(method, js_name = "_w_video_interlaced")]
    pub fn w_video_interlaced(this: &Mpeg2Core) -> i32;

    #[wasm_bindgen(method, js_name = "_w_video_plane")]
    pub fn w_video_plane(this: &Mpeg2Core, i: i32) -> i32;

    #[wasm_bindgen(method, js_name = "_w_video_stride")]
    pub fn w_video_stride(this: &Mpeg2Core, i: i32) -> i32;

    #[wasm_bindgen(method, js_name = "_w_init_audio")]
    pub fn w_init_audio(this: &Mpeg2Core, profile: i32, sample_rate: i32, channels: i32) -> i32;

    #[wasm_bindgen(method, js_name = "_w_send_audio")]
    pub fn w_send_audio(this: &Mpeg2Core, data: i32, len: i32, pts: i32) -> i32;

    #[wasm_bindgen(method, js_name = "_w_receive_audio")]
    pub fn w_receive_audio(this: &Mpeg2Core) -> i32;

    #[wasm_bindgen(method, js_name = "_w_drain_audio")]
    pub fn w_drain_audio(this: &Mpeg2Core) -> i32;

    #[wasm_bindgen(method, js_name = "_w_audio_data")]
    pub fn w_audio_data(this: &Mpeg2Core) -> i32;

    #[wasm_bindgen(method, js_name = "_w_audio_samples")]
    pub fn w_audio_samples(this: &Mpeg2Core) -> i32;

    #[wasm_bindgen(method, js_name = "_w_audio_channels")]
    pub fn w_audio_channels(this: &Mpeg2Core) -> i32;

    #[wasm_bindgen(method, js_name = "_w_audio_rate")]
    pub fn w_audio_rate(this: &Mpeg2Core) -> i32;

    #[wasm_bindgen(method, js_name = "_w_audio_pts")]
    pub fn w_audio_pts(this: &Mpeg2Core) -> i32;

    #[wasm_bindgen(method, js_name = "_w_close")]
    pub fn w_close(this: &Mpeg2Core) -> i32;

    #[wasm_bindgen(method, getter, js_name = "HEAPU8")]
    pub fn heap_u8(this: &Mpeg2Core) -> Uint8Array;

    #[wasm_bindgen(method, getter, js_name = "HEAPF32")]
    pub fn heap_f32(this: &Mpeg2Core) -> Float32Array;
}
