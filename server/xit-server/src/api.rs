//! HTTP routes: request syntax to actor jobs to JSON, HTML, playlist or stream.
//!
//! The HTTP layer validates syntax only. Every state decision (initialised or
//! not, streaming or not) is made by the actor, which is the single writer of
//! stream lifecycle (`BRIEF-STEP2-M3.md`), except for the one atomic
//! registration the stream writer performs against the hub
//! (`BRIEF-STEP2-M4.md` amendment A4.2).
//!
//! [WATCHUI] `GET /` is the viewing screen. It loads one first-party static
//! asset, the vendored hls.js at `/assets/hls.min.js`; the asset is embedded in
//! the binary, so the server itself serves it and the page has no external
//! request or CDN reference. The raw transport stream stays at `/stream.ts`.

use crate::device::ActorClient;
use crate::device::DeviceFailure;
use crate::device::Job;
use crate::device::JobResult;
use crate::device::LockReport;
use crate::device::RequestError;
use crate::device::TuneReport;
use crate::device::INIT_TIMEOUT;
use crate::device::LOCK_TIMEOUT;
use crate::device::SCAN_START_TIMEOUT;
use crate::device::STREAM_TIMEOUT;
use crate::device::TUNE_TIMEOUT;
use crate::hls::{Hls, StartError};
use crate::http::{Method, Request};
use crate::json;
use crate::logging::Log;
use crate::pids::PidListError;
use crate::pids::PidSet;
use crate::recordings;
use crate::scan::{self, Target};
use crate::settings::EncoderSetting;
use crate::state::json_escape;
use crate::state::Band;
use crate::state::Shared;
use crate::stream::Hub;
use crate::ui;
use std::sync::Arc;
use std::time::Duration;

/// `GET /stream.m3u`: exactly three `\n`-terminated lines
/// (`BRIEF-STEP2-M4.md`, behaviour pins).
const PLAYLIST: &str = "#EXTM3U\n#EXTINF:-1,XIT-SQR100\n/stream.ts\n";

/// The content type of the browser page.
const HTML: &str = "text/html; charset=utf-8";
/// [WATCHUI] The content type of the vendored hls.js asset.
const JS: &str = "text/javascript; charset=utf-8";
/// The content type of the playlist (`PLAN-STEP2.md` section 5.3).
const M3U: &str = "audio/x-mpegurl; charset=utf-8";
/// The live HLS playlist's content type (RFC 8216 media type).
const HLS_M3U: &str = "application/vnd.apple.mpegurl";
/// One HLS media segment's content type.
const HLS_TS: &str = "video/mp2t";
/// [ENRICH] One stored service still.
const JPEG: &str = "image/jpeg";

/// The shared server context handed to every connection thread.
pub(crate) struct Api {
    pub(crate) state: Arc<Shared>,
    pub(crate) device: ActorClient,
    pub(crate) hub: Arc<Hub>,
    /// The transcode + HLS stage. It is inert until `--hls-cmd` is configured
    /// and a playlist request arrives.
    pub(crate) hls: Arc<Hls>,
    pub(crate) read_chunk: usize,
    pub(crate) log: Log,
}

/// One response before it is written to the socket.
pub(crate) enum ApiReply {
    /// A JSON body with the given HTTP status.
    Json { status: u16, body: String },
    /// A fixed body with its own content type (the page, the playlist).
    Body {
        status: u16,
        content_type: &'static str,
        body: &'static str,
    },
    /// [WATCHUI] One embedded static asset (the vendored hls.js), borrowed
    /// from the binary so serving it copies no buffer.
    Bytes {
        status: u16,
        content_type: &'static str,
        body: &'static [u8],
    },
    /// A dynamic body (the HLS playlist and one media segment).
    Owned {
        status: u16,
        content_type: &'static str,
        body: Vec<u8>,
    },
    /// [EPG] One recorded file on disk, streamed without buffering it. `start`
    /// and `length` are the selected byte window (whole file: 0/len).
    File {
        status: u16,
        content_type: &'static str,
        path: std::path::PathBuf,
        start: u64,
        length: u64,
        total: u64,
    },
    /// A JSON error body.
    Error(ApiError),
    /// The path exists but not for this method; `allow` is the `Allow` header.
    MethodNotAllowed { allow: &'static str },
    /// The chunked `/stream.ts` response, written by the connection thread.
    ///
    /// The payload is the profile decision: `None` for the full stream, `Some`
    /// for an explicit PID set (`BRIEF-STEP2-M6.md` amendment A6.3). The
    /// connection thread hands it to the hub registration, which applies it per
    /// delivered packet, so the profile never becomes a device property.
    Stream(Option<PidSet>),
}

impl ApiReply {
    /// The HTTP status this reply carries, for the debug request line.
    ///
    /// `http/response.rs` decides the status while writing; it is outside this
    /// round's fence, so the status is mirrored here, next to the type that
    /// fixes it (`BRIEF-M3-LOG.md` item 3).
    pub(crate) fn status(&self) -> u16 {
        match self {
            ApiReply::Json { status, .. }
            | ApiReply::Body { status, .. }
            | ApiReply::Bytes { status, .. }
            | ApiReply::Owned { status, .. }
            | ApiReply::File { status, .. } => *status,
            ApiReply::Error(error) => error.http_status,
            ApiReply::MethodNotAllowed { .. } => 405,
            // The stream response is the pinned 200 of `PLAN-STEP2.md` 5.4.
            ApiReply::Stream(_) => 200,
        }
    }
}

/// A JSON error body, with the shape pinned by `BRIEF-STEP2-M3.md`.
pub(crate) struct ApiError {
    pub(crate) http_status: u16,
    pub(crate) code: &'static str,
    pub(crate) status: Option<i32>,
    pub(crate) message: String,
    /// Extra members appended to the error object (for example the recording
    /// id and end time of `recording_in_progress`). Empty means the pinned
    /// three-member body is unchanged.
    pub(crate) details: Option<String>,
}

impl ApiError {
    /// A server-generated error: `status` is `null` in the body.
    pub(crate) fn server(http_status: u16, code: &'static str, message: impl Into<String>) -> Self {
        Self {
            http_status,
            code,
            status: None,
            message: message.into(),
            details: None,
        }
    }

    /// Adds members to the error object, without a leading comma.
    pub(crate) fn with_details(mut self, details: String) -> Self {
        self.details = Some(details);
        self
    }

    /// A device error, mapped through the `xit-sys` status table.
    pub(crate) fn from_device(failure: DeviceFailure) -> Self {
        let http_status = failure.http_status();
        let code = failure.error_code();
        let message = if failure.message.is_empty() {
            format!("ABI status {}", failure.code)
        } else {
            failure.message
        };
        Self {
            http_status,
            code,
            status: Some(failure.code),
            message,
            details: None,
        }
    }

    /// The compact JSON body.
    pub(crate) fn to_json(&self) -> String {
        let status = match self.status {
            Some(code) => code.to_string(),
            None => "null".to_string(),
        };
        let mut body = String::with_capacity(128);
        body.push_str("{\"error\":\"");
        body.push_str(self.code);
        body.push_str("\",\"status\":");
        body.push_str(&status);
        body.push_str(",\"message\":\"");
        body.push_str(&json_escape(&self.message));
        body.push('"');
        if let Some(details) = &self.details {
            body.push(',');
            body.push_str(details);
        }
        body.push('}');
        body
    }
}

/// Routes one parsed request.
pub(crate) fn route(request: &Request, api: &Api) -> ApiReply {
    match request.path.as_str() {
        "/" => match request.method {
            Method::Get | Method::Head => root(api),
            _ => method_not_allowed("GET, HEAD"),
        },
        "/api/status" => match request.method {
            Method::Get | Method::Head => status(api),
            _ => method_not_allowed("GET, HEAD"),
        },
        "/api/init" => match request.method {
            Method::Post => init(api),
            _ => method_not_allowed("POST"),
        },
        "/api/tune" => match request.method {
            Method::Post => tune(api, request.query.as_deref()),
            _ => method_not_allowed("POST"),
        },
        "/api/lock" => match request.method {
            Method::Get => lock(api),
            _ => method_not_allowed("GET"),
        },
        "/api/stream" => match request.method {
            Method::Post => stream_control(api, request.query.as_deref()),
            _ => method_not_allowed("POST"),
        },
        "/api/scan" => match request.method {
            Method::Get | Method::Head => scan_status(api, request.query.as_deref()),
            Method::Post => scan_start(api, request.query.as_deref()),
            _ => method_not_allowed("GET, HEAD, POST"),
        },
        "/api/refresh" => match request.method {
            Method::Get | Method::Head => refresh_status(api),
            Method::Post => refresh_start(api, request.query.as_deref()),
            _ => method_not_allowed("GET, HEAD, POST"),
        },
        "/api/live" => match request.method {
            Method::Get | Method::Head => live(api),
            _ => method_not_allowed("GET, HEAD"),
        },
        "/api/settings" => match request.method {
            Method::Get | Method::Head => settings_get(api),
            Method::Post => settings_post(api, &request.body),
            _ => method_not_allowed("GET, HEAD, POST"),
        },
        // [EPG] The schedule guide and the timer recordings.
        "/api/guide" => match request.method {
            Method::Get | Method::Head => guide(api, request.query.as_deref()),
            _ => method_not_allowed("GET, HEAD"),
        },
        "/api/recordings" => match request.method {
            Method::Get | Method::Head => recordings_list(api),
            Method::Post => recordings_create(api, &request.body),
            Method::Delete => recordings_delete(api, request.query.as_deref()),
            _ => method_not_allowed("GET, HEAD, POST, DELETE"),
        },
        "/api/recordings/push/start" => match request.method {
            Method::Post => recordings_push_start(api, &request.body),
            _ => method_not_allowed("POST"),
        },
        "/api/recordings/push/finish" => match request.method {
            Method::Post => recordings_push_finish(api, &request.body),
            _ => method_not_allowed("POST"),
        },
        path if path.starts_with("/api/recordings/") && path.ends_with("/retry") => {
            let rest = &path["/api/recordings/".len()..];
            let id = rest.strip_suffix("/retry").unwrap_or("");
            match request.method {
                Method::Post => recordings_retry(api, id, &request.body),
                _ => method_not_allowed("POST"),
            }
        }
        path if path.starts_with("/recordings/") => match request.method {
            Method::Get | Method::Head => {
                recording_file(api, &path["/recordings/".len()..], request.range.as_deref())
            }
            _ => method_not_allowed("GET, HEAD"),
        },
        "/stream.ts" => match request.method {
            Method::Get => stream_ts(api, request.query.as_deref()),
            _ => method_not_allowed("GET"),
        },
        "/stream.m3u" => match request.method {
            Method::Get => playlist(),
            _ => method_not_allowed("GET"),
        },
        // [WATCHUI] The one first-party asset: the vendored hls.js build.
        "/assets/hls.min.js" => match request.method {
            Method::Get | Method::Head => hls_js(),
            _ => method_not_allowed("GET, HEAD"),
        },
        "/hls/live.m3u8" => match request.method {
            Method::Get | Method::Head => hls_playlist(api),
            _ => method_not_allowed("GET, HEAD"),
        },
        // [ENRICH] The per-service stills. Only server-generated names are
        // accepted; `thumbs::serve` owns that grammar and the directory join.
        path if path.starts_with("/thumbs/") => match request.method {
            Method::Get | Method::Head => thumb(api, &path["/thumbs/".len()..]),
            _ => method_not_allowed("GET, HEAD"),
        },
        path if path.starts_with("/hls/") => match request.method {
            Method::Get | Method::Head => hls_segment(api, &path["/hls/".len()..]),
            _ => method_not_allowed("GET, HEAD"),
        },
        _ => not_found(),
    }
}

/// `GET /`: the viewing screen, or — when `--hls off` — a minimal notice.
///
/// [HLSOPT] A server without the transcoder must not present the HLS player:
/// its only playback path would answer 404, so the page would be dead. The
/// notice points at the primary 8100 Wasm player, which reads `/stream.ts`.
fn root(api: &Api) -> ApiReply {
    ApiReply::Body {
        status: 200,
        content_type: HTML,
        body: if api.hls.is_enabled() {
            ui::PAGE
        } else {
            ui::HLS_DISABLED_PAGE
        },
    }
}

fn playlist() -> ApiReply {
    ApiReply::Body {
        status: 200,
        content_type: M3U,
        body: PLAYLIST,
    }
}

/// `GET /assets/hls.min.js`: the vendored hls.js, embedded at compile time.
/// `GET /thumbs/<band>-<freq_hz>-<service_id>.jpg`: one stored still.
fn thumb(api: &Api, name: &str) -> ApiReply {
    match api.state.thumb(name) {
        Some(body) => ApiReply::Owned {
            status: 200,
            content_type: JPEG,
            body,
        },
        None => ApiError::server(404, "thumb_not_found", "no such thumbnail").into(),
    }
}

impl From<ApiError> for ApiReply {
    fn from(error: ApiError) -> Self {
        ApiReply::Error(error)
    }
}

/// `GET /api/guide?from=&to=`: per service, its events in the window plus the
/// coverage object. Defaults are now .. now+24 h.
fn guide(api: &Api, query: Option<&str>) -> ApiReply {
    let now = scan::now_unix();
    let mut from = now;
    let mut to = now + 24 * 3600;
    for pair in query.unwrap_or("").split('&') {
        let Some((key, value)) = pair.split_once('=') else {
            continue;
        };
        match key {
            "from" => match value.parse::<u64>() {
                Ok(number) => from = number,
                Err(_) => {
                    return ApiError::server(400, "bad_window", "from must be Unix seconds").into()
                }
            },
            "to" => match value.parse::<u64>() {
                Ok(number) => to = number,
                Err(_) => {
                    return ApiError::server(400, "bad_window", "to must be Unix seconds").into()
                }
            },
            _ => {}
        }
    }
    if to <= from {
        return ApiError::server(400, "bad_window", "to must be after from").into();
    }
    ApiReply::Json {
        status: 200,
        body: api.state.guide_body(from, to),
    }
}

/// `GET /api/recordings`: every reservation/recording with its state, plus the
/// disk guard's current free bytes.
fn recordings_list(api: &Api) -> ApiReply {
    ApiReply::Json {
        status: 200,
        body: api.state.recordings_json(),
    }
}

/// `POST /api/recordings` `{band, freq_hz, service_id, event_id[, start]}`.
fn recordings_create(api: &Api, body: &[u8]) -> ApiReply {
    let text = match std::str::from_utf8(body) {
        Ok(text) => text,
        Err(_) => return ApiError::server(400, "bad_request", "the body is not UTF-8").into(),
    };
    let value = match json::parse(text) {
        Ok(value) => value,
        Err(error) => {
            return ApiError::server(400, "bad_request", format!("bad JSON: {error}")).into()
        }
    };
    let band = match value.get("band").and_then(json::Value::as_str) {
        Some(band @ ("isdb-t" | "isdb-s")) => band.to_string(),
        _ => return ApiError::server(400, "bad_band", "expected isdb-t or isdb-s").into(),
    };
    let Some(freq_hz) = value.get("freq_hz").and_then(json::Value::as_u64) else {
        return ApiError::server(400, "bad_request", "freq_hz is required").into();
    };
    let Some(service_id) = value
        .get("service_id")
        .and_then(json::Value::as_u64)
        .map(|id| id as u16)
    else {
        return ApiError::server(400, "bad_request", "service_id is required").into();
    };
    let Some(event_id) = value
        .get("event_id")
        .and_then(json::Value::as_u64)
        .map(|id| id as u16)
    else {
        return ApiError::server(400, "bad_request", "event_id is required").into();
    };
    let cm_policy = match value.get("cm_policy").and_then(json::Value::as_str) {
        None => recordings::CmPolicy::Cut,
        Some(text) => match recordings::CmPolicy::from_str(text) {
            Some(policy) => policy,
            None => {
                return ApiError::server(
                    400,
                    "bad_cm_policy",
                    "cm_policy must be \"cut\" or \"keep\"",
                )
                .into()
            }
        },
    };
    let start = value.get("start").and_then(json::Value::as_u64);
    let now = scan::now_unix();
    let Some(event) = api
        .state
        .guide_find_event(&band, freq_hz, service_id, event_id, start, now)
    else {
        return ApiError::server(404, "unknown_event", "no such event in the guide").into();
    };
    if event.end() <= now {
        return ApiError::server(409, "event_ended", "the event has already ended").into();
    }
    let service_name = api
        .state
        .service_name(&band, freq_hz, service_id)
        .unwrap_or_default();
    match api
        .state
        .recording_reserve(&event, &service_name, cm_policy)
    {
        Ok(entry) => ApiReply::Json {
            status: 201,
            body: format!("{{\"recording\":{}}}", recordings::entry_json(&entry)),
        },
        Err(code) if code == "disk_low" => ApiError::server(
            409,
            "disk_low",
            if api.state.record_sink().is_local() {
                "free space at the recordings directory is below the 10 GiB floor"
            } else {
                "free space at the state directory is below the 64 MiB floor"
            },
        )
        .into(),
        Err(code) if code == "already_reserved" => {
            ApiError::server(409, "already_reserved", "the event is already reserved").into()
        }
        Err(code) => ApiError::server(409, "not_reservable", code).into(),
    }
}

/// `POST /api/recordings/push/start`: registers an incoming pushed recording
/// from the Pi (`State::Recording`) and starts `CMINC` if `cm_policy == cut`.
fn recordings_push_start(api: &Api, body: &[u8]) -> ApiReply {
    let text = match std::str::from_utf8(body) {
        Ok(text) => text,
        Err(_) => return ApiError::server(400, "bad_request", "request body must be UTF-8").into(),
    };
    let value = match json::parse(text) {
        Ok(value) => value,
        Err(error) => return ApiError::server(400, "bad_request", error).into(),
    };
    let Some(id) = value.get("id").and_then(json::Value::as_str) else {
        return ApiError::server(400, "bad_request", "id is required").into();
    };
    if !recordings::valid_push_id(id) {
        return ApiError::server(400, "bad_request", "invalid id").into();
    }
    let band = value
        .get("band")
        .and_then(json::Value::as_str)
        .unwrap_or("external");
    let freq_hz = value.get("freq_hz").and_then(json::Value::as_u64).unwrap_or(0);
    let service_id = value
        .get("service_id")
        .and_then(json::Value::as_u64)
        .unwrap_or(0) as u16;
    let event_id = value
        .get("event_id")
        .and_then(json::Value::as_u64)
        .unwrap_or(0) as u16;
    let title = value.get("title").and_then(json::Value::as_str).unwrap_or("");
    let service_name = value
        .get("service_name")
        .and_then(json::Value::as_str)
        .unwrap_or("");
    let cm_policy = match value.get("cm_policy").and_then(json::Value::as_str) {
        None => recordings::CmPolicy::Cut,
        Some(text) => match recordings::CmPolicy::from_str(text) {
            Some(p) => p,
            None => return ApiError::server(400, "bad_request", "cm_policy must be cut or keep").into(),
        },
    };
    let start = value.get("start").and_then(json::Value::as_u64).unwrap_or(0);
    let end = value.get("end").and_then(json::Value::as_u64).unwrap_or(0);

    match api.state.recording_push_start(
        id,
        band,
        freq_hz,
        service_id,
        event_id,
        title,
        service_name,
        cm_policy,
        start,
        end,
    ) {
        Ok((entry, created)) => ApiReply::Json {
            status: if created { 201 } else { 200 },
            body: format!("{{\"recording\":{}}}", recordings::entry_json(&entry)),
        },
        Err(code) if code == "bad_id" => ApiError::server(400, "bad_request", "invalid id").into(),
        Err(code) if code == "disk_low" => ApiError::server(
            409,
            "disk_low",
            if api.state.record_sink().is_local() {
                "free space at the recordings directory is below the 10 GiB floor"
            } else {
                "free space at the state directory is below the 64 MiB floor"
            },
        )
        .into(),
        Err(code) if code == "already_registered" => {
            ApiError::server(409, "already_registered", "recording id is already registered").into()
        }
        Err(code) => ApiError::server(500, "push_start_failed", code).into(),
    }
}

/// `POST /api/recordings/push/finish`: idempotently finalizes a pushed recording.
fn recordings_push_finish(api: &Api, body: &[u8]) -> ApiReply {
    let text = match std::str::from_utf8(body) {
        Ok(text) => text,
        Err(_) => return ApiError::server(400, "bad_request", "request body must be UTF-8").into(),
    };
    let value = match json::parse(text) {
        Ok(value) => value,
        Err(error) => return ApiError::server(400, "bad_request", error).into(),
    };
    let Some(id) = value.get("id").and_then(json::Value::as_str) else {
        return ApiError::server(400, "bad_request", "id is required").into();
    };
    let ok = matches!(value.get("ok"), Some(json::Value::Bool(true)));
    let reason = value
        .get("reason")
        .and_then(json::Value::as_str)
        .map(str::to_string);

    match api.state.recording_push_finish(id, ok, reason) {
        Ok(Some(entry)) => ApiReply::Json {
            status: 200,
            body: format!("{{\"recording\":{}}}", recordings::entry_json(&entry)),
        },
        Ok(None) => ApiReply::Json {
            status: 200,
            body: "{\"ok\":true,\"idempotent\":true}".to_string(),
        },
        Err(code) if code == "bad_id" => ApiError::server(400, "bad_request", "invalid id").into(),
        Err(code) if code == "not_push" => ApiError::server(
            409,
            "not_push",
            "recording id is not a pushed recording",
        )
        .into(),
        Err(code) if code == "not_found" => {
            ApiError::server(404, "not_found", "pushed recording id was not found").into()
        }
        Err(code) => ApiError::server(500, "push_finish_failed", code).into(),
    }
}

/// `DELETE /api/recordings?id=`: cancels a reservation and deletes its files.
/// A live recording/conversion is refused with 409; stop/tune ends it first,
/// which is the brief's "the recording behaves as a stream consumer" rule.
fn recordings_delete(api: &Api, query: Option<&str>) -> ApiReply {
    let mut id = None;
    for pair in query.unwrap_or("").split('&') {
        if let Some((key, value)) = pair.split_once('=') {
            if key == "id" {
                id = Some(value.to_string());
            }
        }
    }
    let Some(id) = id else {
        return ApiError::server(400, "bad_request", "id is required").into();
    };
    let Some(entry) = api.state.recording_entry(&id) else {
        return ApiError::server(404, "not_found", "no such recording").into();
    };
    if matches!(
        entry.state,
        recordings::State::Recording | recordings::State::Converting
    ) {
        return ApiError::server(
            409,
            "recording_active",
            "stop the recording (or the stream) before deleting it",
        )
        .into();
    }
    let Some(removed) = api.state.recording_remove(&id) else {
        return ApiError::server(404, "not_found", "no such recording").into();
    };
    let mut files = Vec::new();
    for path in [removed.ts_path.as_deref(), removed.mp4_path.as_deref()]
        .into_iter()
        .flatten()
    {
        if path.contains("://") {
            continue;
        }
        match std::fs::remove_file(path) {
            Ok(()) => files.push(path.to_string()),
            Err(err) if err.kind() == std::io::ErrorKind::NotFound => {}
            Err(err) => {
                api.log
                    .error(&format!("recording {id}: failed to unlink {path}: {err}"));
            }
        }
    }
    ApiReply::Json {
        status: 200,
        body: format!(
            "{{\"deleted\":true,\"files\":{}}}",
            files
                .iter()
                .map(|path| scan::quote_public(path))
                .collect::<Vec<_>>()
                .join(",")
        ),
    }
}

/// `POST /api/recordings/<id>/retry`: manually re-queues a `conversion_failed`
/// or `interrupted` recording into the single `recorded` conversion slot.
fn recordings_retry(api: &Api, id: &str, body: &[u8]) -> ApiReply {
    if id.is_empty()
        || id.contains('/')
        || id == "."
        || id == ".."
        || !recordings::valid_push_id(id)
    {
        return ApiError::server(400, "bad_request", "invalid id").into();
    }
    let text = match std::str::from_utf8(body) {
        Ok(text) => text,
        Err(_) => return ApiError::server(400, "bad_request", "request body must be UTF-8").into(),
    };
    let trimmed = text.trim();
    let cm_policy = if trimmed.is_empty() {
        None
    } else {
        let value = match json::parse(trimmed) {
            Ok(value) => value,
            Err(error) => return ApiError::server(400, "bad_request", error).into(),
        };
        let Some(obj) = value.as_object() else {
            return ApiError::server(400, "bad_request", "request body must be a JSON object")
                .into();
        };
        for (key, _) in obj {
            if key != "cm_policy" {
                return ApiError::server(
                    400,
                    "bad_request",
                    format!("unexpected field \"{key}\""),
                )
                .into();
            }
        }
        match value.get("cm_policy") {
            None => None,
            Some(v) => {
                let Some(policy_str) = v.as_str() else {
                    return ApiError::server(
                        400,
                        "bad_cm_policy",
                        "cm_policy must be \"cut\" or \"keep\"",
                    )
                    .into();
                };
                match recordings::CmPolicy::from_str(policy_str) {
                    Some(policy) => Some(policy),
                    None => {
                        return ApiError::server(
                            400,
                            "bad_cm_policy",
                            "cm_policy must be \"cut\" or \"keep\"",
                        )
                        .into()
                    }
                }
            }
        }
    };
    match api.state.recording_retry(id, cm_policy) {
        Ok(entry) => ApiReply::Json {
            status: 202,
            body: format!("{{\"queued\":true,\"recording\":{}}}", recordings::entry_json(&entry)),
        },
        Err((status, code, message)) => ApiError::server(status, code, message).into(),
    }
}

/// `GET /recordings/<id>.ts|.mp4`: the locator the index stored, streamed.
fn recording_file(api: &Api, name: &str, range: Option<&str>) -> ApiReply {
    if name.is_empty() || name.contains('/') || name.contains("..") {
        return ApiError::server(404, "not_found", "no such recording").into();
    }
    let (id, extension) = match name.rsplit_once('.') {
        Some((id, extension)) => (id, extension),
        None => (name, "ts"),
    };
    let Some(entry) = api.state.recording_entry(id) else {
        return ApiError::server(404, "not_found", "no such recording").into();
    };
    /* Addendum 2: the locator is authoritative, never a path derived from id. */
    let path = match extension {
        "mp4" => entry.mp4_path.clone(),
        "ts" => entry.ts_path.clone(),
        _ => None,
    };
    let Some(path) = path else {
        return ApiError::server(404, "not_found", "that file is not available").into();
    };
    let metadata = match std::fs::metadata(&path) {
        Ok(metadata) if metadata.is_file() => metadata,
        _ => return ApiError::server(404, "file_missing", "the recorded file is gone").into(),
    };
    let total = metadata.len();
    let (start, length) = byte_range(range, total);
    let content_type = if extension == "mp4" {
        "video/mp4"
    } else {
        "video/mp2t"
    };
    ApiReply::File {
        status: if start == 0 && length == total {
            200
        } else {
            206
        },
        content_type,
        path: std::path::PathBuf::from(path),
        start,
        length,
        total,
    }
}

/// [EPG] One single-range `Range` header -> (start, length). Anything this
/// parser does not understand means "serve the whole file" (200), not an error.
fn byte_range(header: Option<&str>, total: u64) -> (u64, u64) {
    let Some(header) = header else {
        return (0, total);
    };
    let Some(spec) = header.trim().strip_prefix("bytes=") else {
        return (0, total);
    };
    let Some((first, last)) = spec.split_once('-') else {
        return (0, total);
    };
    if first.is_empty() {
        let Ok(suffix) = last.parse::<u64>() else {
            return (0, total);
        };
        let start = total.saturating_sub(suffix);
        return (start, total - start);
    }
    let Ok(start) = first.parse::<u64>() else {
        return (0, total);
    };
    if start >= total {
        return (0, total);
    }
    let end = if last.is_empty() {
        total - 1
    } else {
        last.parse::<u64>()
            .map(|end| end.min(total - 1))
            .unwrap_or(total - 1)
    };
    if end < start {
        return (0, total);
    }
    (start, end - start + 1)
}

fn hls_js() -> ApiReply {
    ApiReply::Bytes {
        status: 200,
        content_type: JS,
        body: ui::HLS_JS,
    }
}

fn status(api: &Api) -> ApiReply {
    /* [RECLOCK] Copy the recording entry before the status snapshot is taken:
     * the recordings mutex is then never acquired under the snapshot lock. */
    let recording_lock = api.state.active_recording();
    ApiReply::Json {
        status: 200,
        body: api
            .state
            .body_with_hls_and_lock(api.hls.view(&api.hub), recording_lock.as_ref()),
    }
}

/// `GET /hls/live.m3u8`: start the transcoder if needed and answer the window.
///
/// The route checks the same stream lifecycle as `/stream.ts` and then lets the
/// stage register with the hub synchronously: a 200 here means the transcoder
/// really attached to the running stream.
fn hls_playlist(api: &Api) -> ApiReply {
    if !api.hls.is_enabled() {
        return hls_disabled_off();
    }
    if !api.hls.is_configured() {
        return hls_disabled();
    }
    if !api.state.is_streaming() {
        return stream_not_started();
    }
    // [LATCHFIX] The provider re-reads the actor's published gate/PMT state;
    // `ensure_running` holds this request for up to its bounded wait and only
    // then pins the encoder, so a playlist answered 200 is already pinned.
    let pids = || api.state.hls_selection();
    match api.hls.ensure_running(&api.hub, &api.log, &pids) {
        Ok(()) => ApiReply::Owned {
            status: 200,
            content_type: HLS_M3U,
            body: api.hls.playlist().into_bytes(),
        },
        Err(StartError::Disabled) => hls_disabled(),
        Err(StartError::NotRunning) => stream_not_started(),
        Err(StartError::Waiting(message)) => {
            // [LATCHFIX] Not an encoder fault: the tune has not yet named a
            // decodable programme. 503 keeps hls.js's manifest retry semantics
            // while the PIDs land.
            api.log.debug(&format!("hls: {message}"));
            ApiReply::Error(ApiError::server(503, "hls_waiting", message))
        }
        Err(StartError::Failed(message)) => {
            api.log.error(&format!("hls: {message}"));
            ApiReply::Error(ApiError::server(503, "hls_unavailable", message))
        }
    }
}

/// `GET /hls/<segment>`: one file from the live window, never an arbitrary path.
fn hls_segment(api: &Api, name: &str) -> ApiReply {
    if !api.hls.is_enabled() {
        return hls_disabled_off();
    }
    if !api.hls.is_configured() {
        return hls_disabled();
    }
    api.hls.touch();
    match api.hls.segment(name) {
        Some(body) => ApiReply::Owned {
            status: 200,
            content_type: HLS_TS,
            body,
        },
        None => segment_not_found(),
    }
}

/// `GET /api/settings`: the saved encoder choice.
fn settings_get(api: &Api) -> ApiReply {
    ApiReply::Json {
        status: 200,
        body: settings_body(api.hls.encoder_setting()),
    }
}

/// `POST /api/settings` with `{"hls_encoder":"software"|"hardware"}`: persists
/// the choice and stops the running transcoder, so the next encoder start uses
/// the new profile. Every malformed or unknown value is a 400: the setting is
/// never coerced.
fn settings_post(api: &Api, body: &[u8]) -> ApiReply {
    let text = match std::str::from_utf8(body) {
        Ok(text) => text,
        Err(_) => {
            return ApiReply::Error(ApiError::server(
                400,
                "bad_request",
                "the request body is not UTF-8",
            ));
        }
    };
    let value = match json::parse(text) {
        Ok(value) => value,
        Err(message) => {
            return ApiReply::Error(ApiError::server(
                400,
                "bad_request",
                format!("the request body is not valid JSON: {message}"),
            ));
        }
    };
    let members = match value.as_object() {
        Some(members) => members,
        None => {
            return ApiReply::Error(ApiError::server(
                400,
                "bad_request",
                "the request body must be a JSON object",
            ));
        }
    };
    let mut requested: Option<EncoderSetting> = None;
    for (key, value) in members {
        match key.as_str() {
            "hls_encoder" => {
                let setting = value.as_str().and_then(EncoderSetting::parse);
                match setting {
                    Some(setting) => requested = Some(setting),
                    None => {
                        return ApiReply::Error(ApiError::server(
                            400,
                            "invalid_setting",
                            "hls_encoder must be \"software\" or \"hardware\"",
                        ));
                    }
                }
            }
            other => {
                return ApiReply::Error(ApiError::server(
                    400,
                    "unknown_setting",
                    format!("unknown setting {other:?}"),
                ));
            }
        }
    }
    let setting = match requested {
        Some(setting) => setting,
        None => {
            return ApiReply::Error(ApiError::server(
                400,
                "bad_request",
                "the request body needs \"hls_encoder\"",
            ));
        }
    };
    if let Err(message) = api.hls.set_encoder(setting) {
        api.log.error(&format!("settings: {message}"));
        return ApiReply::Error(ApiError::server(500, "settings_unavailable", message));
    }
    ApiReply::Json {
        status: 200,
        body: settings_body(setting),
    }
}

/// The one-member settings document.
fn settings_body(setting: EncoderSetting) -> String {
    format!("{{\"hls_encoder\":\"{}\"}}", setting.as_str())
}

fn init(api: &Api) -> ApiReply {
    match api.device.post(Job::Init) {
        Ok(JobResult::Init(Ok(()))) => initialised(),
        Ok(JobResult::Init(Err(failure))) => device_error(failure),
        Ok(JobResult::AlreadyInitialised) => already_initialised(),
        Ok(JobResult::StreamRunning) => stream_running(),
        Ok(JobResult::ScanRunning) => scan_running(),
        Ok(_) => unexpected_reply(),
        Err(error) => request_failure(api, error, "init", INIT_TIMEOUT),
    }
}

fn tune(api: &Api, query: Option<&str>) -> ApiReply {
    let request = match parse_tune(query) {
        Ok(request) => request,
        Err(error) => return ApiReply::Error(error),
    };
    let job = Job::Tune {
        band: request.band,
        freq_hz: request.freq_hz,
    };
    match api.device.post(job) {
        Ok(JobResult::Tune(Ok(report))) => tuned(&report),
        Ok(JobResult::Tune(Err(failure))) => device_error(failure),
        Ok(JobResult::RecordingInProgress { id, end, title }) => {
            recording_in_progress(&id, end, &title)
        }
        Ok(JobResult::NotInitialised) => not_initialised(),
        Ok(JobResult::StreamRunning) => stream_running(),
        Ok(JobResult::ScanRunning) => scan_running(),
        Ok(_) => unexpected_reply(),
        Err(error) => request_failure(api, error, "tune", TUNE_TIMEOUT),
    }
}

fn lock(api: &Api) -> ApiReply {
    match api.device.post(Job::Lock) {
        Ok(JobResult::Lock(Ok(report))) => locked(&report),
        Ok(JobResult::Lock(Err(failure))) => device_error(failure),
        Ok(JobResult::NotInitialised) => not_initialised(),
        Ok(JobResult::StreamRunning) => stream_running(),
        Ok(JobResult::ScanRunning) => scan_running(),
        Ok(_) => unexpected_reply(),
        Err(error) => request_failure(api, error, "lock", LOCK_TIMEOUT),
    }
}

/// `POST /api/stream?action=start|stop`.
fn stream_control(api: &Api, query: Option<&str>) -> ApiReply {
    let action = match parse_stream_action(query) {
        Ok(action) => action,
        Err(error) => return ApiReply::Error(error),
    };
    let (job, name) = match action {
        StreamAction::Start => (Job::StreamStart, "stream start"),
        StreamAction::Stop => (Job::StreamStop, "stream stop"),
    };
    match api.device.post(job) {
        Ok(JobResult::StreamStart(Ok(()))) => running(true),
        Ok(JobResult::StreamStop(Ok(()))) => running(false),
        Ok(JobResult::StreamStart(Err(failure))) => device_error(failure),
        Ok(JobResult::StreamStop(Err(failure))) => device_error(failure),
        Ok(JobResult::NotInitialised) => not_initialised(),
        Ok(JobResult::ScanRunning) => scan_running(),
        Ok(_) => unexpected_reply(),
        Err(error) => request_failure(api, error, name, STREAM_TIMEOUT),
    }
}

/// `GET /api/scan[?target=terrestrial|bs|cs|all]`: the store document, or one
/// target's section.
fn scan_status(api: &Api, query: Option<&str>) -> ApiReply {
    let target = match parse_status_target(query) {
        Ok(target) => target,
        Err(error) => return ApiReply::Error(error),
    };
    ApiReply::Json {
        status: 200,
        body: match target {
            Some(target) => api.state.scan_target_body(target),
            None => api.state.scan_body(),
        },
    }
}

/// `POST /api/scan?target=...`: start a scan asynchronously.
///
/// The actor answers as soon as the first target's session is prepared and the
/// state is `running`; the scan itself runs one entry per actor turn. A stream
/// is stopped first by the actor and is not restarted (the documented
/// sequencing). `target=all` runs terrestrial, BS and CS sequentially as one
/// job with per-target progress.
fn scan_start(api: &Api, query: Option<&str>) -> ApiReply {
    let targets = match parse_targets(query, false) {
        Ok(targets) => targets,
        Err(error) => return ApiReply::Error(error),
    };
    match api.device.post(Job::ScanStart { targets }) {
        Ok(JobResult::Started) => ApiReply::Json {
            status: 200,
            body: api.state.scan_body(),
        },
        Ok(JobResult::RecordingInProgress { id, end, title }) => {
            recording_in_progress(&id, end, &title)
        }
        Ok(JobResult::JobAlreadyRunning(job)) => ApiReply::Json {
            status: 200,
            body: job.to_json(),
        },
        Ok(JobResult::ScanRunning) => scan_running(),
        Ok(JobResult::RefreshRunning) => refresh_running(),
        Ok(JobResult::NotInitialised) => not_initialised(),
        Ok(JobResult::Scan(Err(failure))) => device_error(failure),
        Ok(_) => unexpected_reply(),
        Err(error) => request_failure(api, error, "scan", SCAN_START_TIMEOUT),
    }
}

/// `GET /api/refresh`: the current refresh job, or `null`.
fn refresh_status(api: &Api) -> ApiReply {
    ApiReply::Json {
        status: 200,
        body: api.state.refresh_body(),
    }
}

/// `POST /api/refresh?target=terrestrial|bs|cs|all|auto`: refresh listings.
///
/// `auto` is the access-triggered form: the actor applies the 30-minute
/// freshness window, serves the current (or last) tune's target first, and
/// coalesces a repeated page load into the job already queued/running.
fn refresh_start(api: &Api, query: Option<&str>) -> ApiReply {
    let (targets, auto) = match parse_refresh_targets(query) {
        Ok(parsed) => parsed,
        Err(error) => return ApiReply::Error(error),
    };
    match api.device.post(Job::RefreshStart { targets, auto }) {
        Ok(JobResult::Started) => ApiReply::Json {
            status: 200,
            body: api.state.refresh_body(),
        },
        Ok(JobResult::RecordingInProgress { id, end, title }) => {
            recording_in_progress(&id, end, &title)
        }
        Ok(JobResult::JobAlreadyRunning(job)) => ApiReply::Json {
            status: 200,
            body: job.to_json(),
        },
        Ok(JobResult::RefreshRunning) | Ok(JobResult::ScanRunning) => refresh_running(),
        Ok(JobResult::NotInitialised) => not_initialised(),
        Ok(JobResult::Scan(Err(failure))) => device_error(failure),
        Ok(_) => unexpected_reply(),
        Err(error) => request_failure(api, error, "refresh", SCAN_START_TIMEOUT),
    }
}

/// `GET /api/live`: the running stream's live EIT view (zero tuner cost).
fn live(api: &Api) -> ApiReply {
    ApiReply::Json {
        status: 200,
        body: api.state.live_body(),
    }
}

/// `GET /stream.ts`: query syntax, then the pinned state checks.
///
/// The stream reply is only a *decision* to stream; the connection thread then
/// registers with the hub, and a registration against a stream that stopped in
/// between is refused and answered 409 `stream_not_started`
/// (`BRIEF-STEP2-M4.md`, the writer pin). That closes the check-then-register
/// race without the route touching the hub.
fn stream_ts(api: &Api, query: Option<&str>) -> ApiReply {
    let filter = match check_stream_query(query) {
        Ok(filter) => filter,
        Err(reply) => return reply,
    };
    if !api.state.is_streaming() {
        return stream_not_started();
    }
    ApiReply::Stream(filter)
}

fn initialised() -> ApiReply {
    ApiReply::Json {
        status: 200,
        body: "{\"initialised\":true}".to_string(),
    }
}

fn running(value: bool) -> ApiReply {
    let body = if value {
        "{\"running\":true}".to_string()
    } else {
        "{\"running\":false}".to_string()
    };
    ApiReply::Json { status: 200, body }
}

/// [RECLOCK] 409 `recording_in_progress`, with the recording's id, title and
/// end time so the 8100 page can name the programme instead of showing a bare
/// refusal.
fn recording_in_progress(id: &str, end: u64, title: &str) -> ApiReply {
    let details = format!(
        "\"recording_id\":{},\"recording_title\":{},\"recording_end\":{end}",
        scan::quote_public(id),
        scan::quote_public(title)
    );
    ApiError::server(
        409,
        "recording_in_progress",
        "録画中はチャンネル変更できません",
    )
    .with_details(details)
    .into()
}

fn tuned(report: &TuneReport) -> ApiReply {
    let body = format!(
        "{{\"band\":\"{}\",\"freq_hz\":{},\"wire_field\":{},\"wire_units\":\"{}\"}}",
        report.band.as_str(),
        report.freq_hz,
        report.wire_field,
        report.band.wire_units()
    );
    ApiReply::Json { status: 200, body }
}

fn locked(report: &LockReport) -> ApiReply {
    // [FIX8] A satellite poll carries the raw 3-byte page; a terrestrial reply
    // keeps its exact pre-FIX8 body.
    let body = match report.page {
        Some(page) => format!(
            "{{\"state\":\"{}\",\"byte\":{},\"polls\":{},\"page\":[{},{},{}]}}",
            report.state, report.byte, report.polls, page[0], page[1], page[2]
        ),
        None => format!(
            "{{\"state\":\"{}\",\"byte\":{},\"polls\":{}}}",
            report.state, report.byte, report.polls
        ),
    };
    ApiReply::Json { status: 200, body }
}

fn device_error(failure: DeviceFailure) -> ApiReply {
    ApiReply::Error(ApiError::from_device(failure))
}

fn request_failure(api: &Api, error: RequestError, job: &str, timeout: Duration) -> ApiReply {
    match error {
        RequestError::Timeout => {
            let seconds = timeout.as_secs();
            let message = format!("the {job} job timed out after {seconds} s");
            api.state.record_fault(&message);
            api.log.error(&message);
            let error = ApiError::server(504, "device_timeout", message);
            ApiReply::Error(error)
        }
        RequestError::ActorGone => {
            let error = ApiError::server(
                503,
                "device_unavailable",
                "the device thread is not running",
            );
            ApiReply::Error(error)
        }
    }
}

fn not_initialised() -> ApiReply {
    let error = ApiError::server(409, "not_initialised", "the device is not initialised");
    ApiReply::Error(error)
}

fn already_initialised() -> ApiReply {
    let error = ApiError::server(409, "already_initialised", "already initialised");
    ApiReply::Error(error)
}

fn stream_running() -> ApiReply {
    let error = ApiError::server(409, "stream_running", "a stream is running");
    ApiReply::Error(error)
}

fn scan_running() -> ApiReply {
    let error = ApiError::server(409, "scan_running", "a scan or refresh is already running");
    ApiReply::Error(error)
}

fn refresh_running() -> ApiReply {
    let error = ApiError::server(
        409,
        "refresh_running",
        "a scan or refresh is already running",
    );
    ApiReply::Error(error)
}

fn stream_not_started() -> ApiReply {
    let error = ApiError::server(409, "stream_not_started", "the stream is not running");
    ApiReply::Error(error)
}

/// [HLSOPT] `--hls off`: every `/hls/*` route answers 404 with the short
/// body the deploy tooling keys on. It is deliberately not the 501 of a
/// server that is on but has no `--hls-cmd`: "off" is a deployment choice,
/// "no command" is a configuration gap.
fn hls_disabled_off() -> ApiReply {
    ApiReply::Json {
        status: 404,
        body: "{\"error\":\"hls_disabled\"}".to_string(),
    }
}

fn hls_disabled() -> ApiReply {
    let error = ApiError::server(
        501,
        "hls_disabled",
        "no transcoder is configured (start the server with --hls-cmd)",
    );
    ApiReply::Error(error)
}

fn segment_not_found() -> ApiReply {
    let error = ApiError::server(
        404,
        "segment_not_found",
        "the segment is not in the live window",
    );
    ApiReply::Error(error)
}

fn profile_unavailable(message: &'static str) -> ApiReply {
    let error = ApiError::server(501, "profile_unavailable", message);
    ApiReply::Error(error)
}

fn bad_profile() -> ApiReply {
    let error = ApiError::server(
        400,
        "bad_profile",
        "expected profile=full or profile=pids with a pids list",
    );
    ApiReply::Error(error)
}

fn missing_pids() -> ApiReply {
    let error = ApiError::server(
        400,
        "missing_pids",
        "profile=pids needs a pids list such as pids=0x100,0x111",
    );
    ApiReply::Error(error)
}

fn bad_pid() -> ApiReply {
    let error = ApiError::server(
        400,
        "bad_pid",
        "each pids entry must be 0x0..0x1FFF in hex or decimal, 1..=32 entries",
    );
    ApiReply::Error(error)
}

fn unexpected_reply() -> ApiReply {
    let error = ApiError::server(500, "internal", "unexpected device reply");
    ApiReply::Error(error)
}

fn method_not_allowed(allow: &'static str) -> ApiReply {
    ApiReply::MethodNotAllowed { allow }
}

fn not_found() -> ApiReply {
    let error = ApiError::server(404, "not_found", "no such route");
    ApiReply::Error(error)
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum StreamAction {
    Start,
    Stop,
}

fn parse_stream_action(query: Option<&str>) -> Result<StreamAction, ApiError> {
    let mut action = None;
    for pair in query.unwrap_or("").split('&') {
        if pair.is_empty() {
            continue;
        }
        let (key, value) = match pair.split_once('=') {
            Some((key, value)) => (key, value),
            None => (pair, ""),
        };
        if key == "action" {
            action = Some(value);
        }
    }
    match action {
        Some("start") => Ok(StreamAction::Start),
        Some("stop") => Ok(StreamAction::Stop),
        _ => Err(bad_action_error()),
    }
}

fn bad_action_error() -> ApiError {
    ApiError::server(400, "bad_request", "action=start or action=stop required")
}

/// The `/stream.ts` query rules of `BRIEF-STEP2-M6.md` amendment A6.2.
///
/// Syntax is checked before state, as in M3/M4: a profile value is a request
/// property, not a device property. `Ok(filter)` is the stream decision
/// (`None` = full profile) and `Err(reply)` is the refusal.
///
/// `pids` is only meaningful with `profile=pids`: accepting it with any other
/// profile would silently deliver an unfiltered stream to a caller who asked
/// for a filtered one (A6.2). `profile=transcode` keeps its 501 refusal
/// whatever else the query says, because that profile is refused before any
/// question about a filter can arise and no stream is delivered either way.
///
/// Repeated parameters resolve last-wins, as the parser has behaved since M3.
fn check_stream_query(query: Option<&str>) -> Result<Option<PidSet>, ApiReply> {
    let mut profile = None;
    let mut pids = None;
    for pair in query.unwrap_or("").split('&') {
        if pair.is_empty() {
            continue;
        }
        let (key, value) = match pair.split_once('=') {
            Some((key, value)) => (key, value),
            None => (pair, ""),
        };
        match key {
            "profile" => profile = Some(value),
            "pids" => pids = Some(value),
            _ => {}
        }
    }
    match profile {
        Some("transcode") => Err(profile_unavailable("no transcoder in this build")),
        Some("pids") => match pids {
            None => Err(missing_pids()),
            Some(list) => PidSet::parse(list).map(Some).map_err(pid_list_error),
        },
        Some("full") | None => {
            if pids.is_some() {
                return Err(bad_profile());
            }
            Ok(None)
        }
        Some(_) => Err(bad_profile()),
    }
}

/// Maps a refused PID list onto its HTTP error (A6.2).
fn pid_list_error(error: PidListError) -> ApiReply {
    match error {
        PidListError::Missing => missing_pids(),
        PidListError::Bad => bad_pid(),
    }
}

/// The `GET /api/scan` target filter: `None` means the whole store.
fn parse_status_target(query: Option<&str>) -> Result<Option<Target>, ApiError> {
    let mut target = None;
    for pair in query.unwrap_or("").split('&') {
        if pair.is_empty() {
            continue;
        }
        let (key, value) = pair.split_once('=').unwrap_or((pair, ""));
        if key == "target" {
            target = Some(value);
        }
    }
    match target {
        None | Some("all") => Ok(None),
        Some(text) => Target::from_str(text)
            .map(Some)
            .ok_or_else(bad_target_error),
    }
}

/// The `POST /api/scan` selector: `target=terrestrial|bs|cs|all`, with the
/// Part 2 `band=isdb-t|isdb-s` kept as an alias (`isdb-s` selects both
/// satellite plans).
fn parse_targets(query: Option<&str>, allow_auto: bool) -> Result<Vec<Target>, ApiError> {
    let mut target = None;
    let mut band = None;
    for pair in query.unwrap_or("").split('&') {
        if pair.is_empty() {
            continue;
        }
        let (key, value) = pair.split_once('=').unwrap_or((pair, ""));
        match key {
            "target" => target = Some(value),
            "band" => band = Some(value),
            _ => {}
        }
    }
    if let Some(text) = target {
        if allow_auto && text == "auto" {
            return Err(ApiError::server(
                400,
                "bad_target",
                "auto is only valid for /api/refresh",
            ));
        }
        return match text {
            "all" => Ok(scan::TARGETS.to_vec()),
            _ => Target::from_str(text)
                .map(|target| vec![target])
                .ok_or_else(bad_target_error),
        };
    }
    match band {
        Some("isdb-t") => Ok(vec![Target::Terrestrial]),
        Some("isdb-s") => Ok(vec![Target::Bs, Target::Cs]),
        Some(_) => Err(bad_target_error()),
        // The FIX4 POST had no parameter and meant terrestrial.
        None => Ok(vec![Target::Terrestrial]),
    }
}

/// The `POST /api/refresh` selector: a target, `all` (the default) or `auto`.
fn parse_refresh_targets(query: Option<&str>) -> Result<(Vec<Target>, bool), ApiError> {
    let mut target = None;
    for pair in query.unwrap_or("").split('&') {
        if pair.is_empty() {
            continue;
        }
        let (key, value) = pair.split_once('=').unwrap_or((pair, ""));
        if key == "target" {
            target = Some(value);
        }
    }
    match target {
        Some("auto") => Ok((Vec::new(), true)),
        None | Some("all") => Ok((scan::TARGETS.to_vec(), false)),
        Some(text) => Target::from_str(text)
            .map(|target| (vec![target], false))
            .ok_or_else(bad_target_error),
    }
}

fn bad_target_error() -> ApiError {
    ApiError::server(
        400,
        "bad_target",
        "expected target=terrestrial, bs, cs or all",
    )
}

struct TuneRequest {
    band: Band,
    freq_hz: u64,
}

fn parse_tune(query: Option<&str>) -> Result<TuneRequest, ApiError> {
    let mut band_text = None;
    let mut freq_text = None;
    for pair in query.unwrap_or("").split('&') {
        if pair.is_empty() {
            continue;
        }
        let (key, value) = match pair.split_once('=') {
            Some((key, value)) => (key, value),
            None => (pair, ""),
        };
        match key {
            "band" => band_text = Some(value),
            "freq_hz" => freq_text = Some(value),
            _ => {}
        }
    }
    let band_text = match band_text {
        Some(text) => text,
        None => return Err(tune_error("band is required")),
    };
    let freq_text = match freq_text {
        Some(text) => text,
        None => return Err(tune_error("freq_hz is required")),
    };
    let freq_hz = match freq_text.parse::<u64>() {
        Ok(freq_hz) => freq_hz,
        Err(_) => return Err(tune_error("freq_hz must be decimal")),
    };
    let band = match band_text {
        "isdb-t" => Band::Terrestrial,
        "isdb-s" => Band::Satellite,
        _ => {
            let error = ApiError::server(400, "bad_band", "expected isdb-t or isdb-s");
            return Err(error);
        }
    };
    Ok(TuneRequest { band, freq_hz })
}

fn tune_error(message: &'static str) -> ApiError {
    ApiError::server(400, "bad_request", message)
}
