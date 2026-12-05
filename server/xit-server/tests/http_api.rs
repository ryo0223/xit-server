//! Gate S8 (M3 control API plus M4 streaming, plus M5's post-tune lock):
//! the real binary over raw HTTP sockets.
//!
//! The test spawns `xit-server` on ephemeral ports, drives the control API and
//! the chunked stream with hand-written HTTP/1.1 requests over
//! `std::net::TcpStream`, prints the `BRIEF-STEP2-M4.md` "Gates" lines, and
//! checks the streaming pins there:
//!
//! - the S8 extension lines for `/api/stream`, `/stream.ts`, `/`, `/stream.m3u`;
//! - the S9 geometries end to end (132,352 and 65,424 bytes, packet aligned);
//! - a two-client fan-out case: both clients are served, the later one sees a
//!   suffix of the same stream, and the per-client accounting exists;
//! - a fan-out lifecycle case: `clients` returns to 0 after the clients leave
//!   while the stream still runs, and a later `action=stop` succeeds (S12's
//!   amended form);
//! - a slow-client case at a tiny `--ring-bytes`: both the C ring's drop
//!   counter and that client's own drop counters move while the stream runs
//!   (S11's amended form).
//!
//! M5 (`BRIEF-STEP2-M5.md`) adds the lock lines: the status document carries
//! `lock` after a tune with no `/api/lock` call, a second tune resets the
//! per-acquisition poll count, and an explicit poll continues it.
//!
//! M6 (`BRIEF-STEP2-M6.md`) adds the profile-P1 lines: the `pids` query
//! refusals of amendment A6.2, a valid list streaming (200) against the fake
//! with packet-aligned post-filter delivery, and the one deliberate status
//! change of A6.4 (`pids` becomes `available`).
//!
//! Every instance ends with SIGTERM, so S17 is exercised with and without a
//! stream active.

use std::env;
use std::fs;
use std::io::{Read, Write};
use std::net::{Shutdown, SocketAddr, TcpListener, TcpStream};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, ExitStatus, Stdio};
use std::thread;
use std::time::{Duration, Instant};

/// `/api/status` for a fresh, un-tuned, un-polled fake device.
///
/// M4's shape: `stream` gains `client_drops` at the end and `full` becomes
/// available (`BRIEF-STEP2-M4.md` amendment A4.5). M6 changes exactly one
/// entry of `profiles` — `pids` becomes available with a null reason
/// (`BRIEF-STEP2-M6.md` amendment A6.4); `full` and `transcode` keep their
/// bytes. `uptime_s` and `lock.age_ms` are non-deterministic;
/// `normalize_status` replaces their digits with `0`.
const STATUS_INITIAL: &str = concat!(
    r#"{"version":"0.2.0","backend":"fake","uptime_s":0,"device":{"opened":true,"#,
    r#""disconnected":false,"initialised":true},"band":null,"freq_hz":null,"tune":null,"#,
    r#""lock":null,"stream":{"running":false,"bytes":0,"packets":0,"clients":0,"#,
    r#""dropped_bytes":0,"start_rerolls":0,"stopped_reason":null,"last_error":null,"client_drops":[]},"descramble":{"enabled":false,"card":"absent","keys":"waiting","state":"disabled","psi":"unknown","backend":"none","transform":"none","programs":0,"programmes":[],"input_bytes":0,"output_bytes":0,"undecrypted_packets":0,"ecm_unpurchased":0,"rearm_incomplete":0,"psi_ecm_len":0,"last_error":null},"validation":{"state":"pending","video_pid":0,"seq_headers":0,"video_pes":0,"video_packets":0,"failures":0,"recoveries":0,"reason":null},"hls":"on","hls_stage":{"state":"idle","encoder":"none","encoder_setting":"software","encoder_active":null,"encoder_fell_back":false,"program":0,"video_pid":0,"audio_pid":0,"segments":0,"segments_total":0,"dropped_bytes":0,"input_bytes":0,"last_error":null},"#,
    r#""profiles":[{"id":"full","state":"available","reason":null},"#,
    r#"{"id":"pids","state":"available","reason":null},"#,
    r#"{"id":"transcode","state":"not_in_build","reason":"no transcoder in this build"}"#,
    r#"],"limits":{"max_clients":8,"ring_bytes":4194280,"read_chunk":192512},"recording_lock":null,"guide_cadence":{"enabled":true,"interval_secs":21600,"lead_secs":900,"running":false,"last_auto_refresh":null,"next_eligible_at":null,"last_outcome":null,"last_preempt_reason":null}}"#
);

/// The same document with `initialised` false (the `--no-init` instance).
const STATUS_NO_INIT: &str = concat!(
    r#"{"version":"0.2.0","backend":"fake","uptime_s":0,"device":{"opened":true,"#,
    r#""disconnected":false,"initialised":false},"band":null,"freq_hz":null,"tune":null,"#,
    r#""lock":null,"stream":{"running":false,"bytes":0,"packets":0,"clients":0,"#,
    r#""dropped_bytes":0,"start_rerolls":0,"stopped_reason":null,"last_error":null,"client_drops":[]},"descramble":{"enabled":false,"card":"absent","keys":"waiting","state":"disabled","psi":"unknown","backend":"none","transform":"none","programs":0,"programmes":[],"input_bytes":0,"output_bytes":0,"undecrypted_packets":0,"ecm_unpurchased":0,"rearm_incomplete":0,"psi_ecm_len":0,"last_error":null},"validation":{"state":"pending","video_pid":0,"seq_headers":0,"video_pes":0,"video_packets":0,"failures":0,"recoveries":0,"reason":null},"hls":"on","hls_stage":{"state":"idle","encoder":"none","encoder_setting":"software","encoder_active":null,"encoder_fell_back":false,"program":0,"video_pid":0,"audio_pid":0,"segments":0,"segments_total":0,"dropped_bytes":0,"input_bytes":0,"last_error":null},"#,
    r#""profiles":[{"id":"full","state":"available","reason":null},"#,
    r#"{"id":"pids","state":"available","reason":null},"#,
    r#"{"id":"transcode","state":"not_in_build","reason":"no transcoder in this build"}"#,
    r#"],"limits":{"max_clients":8,"ring_bytes":4194280,"read_chunk":192512},"recording_lock":null,"guide_cadence":{"enabled":true,"interval_secs":21600,"lead_secs":900,"running":false,"last_auto_refresh":null,"next_eligible_at":null,"last_outcome":null,"last_preempt_reason":null}}"#
);

/// `/api/status` after one terrestrial tune: the tune job's post-tune lock
/// loop has already made the acquisition's first poll (`BRIEF-STEP2-M5.md`
/// A5.1/A5.2), so this document is read before any `/api/lock` call.
const STATUS_TUNED: &str = concat!(
    r#"{"version":"0.2.0","backend":"fake","uptime_s":0,"device":{"opened":true,"#,
    r#""disconnected":false,"initialised":true},"band":"isdb-t","freq_hz":473142000,"#,
    r#""tune":{"wire_field":473142,"wire_units":"khz"},"lock":{"state":"locked","#,
    r#""byte":3,"polls":2,"age_ms":0},"stream":{"running":false,"bytes":0,"#,
    r#""packets":0,"clients":0,"dropped_bytes":0,"start_rerolls":0,"stopped_reason":null,"last_error":null,"#,
    r#""client_drops":[]},"descramble":{"enabled":false,"card":"absent","keys":"waiting","state":"disabled","psi":"unknown","backend":"none","transform":"none","programs":0,"programmes":[],"input_bytes":0,"output_bytes":0,"undecrypted_packets":0,"ecm_unpurchased":0,"rearm_incomplete":0,"psi_ecm_len":0,"last_error":null},"validation":{"state":"pending","video_pid":0,"seq_headers":0,"video_pes":0,"video_packets":0,"failures":0,"recoveries":0,"reason":null},"hls":"on","hls_stage":{"state":"idle","encoder":"none","encoder_setting":"software","encoder_active":null,"encoder_fell_back":false,"program":0,"video_pid":0,"audio_pid":0,"segments":0,"segments_total":0,"dropped_bytes":0,"input_bytes":0,"last_error":null},"profiles":[{"id":"full","state":"available","reason":null},"#,
    r#"{"id":"pids","state":"available","reason":null},"#,
    r#"{"id":"transcode","state":"not_in_build","reason":"no transcoder in this build"}],"#,
    r#""limits":{"max_clients":8,"ring_bytes":4194280,"read_chunk":192512},"recording_lock":null,"guide_cadence":{"enabled":true,"interval_secs":21600,"lead_secs":900,"running":false,"last_auto_refresh":null,"next_eligible_at":null,"last_outcome":null,"last_preempt_reason":null}}"#
);

/// The tune success body.
const TUNE_BODY: &str =
    r#"{"band":"isdb-t","freq_hz":473142000,"wire_field":473142,"wire_units":"khz"}"#;

/// [CCP-25] The satellite tune success bodies. Option (b) adds no request,
/// response or status field; `wire_units` is the existing `sat_field`.
const SAT_TUNE_BODY_329500: &str = concat!(
    r#"{"band":"isdb-s","freq_hz":11996000000,"wire_field":329500,"#,
    r#""wire_units":"sat_field"}"#
);
const SAT_TUNE_BODY_403250: &str = concat!(
    r#"{"band":"isdb-s","freq_hz":12291000000,"wire_field":403250,"#,
    r#""wire_units":"sat_field"}"#
);

/// The lock success body: the actor's post-tune acquisition plus the FIX2C
/// post-retune acquisition are two polls, so this explicit poll reports
/// `polls: 3` (A5.2).
const LOCK_BODY: &str = r#"{"state":"locked","byte":3,"polls":3}"#;

/// The playlist body: exactly three `\n`-terminated lines.
const PLAYLIST_BODY: &str = "#EXTM3U\n#EXTINF:-1,XIT-SQR100\n/stream.ts\n";

/// The content type every JSON response carries.
const JSON_TYPE: &str = "application/json; charset=utf-8";
/// The browser page's content type.
const HTML_TYPE: &str = "text/html; charset=utf-8";
/// [WATCHUI] The vendored hls.js asset's content type.
const JS_TYPE: &str = "text/javascript; charset=utf-8";
/// The playlist's content type.
const M3U_TYPE: &str = "audio/x-mpegurl; charset=utf-8";
/// The stream's content type.
const TS_TYPE: &str = "video/mp2t";
/// The HLS playlist's content type.
const HLS_M3U_TYPE: &str = "application/vnd.apple.mpegurl";
/// The pinned stream read/chunk bound (`limits.read_chunk`).
const READ_CHUNK: usize = 192_512;

#[test]
fn http_api() {
    control_api_instance();
    sat_tune_instance();
    no_init_instance();
    loglevel_instance();
    aligned_geometry_instance();
    pids_instance();
    fanout_instance();
    fanout_lifecycle_instance();
    slow_client_instance();
    starved_stop_instance();
    line_rate_instance();
    scan_instance();
    scan_failure_instance();
    satellite_scan_instance();
    scan_all_instance();
    persistence_instance();
    decoder_cat_instance();
    decoder_false_instance();
    stop_escalation_instance();
    hls_instance();
    hls_disabled_instance();
    settings_instance();
    hls_encoder_instance();
    hls_fallback_instance();
    refresh_instance();
    auto_refresh_instance();
    refresh_rewrites_names_instance();
    corrupt_store_instance();
    ui_instance();
}

fn control_api_instance() {
    let mut server = Server::start(&[]);

    // --- the M3 control surface, unchanged --------------------------------
    let response = get(server.addr, "/api/status");
    assert_eq!(response.status, 200, "GET /api/status");
    assert_eq!(response.header("content-type"), Some(JSON_TYPE));
    assert_eq!(response.header("cache-control"), Some("no-store"));
    assert_eq!(response.header("connection"), Some("close"));
    let length = response.header("content-length").expect("Content-Length");
    let length: usize = length.parse().expect("a decimal Content-Length");
    assert_eq!(
        length,
        response.body.len(),
        "Content-Length matches the body"
    );
    assert_eq!(normalize_status(&response.body), STATUS_INITIAL);
    let uptime = dynamic_value(&response.body, "uptime_s");
    let backend = string_field(&response.body, "backend");
    assert_eq!(backend, "fake");
    println!("status 200 application/json");
    println!("status.backend = {backend}");
    let initialised = bool_field(&response.body, "initialised");
    assert!(initialised, "the default startup runs the init replay");
    println!("status.device.initialised = {initialised}");
    let running = bool_field(&response.body, "running");
    assert!(!running, "no stream is running at startup");
    println!("status.stream.running = {running}");
    assert!(uptime < 3_600, "uptime_s is a plausible integer: {uptime}");

    let response = post(server.addr, "/api/init");
    assert_eq!(response.status, 409, "POST /api/init while initialised");
    assert_eq!(response.code(), "already_initialised");
    println!("init 409 code=already_initialised");

    let response = post(server.addr, "/api/tune?band=isdb-t&freq_hz=473142000");
    assert_eq!(response.status, 200, "POST /api/tune terrestrial");
    assert_eq!(response.body, TUNE_BODY);
    println!("tune 200 band=isdb-t freq_hz=473142000 wire_field=473142");

    // M5 (A5.1): the tune job polls the lock itself, so this status read — with
    // no `/api/lock` call yet — already carries the acquisition's first poll.
    // The fake locks on its first poll.
    let response = get(server.addr, "/api/status");
    assert_eq!(normalize_status(&response.body), STATUS_TUNED);
    let age_ms = dynamic_value(&response.body, "age_ms");
    assert!(age_ms < 600_000, "age_ms is a plausible integer: {age_ms}");
    assert_eq!(number_field(&response.body, "polls"), 2);
    println!("status.lock.state = locked (actor acquisition + retune re-poll)");

    // A5.2: an explicit poll continues the same acquisition's count.
    let response = get(server.addr, "/api/lock");
    assert_eq!(response.status, 200, "GET /api/lock");
    assert_eq!(response.body, LOCK_BODY);
    println!("lock 200 state=locked byte=3");
    println!("lock 200 polls=3 (continuing the acquisition)");

    let response = get(server.addr, "/api/status");
    assert_eq!(
        number_field(&response.body, "polls"),
        3,
        "the explicit poll continues the acquisition's count"
    );
    assert_eq!(string_field(&response.body, "state"), "locked");
    assert_eq!(number_field(&response.body, "byte"), 3);

    // A zero-frequency tune is the value the frozen core rejects with
    // XIT_ERR_RANGE (`xit_tune_field_terrestrial`); 473 Hz is 0 kHz and is
    // accepted, so it is asserted as the documented core behaviour instead of
    // being turned into a server-side frequency policy.
    let response = post(server.addr, "/api/tune?band=isdb-t&freq_hz=0");
    assert_eq!(response.status, 400, "a zero frequency is out of range");
    assert_eq!(response.code(), "out_of_range");
    assert_eq!(number_field(&response.body, "status"), -10);
    println!("tune 400 code=out_of_range (freq_hz=0)");

    // A5.2: a failed tune records no tune and clears nothing, so the previous
    // acquisition's lock record still describes the still-current tuning.
    let response = get(server.addr, "/api/status");
    assert_eq!(
        number_field(&response.body, "polls"),
        3,
        "a failed tune keeps the current acquisition's poll count"
    );
    assert_eq!(string_field(&response.body, "state"), "locked");
    println!("failed tune keeps status.lock.polls = 3 (A5.2)");

    let response = post(server.addr, "/api/tune?band=isdb-t&freq_hz=473");
    assert_eq!(response.status, 200, "473 Hz is a 0 kHz field");
    assert_eq!(
        response.body,
        r#"{"band":"isdb-t","freq_hz":473,"wire_field":0,"wire_units":"khz"}"#
    );
    println!("tune 200 freq_hz=473 wire_field=0 (the frozen core accepts it)");

    let response = get(server.addr, "/api/status");
    assert_eq!(number_field(&response.body, "freq_hz"), 473);
    assert_eq!(number_field(&response.body, "wire_field"), 0);
    // A5.2: a successful tune starts a new acquisition. FIX2C runs two
    // acquisitions (post-tune and post-retune), so the counter is back at 2
    // even though the previous record had reached 3.
    assert_eq!(
        number_field(&response.body, "polls"),
        2,
        "a successful tune resets the acquisition counter"
    );
    assert_eq!(string_field(&response.body, "state"), "locked");
    println!("status after 473 Hz: freq_hz=473 wire_field=0");
    println!("status.lock.polls = 2 (reset by tune; post-tune + post-retune)");

    let response = post(server.addr, "/api/tune?band=isdb-c&freq_hz=473142000");
    assert_eq!(response.status, 400, "POST /api/tune with an unknown band");
    assert_eq!(response.code(), "bad_band");
    println!("tune 400 code=bad_band");

    let response = post(server.addr, "/api/tune");
    assert_eq!(response.status, 400, "POST /api/tune without parameters");
    assert_eq!(response.code(), "bad_request");
    println!("tune 400 code=bad_request (missing parameters)");

    let response = post(server.addr, "/api/tune?band=isdb-t&freq_hz=abc");
    assert_eq!(response.status, 400, "POST /api/tune with a bad frequency");
    assert_eq!(response.code(), "bad_request");

    let response = get(server.addr, "/api/nowhere");
    assert_eq!(response.status, 404);
    assert_eq!(response.code(), "not_found");
    assert!(response.body.contains("\"status\":null"));
    println!("unknown 404 code=not_found");

    let response = get(server.addr, "/api/init");
    assert_eq!(response.status, 405);
    assert_eq!(response.header("allow"), Some("POST"));
    assert_eq!(response.code(), "method_not_allowed");
    println!("init 405 code=method_not_allowed");

    let response = post(server.addr, "/api/lock");
    assert_eq!(response.status, 405);
    assert_eq!(response.header("allow"), Some("GET"));

    let get_response = get(server.addr, "/api/status");
    let response = head(server.addr, "/api/status");
    assert_eq!(response.status, 200);
    assert_eq!(response.header("content-type"), Some(JSON_TYPE));
    assert_eq!(
        response.header("content-length"),
        get_response.header("content-length"),
        "HEAD reports the Content-Length a GET would return"
    );
    assert!(response.body.is_empty(), "HEAD carries no body");
    println!("status HEAD 200 (no body)");

    let response = send(
        server.addr,
        "POST /api/init HTTP/1.1\r\nHost: xit-server\r\nContent-Length: 1\r\nConnection: close\r\n\r\nx",
    );
    assert_eq!(response.status, 400, "a request body is refused");
    assert_eq!(response.code(), "bad_request");
    println!("request-body 400 code=bad_request");

    let response = send(server.addr, "GARBAGE\r\n\r\n");
    assert_eq!(response.status, 400, "a malformed request line");
    assert_eq!(response.code(), "bad_request");
    println!("malformed 400 code=bad_request");

    let long_line = format!(
        "GET /{} HTTP/1.1\r\nHost: xit-server\r\n\r\n",
        "a".repeat(2100)
    );
    let response = send(server.addr, &long_line);
    assert_eq!(response.status, 431, "a request line over 2 KiB");
    assert_eq!(response.code(), "header_too_large");
    println!("long-request-line 431 code=header_too_large");

    let long_headers = format!(
        "GET /api/status HTTP/1.1\r\nHost: xit-server\r\nX-Long: {}\r\n\r\n",
        "b".repeat(8_500)
    );
    let response = send(server.addr, &long_headers);
    assert_eq!(response.status, 431, "a header block over 8 KiB");
    assert_eq!(response.code(), "header_too_large");
    println!("long-headers 431 code=header_too_large");

    // --- M4: the page, the playlist, the stream control, the writer --------
    let response = get(server.addr, "/");
    assert_eq!(response.status, 200, "GET / serves the page");
    assert_eq!(response.header("content-type"), Some(HTML_TYPE));
    assert_eq!(response.header("cache-control"), Some("no-store"));
    let length: usize = response
        .header("content-length")
        .expect("Content-Length")
        .parse()
        .expect("a decimal Content-Length");
    assert_eq!(length, response.body.len(), "the page's Content-Length");
    assert!(
        response.body.contains("<video id=\"player\""),
        "the page is the viewing screen: it carries the player element"
    );
    assert!(
        response.body.contains("/hls/live.m3u8"),
        "the player is wired to the HLS playlist"
    );
    println!("root 200 text/html (viewing screen)");

    let head_response = head(server.addr, "/");
    assert_eq!(head_response.status, 200, "HEAD / answers as GET");
    assert_eq!(
        head_response.header("content-length"),
        response.header("content-length"),
        "HEAD / reports the page's length"
    );
    assert!(head_response.body.is_empty(), "HEAD / carries no body");
    println!("root HEAD 200 (no body)");

    let response = get(server.addr, "/stream.m3u");
    assert_eq!(response.status, 200);
    assert_eq!(response.header("content-type"), Some(M3U_TYPE));
    assert_eq!(response.header("cache-control"), Some("no-store"));
    assert_eq!(response.body, PLAYLIST_BODY, "exactly three lines");
    let length: usize = response
        .header("content-length")
        .expect("Content-Length")
        .parse()
        .expect("a decimal Content-Length");
    assert_eq!(length, PLAYLIST_BODY.len(), "the playlist's length");
    println!("m3u 200 audio/x-mpegurl");

    let response = get(server.addr, "/stream.ts");
    assert_eq!(response.status, 409, "the stream is not started yet");
    assert_eq!(response.code(), "stream_not_started");
    println!("stream.ts 409 code=stream_not_started");

    // M6 (A6.2): query syntax is still checked before state, so a `pids`
    // request without a list is 400 `missing_pids` even on a stopped stream…
    let response = get(server.addr, "/stream.ts?profile=pids");
    assert_eq!(response.status, 400, "profile=pids needs a list");
    assert_eq!(response.code(), "missing_pids");
    println!("stream.ts 400 code=missing_pids (before the state check)");

    // …while a syntactically valid pids request keeps the M4 state check.
    let response = get(server.addr, "/stream.ts?profile=pids&pids=0x100");
    assert_eq!(
        response.status, 409,
        "a valid list still needs a running stream"
    );
    assert_eq!(response.code(), "stream_not_started");
    println!("stream.ts 409 code=stream_not_started (valid pids list)");

    let response = post(server.addr, "/api/stream");
    assert_eq!(response.status, 400, "POST /api/stream without an action");
    assert_eq!(response.code(), "bad_request");
    println!("stream 400 code=bad_request (action missing)");

    let response = post(server.addr, "/api/stream?action=pause");
    assert_eq!(response.status, 400, "an unknown action is refused");
    assert_eq!(response.code(), "bad_request");

    let response = get(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 405, "stream control is POST only");
    assert_eq!(response.header("allow"), Some("POST"));

    let response = head(server.addr, "/stream.ts");
    assert_eq!(response.status, 405, "HEAD is not supported here");
    assert_eq!(response.header("allow"), Some("GET"));
    println!("stream.ts HEAD 405 allow=GET");

    let response = post(server.addr, "/api/stream?action=stop");
    assert_eq!(response.status, 200, "stop is idempotent when stopped");
    assert_eq!(response.body, r#"{"running":false}"#);
    println!("stream 200 action=stop (not running: idempotent)");

    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200);
    assert_eq!(response.body, r#"{"running":true}"#);
    println!("stream 200 action=start");

    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200, "start is idempotent while running");
    assert_eq!(response.body, r#"{"running":true}"#);
    println!("stream 200 action=start (idempotent)");

    // M6 (A6.2): the run itself is profile-less — the profile is per client —
    // so a stray profile/pids parameter on the control route changes nothing.
    let response = post(
        server.addr,
        "/api/stream?action=start&profile=pids&pids=0x100",
    );
    assert_eq!(
        response.status, 200,
        "stream control ignores profile parameters"
    );
    assert_eq!(response.body, r#"{"running":true}"#);
    println!("stream 200 action=start (profile is per client)");

    let response = post(server.addr, "/api/tune?band=isdb-t&freq_hz=473142000");
    assert_eq!(response.status, 409, "tune is refused while streaming");
    assert_eq!(response.code(), "stream_running");
    println!("tune 409 code=stream_running (while streaming)");

    let response = get(server.addr, "/api/lock");
    assert_eq!(response.status, 409, "lock is refused while streaming");
    assert_eq!(response.code(), "stream_running");
    println!("lock 409 code=stream_running (while streaming)");

    let response = post(server.addr, "/api/init");
    assert_eq!(response.status, 409, "init is refused while streaming");
    assert_eq!(response.code(), "stream_running");

    // M6 (A6.2): the `pids` query rules, with the stream running, so each
    // refusal below is a query answer and never a state answer.
    let response = get(server.addr, "/stream.ts?profile=pids&pids=");
    assert_eq!(response.status, 400, "an empty list is missing, not bad");
    assert_eq!(response.code(), "missing_pids");
    println!("stream.ts 400 code=missing_pids (empty list)");

    for path in [
        "/stream.ts?profile=pids&pids=0x2000",
        "/stream.ts?profile=pids&pids=8192",
        "/stream.ts?profile=pids&pids=0x",
        "/stream.ts?profile=pids&pids=0x100,",
        "/stream.ts?profile=pids&pids=0x100,0xzz",
    ] {
        let response = get(server.addr, path);
        assert_eq!(response.status, 400, "GET {path}");
        assert_eq!(response.code(), "bad_pid", "GET {path}");
    }
    println!("stream.ts 400 code=bad_pid");

    // `pids` is only meaningful with `profile=pids`; with any other profile it
    // is refused rather than silently ignored (A6.2).
    for path in [
        "/stream.ts?pids=0x100",
        "/stream.ts?profile=full&pids=0x100",
        "/stream.ts?profile=4k&pids=0x100",
    ] {
        let response = get(server.addr, path);
        assert_eq!(response.status, 400, "GET {path}");
        assert_eq!(response.code(), "bad_profile", "GET {path}");
    }
    println!("stream.ts 400 code=bad_profile (pids without profile=pids)");

    let response = get(server.addr, "/stream.ts?profile=transcode");
    assert_eq!(response.status, 501, "transcode is not in this build");
    assert_eq!(response.code(), "profile_unavailable");

    // The profile refusal wins over the list, and no stream is delivered either
    // way, so nothing unfiltered can leak (see REPORT-STEP2-M6.md section 4).
    let response = get(server.addr, "/stream.ts?profile=transcode&pids=0x100");
    assert_eq!(response.status, 501, "transcode keeps its refusal");
    assert_eq!(response.code(), "profile_unavailable");
    println!("stream.ts 501 code=profile_unavailable (transcode+pids)");

    let response = get(server.addr, "/stream.ts?profile=4k");
    assert_eq!(response.status, 400, "an unknown profile");
    assert_eq!(response.code(), "bad_profile");
    println!("stream.ts 400 code=bad_profile");

    let response = get(server.addr, "/api/status");
    assert!(bool_field(&response.body, "running"));
    println!("status.stream.running = true");

    // One prompt client: the stream is chunked, packet-aligned and counted.
    let mut client = StreamClient::open(server.addr, "/stream.ts");
    assert_eq!(client.status, 200);
    assert_eq!(client.header("content-type"), Some(TS_TYPE));
    assert_eq!(client.header("transfer-encoding"), Some("chunked"));
    assert_eq!(client.header("cache-control"), Some("no-store"));
    assert_eq!(client.header("x-content-type-options"), Some("nosniff"));
    assert_eq!(client.header("connection"), Some("close"));
    assert_eq!(
        client.header("content-length"),
        None,
        "a chunked response carries no Content-Length"
    );
    println!("stream.ts 200 type=video/mp2t");

    let mut received = Vec::new();
    let mut chunk_sizes = Vec::new();
    for _ in 0..4 {
        let chunk = client
            .next_chunk()
            .expect("the stream runs until the stop is served");
        assert!(!chunk.is_empty(), "a chunk carries at least one packet");
        chunk_sizes.push(chunk.len());
        received.extend_from_slice(&chunk);
    }

    let response = get(server.addr, "/api/status");
    assert_eq!(number_field(&response.body, "clients"), 1);
    assert_eq!(client_drop_entries(&response.body), 1);
    assert_eq!(number_field(&response.body, "dropped_bytes"), 0);
    println!("status.stream.clients = 1");
    println!("status.stream.client_drops = 1 entry");

    let response = get(server.addr, "/stream.m3u");
    assert_eq!(response.status, 200, "the playlist never changes state");

    let response = post(server.addr, "/api/stream?action=stop");
    assert_eq!(response.status, 200);
    assert_eq!(response.body, r#"{"running":false}"#);
    println!("stream 200 action=stop");

    // The stop ends the response: drain the rest, including the terminator.
    while let Some(chunk) = client.next_chunk() {
        chunk_sizes.push(chunk.len());
        received.extend_from_slice(&chunk);
    }
    assert!(
        chunk_sizes.iter().all(|size| *size % 188 == 0),
        "every chunk is a whole number of packets: {chunk_sizes:?}"
    );
    assert!(
        chunk_sizes.iter().all(|size| *size <= READ_CHUNK),
        "no chunk exceeds the read geometry: {chunk_sizes:?}"
    );
    assert_eq!(received.len() % 188, 0, "the stream is packet aligned");
    assert!(
        received.iter().step_by(188).all(|byte| *byte == 0x47),
        "the core's byte-0 repair reached every packet"
    );
    assert!(!received.is_empty(), "the client received stream bytes");
    println!(
        "stream.ts bytes={} packets={} chunks={}",
        received.len(),
        received.len() / 188,
        chunk_sizes.len()
    );

    let response = get(server.addr, "/api/status");
    assert!(!bool_field(&response.body, "running"));
    assert_eq!(string_field(&response.body, "stopped_reason"), "api_stop");
    println!("status.stream.stopped_reason = api_stop");
    assert_eq!(number_field(&response.body, "clients"), 0);
    assert_eq!(client_drop_entries(&response.body), 0);
    assert_eq!(
        number_field(&response.body, "bytes") as usize,
        received.len(),
        "stream.bytes counts exactly what the writer delivered"
    );
    assert_eq!(
        number_field(&response.body, "packets") as usize,
        received.len() / 188,
        "stream.packets matches stream.bytes"
    );

    let response = get(server.addr, "/stream.ts");
    assert_eq!(response.status, 409, "a stopped stream is not served");
    assert_eq!(response.code(), "stream_not_started");

    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    println!("shutdown SIGTERM exit=0");
    let log = server.log_contents();
    assert!(
        log.contains("listening on"),
        "the log records the listen address:\n{log}"
    );
    assert!(
        log.contains("shutdown complete"),
        "the log records the shutdown:\n{log}"
    );
    assert!(
        log.contains("Z info: listening on"),
        "every line is timestamped before its level:\n{log}"
    );
    assert!(
        !log.contains(" debug: "),
        "the default level filters debug lines:\n{log}"
    );
    println!("loglevel default has timestamps, no debug lines");
    server.cleanup();
}

// [CCP-25] T-RUST-1: two consecutive satellite tunes through the FFI history.
// The first is cold (198 frames) and the second is warm (35), but this layer
// exposes neither count; the 200 and the exact tune body prove the satellite
// request/response plumbing and that the warm decision does not error.
fn sat_tune_instance() {
    let server = Server::start(&[]);

    let response = post(server.addr, "/api/tune?band=isdb-s&freq_hz=11996000000");
    assert_eq!(response.status, 200, "POST /api/tune satellite (cold)");
    assert_eq!(response.body, SAT_TUNE_BODY_329500);
    println!("sat tune 200 band=isdb-s freq_hz=11996000000 wire_field=329500 cold");

    let response = post(server.addr, "/api/tune?band=isdb-s&freq_hz=12291000000");
    assert_eq!(response.status, 200, "POST /api/tune satellite (warm)");
    assert_eq!(response.body, SAT_TUNE_BODY_403250);
    println!("sat tune 200 band=isdb-s freq_hz=12291000000 wire_field=403250 warm");

    server.cleanup();
}

fn no_init_instance() {
    let mut server = Server::start(&["--no-init"]);

    let response = get(server.addr, "/api/status");
    assert_eq!(response.status, 200);
    assert_eq!(normalize_status(&response.body), STATUS_NO_INIT);
    let initialised = bool_field(&response.body, "initialised");
    assert!(!initialised, "--no-init skips the startup replay");
    println!("no-init status.device.initialised = {initialised}");

    let response = post(server.addr, "/api/tune?band=isdb-t&freq_hz=473142000");
    assert_eq!(response.status, 409, "tune before init is refused");
    assert_eq!(response.code(), "not_initialised");
    println!("no-init tune 409 code=not_initialised");

    let response = get(server.addr, "/api/lock");
    assert_eq!(response.status, 409, "lock before init is refused");
    assert_eq!(response.code(), "not_initialised");
    println!("no-init lock 409 code=not_initialised");

    // [FIX4] The scan needs the captured init replay, exactly like a tune.
    let response = post(server.addr, "/api/scan");
    assert_eq!(response.status, 409, "scan before init is refused");
    assert_eq!(response.code(), "not_initialised");
    println!("no-init scan 409 code=not_initialised");
    let response = get(server.addr, "/api/scan");
    assert_eq!(
        response.status, 200,
        "the scan document is readable uninitialised"
    );
    assert_eq!(string_field(&response.body, "state"), "idle");

    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 409, "stream start before init is refused");
    assert_eq!(response.code(), "not_initialised");
    println!("no-init stream 409 code=not_initialised");

    let response = post(server.addr, "/api/init");
    assert_eq!(response.status, 200);
    assert_eq!(response.body, r#"{"initialised":true}"#);
    println!("no-init init 200 initialised=true");

    let response = post(server.addr, "/api/tune?band=isdb-t&freq_hz=473142000");
    assert_eq!(response.status, 200);
    assert_eq!(response.body, TUNE_BODY);
    println!("no-init tune 200 band=isdb-t freq_hz=473142000 wire_field=473142");

    let response = get(server.addr, "/api/status");
    let initialised = bool_field(&response.body, "initialised");
    assert!(initialised);
    assert_eq!(string_field(&response.body, "band"), "isdb-t");
    assert_eq!(number_field(&response.body, "freq_hz"), 473_142_000);
    println!("no-init status.device.initialised = {initialised}");

    // An untuned stream is allowed: the pin lists no such failure, so starting
    // without a tune is the operator's choice (the fake does not care).
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200, "starting does not require a tune");
    assert_eq!(response.body, r#"{"running":true}"#);
    let response = post(server.addr, "/api/stream?action=stop");
    assert_eq!(response.status, 200);

    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    println!("no-init shutdown SIGTERM exit=0");
    server.cleanup();
}

/// A third instance at `--log-level debug`: the request, job and config lines
/// of `BRIEF-M3-LOG.md` item 3 must be in the log, stream jobs included.
fn loglevel_instance() {
    let mut server = Server::start(&["--log-level", "debug", "--no-init"]);

    let response = get(server.addr, "/api/status");
    assert_eq!(response.status, 200, "GET /api/status at level debug");
    assert!(!bool_field(&response.body, "initialised"));

    let response = post(server.addr, "/api/init");
    assert_eq!(response.status, 200, "POST /api/init at level debug");
    assert_eq!(response.body, r#"{"initialised":true}"#);

    let response = post(server.addr, "/api/tune?band=isdb-t&freq_hz=473142000");
    assert_eq!(response.status, 200, "POST /api/tune at level debug");
    assert_eq!(response.body, TUNE_BODY);

    let response = get(server.addr, "/api/lock");
    assert_eq!(response.status, 200, "GET /api/lock at level debug");
    assert_eq!(response.body, LOCK_BODY);

    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200, "stream start at level debug");
    let response = post(server.addr, "/api/stream?action=stop");
    assert_eq!(response.status, 200, "stream stop at level debug");
    // Leave a stream running for the SIGTERM: S17 with a stream active, and the
    // shutdown path's own stream-stop line.
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200, "the stream restarts after a stop");

    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    let log = server.log_contents();
    assert!(
        log.lines().any(|line| {
            line.contains(" debug: request peer=")
                && line.contains("method=GET path=/api/status status=200")
        }),
        "the debug level logs every request with its status:\n{log}"
    );
    // [INVESTIGATE] Control requests that change the tuner/stream are also
    // attributed at the default level: peer + path + query.
    assert!(
        log.lines().any(|line| {
            line.contains(" info: request peer=")
                && line.contains("path=/api/stream")
                && line.contains("query=action=stop")
        }),
        "the info level attributes a stream stop to a peer:\n{log}"
    );
    assert!(
        log.contains(" debug: job tune start band=isdb-t freq_hz=473142000"),
        "the debug level logs the tune job start line:\n{log}"
    );
    assert!(
        log.lines()
            .any(|line| line.contains(" debug: job tune ok elapsed_ms=")),
        "the debug level logs the tune job success line:\n{log}"
    );
    // A5.6: the post-tune loop emits exactly one debug line at its end,
    // carrying the settled state and the poll count (the fake locks at once).
    assert!(
        log.lines()
            .any(|line| line.contains(" debug: lock settled state=locked polls=1")),
        "the post-tune lock loop logs its settle:\n{log}"
    );
    assert!(
        log.contains(" debug: job stream start urb_count=4 urb_size=16384"),
        "the debug level logs the stream start line:\n{log}"
    );
    assert!(
        log.lines()
            .any(|line| line.contains(" debug: job stream stop")),
        "the debug level logs the stream stop line:\n{log}"
    );
    assert!(
        log.lines()
            .any(|line| line.contains(" info: stream stopped for shutdown")),
        "the shutdown path records the stream stop:\n{log}"
    );
    let config = format!(
        " debug: config backend=fake listen={} log_level=debug ring_bytes=4194280 no_init=true",
        server.addr
    );
    assert!(
        log.contains(config.as_str()),
        "the debug level logs the startup config line:\n{log}"
    );
    println!("loglevel debug lines present");
    server.cleanup();
}

/// [ENRICH] `GET /thumbs/<band>-<freq>-<service>.jpg` serves a stored still
/// with `image/jpeg`, and every other name (including traversal) is a clean
/// 404. The store is pre-seeded, so no tuner or scan is involved.
#[test]
fn thumbs_route_serves_stored_stills_and_refuses_everything_else() {
    let root = env::temp_dir().join(format!("xit-enrich-thumbs-{}", std::process::id()));
    let _ = fs::remove_dir_all(&root);
    fs::create_dir_all(root.join("thumbs")).expect("create the thumbs dir");
    let store_path = root.join("xit-scan-results.json");
    let name = "isdb-t-473142000-1065.jpg";
    let mut jpeg = vec![0xFFu8, 0xD8, 0xFF, 0xE0];
    jpeg.resize(600, 0x00);
    fs::write(root.join("thumbs").join(name), &jpeg).expect("write the still");
    let store = r#"{"version":1,"targets":{"terrestrial":{"target":"terrestrial","scanned_at":1,"listings_refreshed_at":null,"results":[{"plan":"terrestrial","band":"isdb-t","label":"ch13","channel":13,"freq_hz":473142000,"lock":"locked","agc":3,"acquire_ms":10,"services":[{"service_id":1065,"service_name":"X","provider_name":null,"now_title":"T","now_start":1794513300,"now_end":1794524400,"now_desc":"seed short","now_desc_long":"seed long","thumb":null}]}]}}}"#;
    fs::write(&store_path, store).expect("write the store");

    let mut server = Server::start(&["--scan-store", store_path.to_str().expect("utf-8")]);
    let response = get(server.addr, &format!("/thumbs/{name}"));
    assert_eq!(response.status, 200, "the stored still is served");
    assert_eq!(
        response.header("content-type"),
        Some("image/jpeg"),
        "the still's content type"
    );
    assert!(
        response.body.len() >= 600,
        "the body reaches the client: {}",
        response.body.len()
    );

    let missing = get(server.addr, "/thumbs/isdb-t-473142000-9999.jpg");
    assert_eq!(missing.status, 404, "an absent still is a 404");
    assert_eq!(missing.code(), "thumb_not_found");
    for bad in [
        "/thumbs/../../etc/passwd",
        "/thumbs/isdb-t-473142000-1065.png",
        "/thumbs/other-473142000-1065.jpg",
        "/thumbs/isdb-t-x-1065.jpg",
    ] {
        let response = get(server.addr, bad);
        assert_eq!(response.status, 404, "{bad} is not a generated name");
    }

    // The JSON store also re-derives the thumb URL from the stored row and
    // the file on disk (the stored member was null).
    let scan = get(server.addr, "/api/scan");
    assert!(
        scan.body.contains(&format!("\"thumb\":\"/thumbs/{name}\"")),
        "the reloaded store derives the thumb URL: {}",
        scan.body
    );
    /* [ENRICH2] Both descriptions survive the store reload and reach the
     * scan document. */
    assert!(
        scan.body.contains("\"now_desc\":\"seed short\""),
        "the reloaded store keeps now_desc: {}",
        scan.body
    );
    assert!(
        scan.body.contains("\"now_desc_long\":\"seed long\""),
        "the reloaded store keeps now_desc_long: {}",
        scan.body
    );

    let _ = server.terminate();
    server.cleanup();
    let _ = fs::remove_dir_all(&root);
}

/// [FIX2C] A device that accepts the URBs but never delivers a byte must make
/// the start job fail fast (inside its 5 s bound) with a clear error, and the
/// following stop must still answer 200. `--fake-bps 1` keeps the fake's first
/// buffer 16,384 s away, which is the silent-device case without hardware.
#[test]
fn stream_start_fails_fast_without_data() {
    let server = Server::start(&["--fake-bps", "1"]);
    let response = post(server.addr, "/api/tune?band=isdb-t&freq_hz=539142000");
    assert_eq!(response.status, 200, "tune on the silent fake");

    let started = Instant::now();
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(
        response.status, 504,
        "a started-but-silent stream is a device timeout: {}",
        response.body
    );
    assert_eq!(response.code(), "device_timeout");
    assert!(
        response.body.contains("no data arrived"),
        "the error names the first-data window: {}",
        response.body
    );
    assert!(
        started.elapsed() < Duration::from_secs(5),
        "the start job must not sit until the 5 s bound: {:?}",
        started.elapsed()
    );

    let response = post(server.addr, "/api/stream?action=stop");
    assert_eq!(
        response.status, 200,
        "stop after a failed start is idempotent: {}",
        response.body
    );
    assert!(!bool_field(&response.body, "running"));
    println!("silent start failed in {:?}; stop 200", started.elapsed());
    server.cleanup();
}

/// The two S9 fake geometries end to end through the server.
///
/// This is deterministic because a stream is only pumped while a client is
/// attached, so the ring holds the whole finite run until the client registers.
fn aligned_geometry_instance() {
    let mut server = Server::start(&["--fake-buffers", "8", "--fake-buffer-size", "16544"]);
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200);
    let mut client = StreamClient::open(server.addr, "/stream.ts");
    assert_eq!(client.status, 200);
    let (body, chunks) = client.read_to_end();
    assert_eq!(body.len(), 132_352, "S9: 8 x 16,544 bytes, no carry");
    assert_eq!(body.len() % 188, 0);
    assert_eq!(body.len() / 188, 704);
    assert!(body.iter().step_by(188).all(|byte| *byte == 0x47));
    assert!(chunks.iter().all(|size| *size % 188 == 0));
    assert!(chunks.iter().all(|size| *size <= READ_CHUNK));
    let response = get(server.addr, "/api/status");
    assert!(!bool_field(&response.body, "running"));
    assert_eq!(
        number_field(&response.body, "bytes"),
        132_352,
        "the server delivered the whole aligned run"
    );
    assert_eq!(number_field(&response.body, "packets"), 704);
    assert_eq!(number_field(&response.body, "dropped_bytes"), 0);
    assert_eq!(number_field(&response.body, "clients"), 0);
    assert_eq!(client_drop_entries(&response.body), 0);
    // The fake's finite run ends on the device side, which A4.3 labels
    // `device_error`; the choice is reviewed, not asserted as device evidence
    // (S-gates never depend on this value).
    let reason = string_field(&response.body, "stopped_reason");
    assert_eq!(reason, "device_error");
    println!("geometry 16544 bytes=132352 packets=704 drops=0");
    println!("geometry 16544 stopped_reason = device_error");
    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    server.cleanup();

    // The carry path: 4 x 16,384 in, 348 whole packets = 65,424 bytes out.
    let mut server = Server::start(&["--fake-buffers", "4", "--fake-buffer-size", "16384"]);
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200);
    let mut client = StreamClient::open(server.addr, "/stream.ts");
    assert_eq!(client.status, 200);
    let (body, _chunks) = client.read_to_end();
    assert_eq!(body.len(), 65_424, "S9: 4 x 16,384 bytes, carry path");
    assert_eq!(body.len() % 188, 0);
    assert_eq!(body.len() / 188, 348);
    assert!(body.iter().step_by(188).all(|byte| *byte == 0x47));
    let response = get(server.addr, "/api/status");
    assert_eq!(number_field(&response.body, "packets"), 348);
    assert_eq!(number_field(&response.body, "dropped_bytes"), 0);
    println!("geometry 16384 bytes=65424 packets=348 drops=0");
    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    server.cleanup();
}

/// M6: profile P1 end to end against the fake backend.
///
/// The fake's pattern is not a valid multiplex and is not changed, so *selection
/// correctness* is pinned by the `pids.rs` unit tests and by the hub's
/// two-client test. What this instance proves is the HTTP contract: a
/// syntax-valid list streams (200, chunked, `video/mp2t`), the delivered subset
/// is packet aligned and every delivered packet carries a requested PID, a list
/// that cannot match the fake delivers nothing, and the status counters count
/// post-filter bytes (A6.3).
fn pids_instance() {
    let mut server = Server::start(&["--fake-buffers", "8", "--fake-buffer-size", "16544"]);

    // The first packet of the fake's pattern has PID 0x0A11: xit_fake.c writes
    // the marker at every 188-byte boundary, `(position * 7 + 3) & 0xFF`
    // everywhere else, and the core repairs byte 0 to 0x47. Bytes 1 and 2 are
    // therefore 0x0A and 0x11, and the PID extraction keeps both.
    const FAKE_FIRST_PID: u16 = 0x0A11;

    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200);
    let mut client = StreamClient::open(server.addr, "/stream.ts?profile=pids&pids=0x0a11,0x100");
    assert_eq!(client.status, 200, "a valid pids list streams");
    assert_eq!(client.header("content-type"), Some(TS_TYPE));
    assert_eq!(client.header("transfer-encoding"), Some("chunked"));
    assert_eq!(client.header("cache-control"), Some("no-store"));
    let (body, chunks) = client.read_to_end();
    assert_eq!(body.len() % 188, 0, "P1 output is packet aligned");
    assert!(!body.is_empty(), "the fake's first packet has PID 0x0a11");
    assert!(chunks.iter().all(|size| *size % 188 == 0));
    let delivered: Vec<u16> = body
        .as_chunks::<188>()
        .0
        .iter()
        .map(|packet| ((u16::from(packet[1]) & 0x1F) << 8) | u16::from(packet[2]))
        .collect();
    assert!(
        delivered
            .iter()
            .all(|pid| *pid == FAKE_FIRST_PID || *pid == 0x100),
        "only requested PIDs are delivered: {delivered:?}"
    );
    assert!(
        body.iter().step_by(188).all(|byte| *byte == 0x47),
        "the delivered packets are whole and unchanged"
    );
    println!(
        "stream.ts 200 profile=pids bytes={} packets={}",
        body.len(),
        body.len() / 188
    );
    let response = get(server.addr, "/api/status");
    assert_eq!(
        number_field(&response.body, "bytes") as usize,
        body.len(),
        "status.bytes counts the post-filter delivery"
    );
    assert_eq!(
        number_field(&response.body, "packets") as usize,
        body.len() / 188
    );

    // A list the fake cannot produce: still a legitimate 200 whose body is 0
    // bytes long (S15's `0x1ffe` case; a multiple of 188 includes zero).
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(
        response.status, 200,
        "the stream restarts after the device end"
    );
    let mut client = StreamClient::open(server.addr, "/stream.ts?profile=pids&pids=0x1ffe");
    assert_eq!(client.status, 200);
    let (body, chunks) = client.read_to_end();
    assert_eq!(body.len() % 188, 0);
    assert!(body.is_empty(), "the fake pattern has no 0x1ffe packet");
    assert!(chunks.is_empty(), "no chunk is written for no packets");
    println!("stream.ts 200 profile=pids&pids=0x1ffe bytes=0");
    let response = get(server.addr, "/api/status");
    assert_eq!(number_field(&response.body, "bytes"), 0);
    assert_eq!(number_field(&response.body, "packets"), 0);

    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    server.cleanup();
}

/// `--decoder cat`: pipes the stream through `cat` and delivers packet-aligned TS.
fn decoder_cat_instance() {
    let mut server = Server::start(&["--decoder", "cat"]);
    let response = get(server.addr, "/api/status");
    assert_eq!(response.status, 200);
    assert!(
        response.body.contains(
            r#""descramble":{"enabled":true,"card":"ok","keys":"waiting","state":"waiting_psi","psi":"unknown","backend":"external","transform":"cat""#
        ),
        "decoder status: {}",
        response.body
    );

    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200);

    let mut client = StreamClient::open(server.addr, "/stream.ts");
    assert_eq!(client.status, 200);
    let first = client.next_chunk().expect("a decoded chunk");
    assert_eq!(first.len() % 188, 0, "decoder output stays packet aligned");
    assert!(!first.is_empty(), "the fake stream reached the client via cat");
    assert!(
        first.iter().step_by(188).all(|byte| *byte == 0x47),
        "cat preserved the repaired 0x47 grid"
    );

    let response = post(server.addr, "/api/stream?action=stop");
    assert_eq!(response.status, 200);
    let mut body = first;
    while let Some(chunk) = client.next_chunk() {
        body.extend_from_slice(&chunk);
    }
    assert_eq!(body.len() % 188, 0, "decoder output stays packet aligned");

    let response = get(server.addr, "/api/status");
    assert!(response.body.contains(r#""descramble":{"enabled":true"#));
    assert!(
        number_field(&response.body, "input_bytes") >= body.len() as i64,
        "decoder saw at least what the client got: {}",
        response.body
    );
    assert!(
        number_field(&response.body, "output_bytes") >= body.len() as i64,
        "decoder emitted at least what the client got: {}",
        response.body
    );
    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    server.cleanup();
}

/// `--decoder false`: decoder exits immediately; stream stops with `decoder_error`
/// and never passes scrambled/un-decoded TS through.
fn decoder_false_instance() {
    let mut server = Server::start(&["--decoder", "false"]);
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200);

    let deadline = Instant::now() + Duration::from_secs(5);
    let mut body = String::new();
    while Instant::now() < deadline {
        let response = get(server.addr, "/api/status");
        assert_eq!(response.status, 200);
        body = response.body;
        if body.contains(r#""stopped_reason":"decoder_error""#) {
            break;
        }
        thread::sleep(Duration::from_millis(20));
    }
    assert!(
        body.contains(r#""stopped_reason":"decoder_error""#),
        "expected decoder_error in /api/status: {body}"
    );
    assert!(
        body.contains(r#""state":"error""#),
        "expected descramble state=error in /api/status: {body}"
    );
    assert_eq!(number_field(&body, "output_bytes"), 0);

    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    server.cleanup();
}

/// Two clients on one finite run: both are served, and the later one sees a
/// suffix of the same byte stream (the fan-out pin, S12's amended form).
fn fanout_instance() {
    const BUFFERS: usize = 100;
    const BUFFER_SIZE: usize = 16_544;
    const TOTAL: usize = BUFFERS * BUFFER_SIZE;

    let mut server = Server::start(&["--fake-buffers", "100", "--fake-buffer-size", "16544"]);
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200);

    let mut first = StreamClient::open(server.addr, "/stream.ts");
    let mut second = StreamClient::open(server.addr, "/stream.ts");
    assert_eq!(first.status, 200, "the first client is served");
    assert_eq!(
        second.status, 200,
        "a second client is served too: there is no 409 stream_busy"
    );

    // Reading the first to the end holds the second in its (4 MiB) queue: the
    // whole run is smaller than one queue, so nothing is dropped.
    let (first_body, first_chunks) = first.read_to_end();
    let (second_body, second_chunks) = second.read_to_end();
    for (name, body, chunks) in [
        ("first", &first_body, &first_chunks),
        ("second", &second_body, &second_chunks),
    ] {
        assert_eq!(body.len() % 188, 0, "{name} client is packet aligned");
        assert!(
            body.iter().step_by(188).all(|byte| *byte == 0x47),
            "{name} client sees repaired packets"
        );
        assert!(chunks.iter().all(|size| *size % 188 == 0));
        assert!(!body.is_empty(), "{name} client received stream bytes");
    }
    let (long, short) = if first_body.len() >= second_body.len() {
        (&first_body, &second_body)
    } else {
        (&second_body, &first_body)
    };
    assert!(
        long.ends_with(short),
        "a client that registered later sees a suffix of the same stream"
    );
    assert!(
        long.len() + short.len() >= TOTAL,
        "both clients were fed the same finite run: {} + {} < {TOTAL}",
        long.len(),
        short.len()
    );
    println!(
        "fanout bytes client1={} client2={} total={TOTAL}",
        first_body.len(),
        second_body.len()
    );

    let response = get(server.addr, "/api/status");
    assert!(!bool_field(&response.body, "running"));
    assert_eq!(
        string_field(&response.body, "stopped_reason"),
        "device_error",
        "the finite run ended on the device side"
    );
    assert_eq!(number_field(&response.body, "clients"), 0);
    assert_eq!(client_drop_entries(&response.body), 0);
    assert_eq!(
        number_field(&response.body, "bytes") as usize,
        first_body.len() + second_body.len(),
        "stream.bytes sums both writers"
    );
    println!("fanout status.stream.bytes = sum of both clients");

    let response = post(server.addr, "/api/stream?action=stop");
    assert_eq!(response.status, 200, "a device end is idempotent");
    assert_eq!(response.body, r#"{"running":false}"#);
    println!("fanout stop 200 action=stop");

    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    server.cleanup();
}

/// Two clients on an endless run: `clients` is 2, then returns to 0 when they
/// leave, while the stream keeps running and a later stop succeeds.
fn fanout_lifecycle_instance() {
    let mut server = Server::start(&[]);
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200);

    let mut first = StreamClient::open(server.addr, "/stream.ts");
    let mut second = StreamClient::open(server.addr, "/stream.ts");
    assert_eq!(first.status, 200);
    assert_eq!(second.status, 200);

    let response = get(server.addr, "/api/status");
    assert!(bool_field(&response.body, "running"));
    assert_eq!(
        number_field(&response.body, "clients"),
        2,
        "both clients are registered"
    );
    assert_eq!(
        client_drop_entries(&response.body),
        2,
        "one client_drops entry per connected client, in accept order"
    );
    let ids = client_ids(&response.body);
    assert_eq!(ids, vec![1, 2], "ids are server-assigned from 1 in order");
    println!("fanout status.stream.clients = 2");
    println!("fanout status.stream.client_drops = 2 entries");

    let one = first.next_chunk().expect("the first client gets bytes");
    let two = second.next_chunk().expect("the second client gets bytes");
    assert!(!one.is_empty() && !two.is_empty());
    drop(first);
    drop(second);

    let body = wait_for_clients(server.addr, 0, Duration::from_secs(10));
    assert!(
        bool_field(&body, "running"),
        "the stream keeps running with zero clients: {body}"
    );
    println!("fanout after disconnect clients = 0 (stream still running)");

    let response = post(server.addr, "/api/stream?action=stop");
    assert_eq!(response.status, 200);
    assert_eq!(response.body, r#"{"running":false}"#);
    let response = get(server.addr, "/api/status");
    assert_eq!(string_field(&response.body, "stopped_reason"), "api_stop");
    println!("fanout stop 200 action=stop");
    println!("fanout status.stream.stopped_reason = api_stop");

    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    server.cleanup();
}

/// S11's amended form: a slow client sheds its own packets, the C ring drops,
/// and the stream keeps running and answering status throughout.
fn slow_client_instance() {
    let mut server = Server::start(&[
        "--ring-bytes",
        "3760",
        "--fake-buffers",
        "100000",
        "--fake-buffer-size",
        "16544",
    ]);
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200);

    let mut client = StreamClient::open(server.addr, "/stream.ts");
    assert_eq!(client.status, 200);
    let chunk = client.next_chunk();
    let chunk = chunk.expect("one chunk before the client stalls");
    assert!(!chunk.is_empty());
    // Then read nothing at all: the writer's socket buffers fill first (on
    // loopback that is megabytes, several seconds at the fake's pass-through
    // rate), and only then does the client's queue (3,760 bytes, 20 packets)
    // start shedding — so poll the status until both drop counters move,
    // with a generous deadline, instead of sleeping a fixed interval.
    let mut response = get(server.addr, "/api/status");
    let mut dropped_packets = 0;
    for _ in 0..120 {
        assert!(
            bool_field(&response.body, "running"),
            "a slow client never stops the stream: {}",
            response.body
        );
        let drops = client_drops_json(&response.body);
        dropped_packets = number_field(drops, "dropped_packets");
        if dropped_packets > 0 && number_field(&response.body, "dropped_bytes") > 0 {
            break;
        }
        thread::sleep(Duration::from_millis(250));
        response = get(server.addr, "/api/status");
    }
    let ring_dropped = number_field(&response.body, "dropped_bytes");
    assert!(
        ring_dropped > 0,
        "the C ring drops while the client stalls: {}",
        response.body
    );
    let drops = client_drops_json(&response.body);
    let dropped_bytes = number_field(drops, "dropped_bytes");
    assert!(
        dropped_packets > 0,
        "the client's own queue dropped packets: {}",
        response.body
    );
    assert!(dropped_bytes > 0);
    assert_eq!(dropped_bytes, dropped_packets * 188);
    println!("slow-client ring dropped_bytes={ring_dropped}");
    println!("slow-client client dropped_packets={dropped_packets}");

    // Status keeps answering, and the stream answers a stop while it runs.
    let response = post(server.addr, "/api/stream?action=stop");
    assert_eq!(response.status, 200);
    assert_eq!(response.body, r#"{"running":false}"#);
    println!("slow-client stop 200 action=stop");
    let response = get(server.addr, "/api/status");
    assert_eq!(string_field(&response.body, "stopped_reason"), "api_stop");
    assert!(!bool_field(&response.body, "running"));

    drop(client);
    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    println!("slow-client shutdown SIGTERM exit=0");
    server.cleanup();
}

/// One running server process and the address it listens on.
// [FIX2D] A stream whose device is starved (the fake at 20 kB/s) must still
// stop promptly: the stop is a head-of-queue job whose only wait is one pump
// slice plus the FFI's bounded stop, never a lock refresh or an unbounded
// device call. This is the server-level form of the bench's "stop mid-stall".
fn starved_stop_instance() {
    let mut server = Server::start(&["--fake-bps", "20000"]);

    let response = post(server.addr, "/api/tune?band=isdb-t&freq_hz=473142000");
    assert_eq!(response.status, 200, "tune before the starved stream");

    // 16,384 bytes at 20 kB/s is ~0.82 s, inside the start job's 1.5 s window.
    let started = Instant::now();
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200, "a slow-but-live device still starts");
    assert_eq!(response.body, r#"{"running":true}"#);
    println!("starved start 200 in {} ms", started.elapsed().as_millis());

    let mut client = StreamClient::open(server.addr, "/stream.ts");
    assert_eq!(client.status, 200);
    let chunk = client.next_chunk().expect("one chunk before the stop");
    assert!(!chunk.is_empty());
    assert_eq!(chunk.len() % 188, 0);

    let response = get(server.addr, "/api/status");
    assert!(bool_field(&response.body, "running"));
    println!(
        "starved status running bytes={}",
        number_field(&response.body, "bytes")
    );

    let stop_started = Instant::now();
    let response = post(server.addr, "/api/stream?action=stop");
    let elapsed = stop_started.elapsed();
    assert_eq!(response.status, 200, "the stop is served mid-stall");
    assert_eq!(response.body, r#"{"running":false}"#);
    assert!(
        elapsed < Duration::from_secs(1),
        "a starved stop must stay under the 1 s target, took {elapsed:?}"
    );
    println!("starved stop 200 in {} ms", elapsed.as_millis());

    // The writer ends the response after the queued bytes and the terminator.
    while client.next_chunk().is_some() {}

    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    server.cleanup();
}

// [FIX2D] The pump keeps the client at the fake's configured rate while a
// stream runs: one second of reading must deliver about 3.7 MB, not a stalled
// or trickling stream. (The bench's full-rate runner arm is the hardware
// counterpart; this is the local guard that the server no longer starves it.)
fn line_rate_instance() {
    let mut server = Server::start(&["--fake-buffers", "100000"]);

    let response = post(server.addr, "/api/tune?band=isdb-t&freq_hz=473142000");
    assert_eq!(response.status, 200);
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200);

    let mut client = StreamClient::open(server.addr, "/stream.ts");
    assert_eq!(client.status, 200);
    let started = Instant::now();
    let mut received = 0usize;
    while started.elapsed() < Duration::from_secs(1) {
        match client.next_chunk() {
            Some(chunk) => received += chunk.len(),
            None => break,
        }
    }
    println!(
        "line rate bytes={} in {} ms",
        received,
        started.elapsed().as_millis()
    );
    assert!(
        received > 3_000_000,
        "one second at the fake's 3.7 MB/s must deliver ~3.7 MB, got {received}"
    );

    let stop_started = Instant::now();
    let response = post(server.addr, "/api/stream?action=stop");
    assert_eq!(response.status, 200);
    assert!(stop_started.elapsed() < Duration::from_secs(1));
    while client.next_chunk().is_some() {}

    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    server.cleanup();
}

/// [FIX5] The three-target scan's happy path: the store document, the
/// asynchronous job, the duplicate/tune-during-scan refusals, the services on
/// every locked row, and a usable device after the scan.
fn scan_instance() {
    let mut server = Server::start(&["--fake-scan-ms", "20", "--fake-psi"]);

    let body = get(server.addr, "/api/scan").body;
    assert!(body.contains("\"job\":null"), "no job at startup: {body}");
    assert!(body.contains("\"terrestrial\":{\"target\":\"terrestrial\",\"state\":\"idle\""));
    assert!(body.contains("\"bs\":{\"target\":\"bs\",\"state\":\"idle\""));
    assert!(body.contains("\"cs\":{\"target\":\"cs\",\"state\":\"idle\""));
    println!("scan 200 state=idle (three targets)");

    let response = send(
        server.addr,
        "PUT /api/scan HTTP/1.1\r\nHost: xit-server\r\nConnection: close\r\n\r\n",
    );
    assert_eq!(response.status, 405);
    assert_eq!(response.header("allow"), Some("GET, HEAD, POST"));

    let response = post(server.addr, "/api/scan?target=terrestrial");
    assert_eq!(response.status, 200, "POST /api/scan starts a scan");
    assert!(response.body.contains("\"kind\":\"scan\""));
    assert!(response.body.contains("\"state\":\"running\""));
    println!("scan 200 target=terrestrial state=running");

    let response = post(server.addr, "/api/scan?target=terrestrial");
    assert_eq!(response.status, 409, "a second scan is refused");
    assert_eq!(response.code(), "scan_running");

    let response = post(server.addr, "/api/tune?band=isdb-t&freq_hz=473142000");
    assert_eq!(response.status, 409, "a tune during a scan is refused");
    assert_eq!(response.code(), "scan_running");
    println!("scan 409 code=scan_running (duplicate + tune)");

    let status = get(server.addr, "/api/status").body;
    assert!(
        status.contains("\"band\":null"),
        "the tune record is cleared"
    );

    let body = wait_for_job(server.addr, "scan", "done", Duration::from_secs(20));
    assert!(body.contains("\"current\":null"));
    let section = target_section(&body, "terrestrial");
    assert!(section.contains("\"state\":\"done\""));
    assert!(!section.contains("\"scanned_at\":null"));
    assert_eq!(section.matches("\"channel\":").count(), 40);
    assert!(section.contains("\"label\":\"ch13\""));
    assert!(section.contains("\"plan\":\"terrestrial\",\"band\":\"isdb-t\""));
    assert!(section.contains("\"service_name\":\"XIT Fake 1\""));
    assert!(section.contains("\"now_title\":\"Fake Programme 1\""));
    /* [ENRICH2] The fake EIT's 0x4D text field reached the store. */
    assert!(section.contains("\"now_desc\":\"Fake description 1\""));
    println!("scan 200 state=done rows=40 with services");

    let response = post(server.addr, "/api/tune?band=isdb-t&freq_hz=539142000");
    assert_eq!(response.status, 200, "a tune after the scan works");
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200);
    let mut client = StreamClient::open(server.addr, "/stream.ts");
    assert_eq!(client.status, 200);
    let chunk = client.next_chunk().expect("at least one TS chunk");
    assert_eq!(chunk.len() % 188, 0);
    let response = post(server.addr, "/api/stream?action=stop");
    assert_eq!(response.status, 200);
    while client.next_chunk().is_some() {}
    println!("scan post-stream 200");

    let response = post(server.addr, "/api/scan?target=terrestrial");
    assert_eq!(response.status, 200);
    assert!(response.body.contains("\"done\":0,\"total\":40"));
    let body = wait_for_job(server.addr, "scan", "done", Duration::from_secs(20));
    let section = target_section(&body, "terrestrial");
    assert_eq!(section.matches("\"channel\":").count(), 40);
    println!("scan 200 state=running (results cleared), then done");

    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    server.cleanup();
}

/// [FIX5] A scan-level failure: the job ends `error`, the failed target's
/// section is not replaced, and the device session stays usable.
fn scan_failure_instance() {
    let mut server = Server::start(&["--fake-scan-ms", "5", "--fake-scan-fail", "3"]);

    let response = post(server.addr, "/api/scan?target=terrestrial");
    assert_eq!(response.status, 200);
    let body = wait_for_job(server.addr, "scan", "error", Duration::from_secs(20));
    assert!(
        body.contains("\"error\":\"scan channel: transport I/O error\""),
        "the job carries the failing step: {body}"
    );
    let section = target_section(&body, "terrestrial");
    assert!(
        section.contains("\"state\":\"idle\""),
        "a failed target keeps its previous (empty) section: {section}"
    );
    println!("scan 200 state=error (channel 3 failed)");

    let response = post(server.addr, "/api/tune?band=isdb-t&freq_hz=539142000");
    assert_eq!(response.status, 200, "a tune after a failed scan works");
    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    server.cleanup();
}

/// [FIX5] The satellite walk: BS and CS are separate target sets with the
/// scripted lock/no-signal mix, the BS-01 anchor, and services per transponder.
fn satellite_scan_instance() {
    let mut server = Server::start(&["--fake-psi", "--fake-lock-pat", "3.16"]);

    let response = post(server.addr, "/api/scan?target=bs");
    assert_eq!(response.status, 200);
    let body = wait_for_job(server.addr, "scan", "done", Duration::from_secs(20));
    let bs = target_section(&body, "bs");
    assert_eq!(bs.matches("\"label\":\"BS-").count(), 12);
    assert_eq!(bs.matches("\"lock\":\"locked\"").count(), 6);
    assert_eq!(bs.matches("\"lock\":\"no_signal\"").count(), 6);
    assert!(bs.contains(
        "\"label\":\"BS-01\",\"channel\":1,\"freq_hz\":11727480000,\"wire_field\":262370"
    ));
    assert!(bs.contains("\"tsid\":4660"));
    assert!(bs.contains("\"service_name\":\"XIT Fake 1\""));
    assert!(bs.contains("\"plan\":\"bs\",\"band\":\"isdb-s\""));
    /* [FIX8] Every satellite row carries the raw 3-byte acquisition page; a
     * locked row's AGC is its byte 2 (0x7c). */
    assert_eq!(bs.matches("\"lock_page\":[53,0,124]").count(), 6);
    assert_eq!(bs.matches("\"lock_page\":[49,0,3]").count(), 6);
    assert_eq!(bs.matches("\"agc\":124").count(), 6);
    println!("scan bs 200 state=done rows=12 (6 locked, 6 no_signal), pages present");

    let response = post(server.addr, "/api/scan?target=cs");
    assert_eq!(response.status, 200);
    let body = wait_for_job(server.addr, "scan", "done", Duration::from_secs(20));
    let cs = target_section(&body, "cs");
    assert_eq!(cs.matches("\"label\":\"CS-").count(), 12);
    assert!(cs.contains(
        "\"label\":\"CS-2\",\"channel\":2,\"freq_hz\":12291000000,\"wire_field\":403250"
    ));
    println!("scan cs 200 state=done rows=12");

    /* [FIX8] A satellite tune's post-tune acquisition publishes the raw page
     * on /api/status as well as the mapped state. */
    let response = post(server.addr, "/api/tune?band=isdb-s&freq_hz=11727480000");
    assert_eq!(response.status, 200, "satellite tune after the scan");
    let status_body = get(server.addr, "/api/status").body;
    assert!(
        status_body.contains("\"lock\":{\"state\":\"locked\",\"byte\":3"),
        "satellite lock state: {status_body}"
    );
    assert!(
        status_body.contains("\"page\":[53,0,124]"),
        "satellite lock page: {status_body}"
    );
    println!("satellite tune: /api/status lock=locked page=35 00 7c");

    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    server.cleanup();
}

/// [FIX5] `target=all`: the three targets run sequentially as one job, with
/// per-target progress, and all three sections are stored.
fn scan_all_instance() {
    let mut server = Server::start(&["--fake-scan-ms", "1", "--fake-psi", "--fake-lock-pat", "3"]);

    let response = post(server.addr, "/api/scan?target=all");
    assert_eq!(response.status, 200);
    assert!(response
        .body
        .contains("\"targets\":[\"terrestrial\",\"bs\",\"cs\"]"));
    let body = wait_for_job(server.addr, "scan", "done", Duration::from_secs(30));
    assert!(body.contains("\"target\":\"terrestrial\",\"done\":40,\"total\":40"));
    assert!(body.contains("\"target\":\"bs\",\"done\":12,\"total\":12"));
    assert!(body.contains("\"target\":\"cs\",\"done\":12,\"total\":12"));
    assert_eq!(
        target_section(&body, "terrestrial")
            .matches("\"channel\":")
            .count(),
        40
    );
    assert_eq!(
        target_section(&body, "bs")
            .matches("\"label\":\"BS-")
            .count(),
        12
    );
    assert_eq!(
        target_section(&body, "cs")
            .matches("\"label\":\"CS-")
            .count(),
        12
    );
    println!("scan all 200 state=done targets=3");

    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    server.cleanup();
}

/// [FIX5] Amendment 3: the store survives a restart, and the UI's tabs are
/// served from it without any new scan.
fn persistence_instance() {
    let store = unique_store("persistence");
    let mut server = Server::start(&[
        "--fake-psi",
        "--scan-store",
        store.to_str().expect("a UTF-8 temp path"),
    ]);
    let response = post(server.addr, "/api/scan?target=bs");
    assert_eq!(response.status, 200);
    let body = wait_for_job(server.addr, "scan", "done", Duration::from_secs(20));
    let scanned_at = number_field(target_section(&body, "bs"), "scanned_at");
    assert!(scanned_at > 0);
    let status = server.terminate();
    assert!(status.success());
    server.cleanup();

    let mut server = Server::start(&[
        "--fake-psi",
        "--scan-store",
        store.to_str().expect("a UTF-8 temp path"),
    ]);
    let body = get(server.addr, "/api/scan?target=bs").body;
    assert!(body.contains("\"state\":\"done\""));
    assert_eq!(body.matches("\"label\":\"BS-").count(), 12);
    assert!(body.contains("\"service_name\":\"XIT Fake 1\""));
    assert_eq!(number_field(&body, "scanned_at"), scanned_at);
    println!("scan store: reloaded 12 BS rows after restart");
    let status = server.terminate();
    assert!(status.success());
    server.cleanup();
    let _ = fs::remove_file(&store);
}

/// [INVESTIGATE] A stop the backend cannot confirm (the 04:46 bench) must not
/// leave the transport wedged: the actor performs one bounded teardown and
/// replaces the device context, and the replacement re-opens the launch card
/// session. `stopfail=250` is the FFI fake's "every stop inside the budget
/// answers XIT_ERR_TIMEOUT" fixture, so the first `action=stop` takes the
/// failure path.
fn stop_escalation_instance() {
    let mut server = Server::start(&["--decoder", "cat", "--fake-stop-fail", "250"]);

    let response = get(server.addr, "/api/status");
    assert_eq!(response.status, 200);
    assert!(
        bool_field(&response.body, "enabled"),
        "the instance starts descrambling: {}",
        response.body
    );
    assert_eq!(string_field(&response.body, "card"), "ok");

    let response = post(server.addr, "/api/tune?band=isdb-t&freq_hz=473142000");
    assert_eq!(response.status, 200, "tune before the stop");
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200, "start before the stop");

    // The stop job reports the backend timeout; the actor's teardown runs on
    // its next turn, after this reply.
    let response = post(server.addr, "/api/stream?action=stop");
    assert_eq!(
        response.status, 504,
        "an unconfirmed stop is a device timeout: {}",
        response.body
    );
    assert_eq!(response.code(), "device_timeout");

    let deadline = Instant::now() + Duration::from_secs(10);
    let mut replaced = false;
    while Instant::now() < deadline {
        if server
            .log_contents()
            .contains("bounded teardown: the device context was replaced")
        {
            replaced = true;
            break;
        }
        thread::sleep(Duration::from_millis(20));
    }
    assert!(
        replaced,
        "the actor must replace the wedged context:\n{}",
        server.log_contents()
    );

    // Fix 1: the fresh context has the card session back, not a silent
    // `disabled`, and the stream is honestly stopped.
    let response = get(server.addr, "/api/status");
    assert_eq!(response.status, 200);
    assert!(
        bool_field(&response.body, "enabled"),
        "recovery must re-establish descrambling: {}",
        response.body
    );
    assert_eq!(string_field(&response.body, "card"), "ok");
    assert!(!bool_field(&response.body, "running"));
    assert_eq!(
        string_field(&response.body, "stopped_reason"),
        "device_error"
    );

    // The replacement is usable: a new start is accepted, not BUSY.
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(
        response.status, 200,
        "a start after the bounded teardown succeeds: {}",
        response.body
    );
    assert_eq!(response.body, r#"{"running":true}"#);

    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits 0, got {status}");
    server.cleanup();
}

/// [HLS] The transcode stage end to end, with a fake encoder instead of ffmpeg:
/// the playlist starts the worker, the bounded window evicts and deletes old
/// segments, the hub drop counters are visible while a non-reading encoder
/// backs up, an idle period stops the worker, and the next playlist restarts it.
fn hls_instance() {
    let work = env::temp_dir().join(format!("xit-hls-test-{}", std::process::id()));
    let _ = fs::remove_dir_all(&work);
    fs::create_dir_all(&work).expect("create the HLS test directory");
    let script = work.join("fake-encoder.sh");
    // Writes eight complete segments at once (as the hls muxer would after
    // temp_file renames), then never reads stdin: that is the stalled-encoder
    // case the hub's drop counters must make visible.
    fs::write(
        &script,
        "#!/bin/sh\n\
         i=0\n\
         while [ $i -lt 8 ]; do\n\
           printf 'FAKE-SEGMENT-%05d' $i > \"$XIT_HLS_DIR/$(printf 'seg%05d.ts' $i)\"\n\
           i=$((i+1))\n\
         done\n\
         exec sleep 60\n",
    )
    .expect("write the fake encoder");
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        fs::set_permissions(&script, fs::Permissions::from_mode(0o755))
            .expect("make the fake encoder executable");
    }
    let script_arg = script.to_str().expect("a UTF-8 script path").to_string();
    let work_arg = work.to_str().expect("a UTF-8 work path").to_string();
    let mut server = Server::start(&[
        "--fake-buffers",
        "0",
        // [LATCHFIX] The encoder map is pinned from the live PAT/PMT, so the
        // fake stream must carry the generated PSI multiplex.
        "--fake-psi",
        "--hls-cmd",
        &script_arg,
        "--hls-idle-secs",
        "1",
        "--hls-window",
        "3",
        "--hls-segment-secs",
        "1",
        "--hls-dir",
        &work_arg,
    ]);

    // No stream: the playlist is the same 409 as /stream.ts.
    let response = get(server.addr, "/hls/live.m3u8");
    assert_eq!(response.status, 409, "no stream to tap yet");
    assert_eq!(response.code(), "stream_not_started");

    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200, "the fake stream starts");

    // The first playlist request starts the worker; poll until the fake
    // encoder's eight segments have passed through the three-segment window.
    let deadline = Instant::now() + Duration::from_secs(10);
    let playlist = loop {
        let response = get(server.addr, "/hls/live.m3u8");
        assert_eq!(response.status, 200, "GET /hls/live.m3u8");
        assert_eq!(response.header("content-type"), Some(HLS_M3U_TYPE));
        let body = response.body;
        let status = get(server.addr, "/api/status").body;
        if hls_value(&status, "segments_total") >= 8 {
            break body;
        }
        assert!(
            Instant::now() < deadline,
            "the window never saw all eight segments: {body}"
        );
        thread::sleep(Duration::from_millis(50));
    };
    let segments: Vec<&str> = playlist
        .lines()
        .filter(|line| line.ends_with(".ts"))
        .collect();
    assert_eq!(segments.len(), 3, "the window is bounded: {playlist}");
    assert_eq!(
        segments,
        vec!["seg00005.ts", "seg00006.ts", "seg00007.ts"],
        "the newest three survive"
    );
    assert!(
        playlist.contains("#EXT-X-MEDIA-SEQUENCE:5\n"),
        "the media sequence follows the window: {playlist}"
    );
    println!("hls playlist 200 window=3 media_sequence=5");

    // A live segment is served; an evicted one and a non-segment name are not.
    let response = get(server.addr, "/hls/seg00007.ts");
    assert_eq!(response.status, 200, "GET /hls/seg00007.ts");
    assert_eq!(response.header("content-type"), Some(TS_TYPE));
    assert_eq!(response.body, "FAKE-SEGMENT-00007");
    let response = get(server.addr, "/hls/seg00000.ts");
    assert_eq!(response.status, 404, "an evicted segment is gone");
    assert_eq!(response.code(), "segment_not_found");
    let response = get(server.addr, "/hls/index.m3u8");
    assert_eq!(response.status, 404, "only window names are served");
    println!("hls segment 200, evicted 404, foreign name 404");

    // The fake encoder never reads stdin, so its 1 MiB queue and then the hub
    // queue shed bytes. The status must show them while the stream still runs.
    // A viewer keeps asking for the playlist, which is exactly the traffic that
    // must stay served while the encoder is the stalled party.
    let deadline = Instant::now() + Duration::from_secs(10);
    loop {
        let response = get(server.addr, "/hls/live.m3u8");
        assert_eq!(response.status, 200, "the playlist is still served");
        let status = get(server.addr, "/api/status").body;
        assert!(
            status.contains("\"hls_stage\":{\"state\":\"running\""),
            "the transcoder is running: {status}"
        );
        let dropped = hls_value(&status, "dropped_bytes");
        if dropped > 0 {
            println!("hls dropped_bytes = {dropped} while streaming");
            break;
        }
        assert!(
            Instant::now() < deadline,
            "the stalled encoder never made the drop counters move: {status}"
        );
        thread::sleep(Duration::from_millis(50));
    }

    // Idle stop: one second without a playlist or segment request. Keep the
    // status poll itself out of the activity accounting (it does not touch HLS).
    thread::sleep(Duration::from_millis(1600));
    let deadline = Instant::now() + Duration::from_secs(5);
    loop {
        let status = get(server.addr, "/api/status").body;
        if status.contains("\"hls_stage\":{\"state\":\"idle\"") {
            break;
        }
        assert!(
            Instant::now() < deadline,
            "the transcoder never went idle: {status}"
        );
        thread::sleep(Duration::from_millis(50));
    }
    assert!(
        !fs::read_dir(&work)
            .expect("read the HLS work directory")
            .flatten()
            .any(|entry| entry.file_name().to_string_lossy().starts_with("xit-hls-")),
        "the idle stop removed the run directory"
    );
    println!("hls idle stop after 1 s, run directory removed");

    // A later playlist request starts a fresh run against the same stream.
    let response = get(server.addr, "/hls/live.m3u8");
    assert_eq!(response.status, 200, "the playlist restarts the worker");
    let status = get(server.addr, "/api/status").body;
    assert!(
        status.contains("\"hls_stage\":{\"state\":\"running\""),
        "a new run is running: {status}"
    );

    let status = server.terminate();
    assert!(status.success(), "SIGTERM exits cleanly with HLS running");
    server.cleanup();
    let _ = fs::remove_dir_all(&work);
}
/// [HWENC] The settings API: the persisted encoder choice, its strict
/// validation, and a restart that keeps the choice.
/// [HLSOPT] `--hls off`: no encoder child, `/hls/*` is a 404, `/stream.ts`
/// still delivers, and `/` is the disabled notice rather than a dead player.
fn hls_disabled_instance() {
    let work = env::temp_dir().join(format!("xit-hlsoff-{}", std::process::id()));
    let _ = fs::remove_dir_all(&work);
    fs::create_dir_all(&work).expect("create the HLS work dir");
    let stamp = work.join("encoder-invoked");
    let script = work.join("encoder.sh");
    executable_script(
        &script,
        &format!("#!/bin/sh\ntouch '{}'\nexit 1\n", stamp.display()),
    );
    let script_arg = script.to_string_lossy().into_owned();
    let work_arg = work.to_string_lossy().into_owned();

    /* No `--fake-psi`: with no PMT there is no live still to grab, so the
     * encoder stand-in is the only thing that could invoke this binary. */
    let server = Server::start(&[
        "--fake-buffers",
        "0",
        "--hls",
        "off",
        "--hls-cmd",
        &script_arg,
        "--hls-dir",
        &work_arg,
    ]);
    let addr = server.addr;

    /* The switch is in the status document before any stream starts. */
    let status = get(addr, "/api/status").body;
    assert!(status.contains(r#""hls":"off""#), "{status}");
    assert!(
        status.contains(r#""hls_stage":{"state":"disabled""#),
        "{status}"
    );

    /* The root page is the notice, never the HLS player. */
    let page = get(addr, "/");
    assert_eq!(page.status, 200);
    assert!(page.body.contains("HLS is disabled"), "{}", page.body);
    assert!(page.body.contains(":8100"), "{}", page.body);
    assert!(
        !page.body.contains("/assets/hls.min.js"),
        "the disabled page must not load the HLS player: {}",
        page.body
    );
    assert!(
        !page.body.contains("hlsInstance"),
        "the disabled page must not run the player script"
    );

    /* A stream start/stop cycle: /stream.ts delivers bytes, no child spawns. */
    let tuned = post(addr, "/api/tune?band=isdb-t&freq_hz=473142000");
    assert_eq!(tuned.status, 200, "tune: {}", tuned.body);
    let started = post(addr, "/api/stream?action=start");
    assert_eq!(started.status, 200, "stream start: {}", started.body);

    let mut client = StreamClient::open(addr, "/stream.ts");
    assert_eq!(client.status, 200, "stream.ts is served with HLS off");
    let mut delivered = 0usize;
    while delivered < 188 * 64 {
        match client.next_chunk() {
            Some(chunk) if !chunk.is_empty() => delivered += chunk.len(),
            Some(_) => {}
            None => break,
        }
    }
    assert!(delivered > 0, "/stream.ts must deliver bytes");
    drop(client);

    let status = get(addr, "/api/status").body;
    assert!(status.contains(r#""hls":"off""#), "{status}");
    assert!(
        status.contains(r#""hls_stage":{"state":"disabled""#),
        "a running stream never turns the disabled stage on: {status}"
    );

    // Every /hls/ route is the short 404, including a segment name.
    for path in ["/hls/live.m3u8", "/hls/seg00000.ts", "/hls/"] {
        let response = get(addr, path);
        assert_eq!(response.status, 404, "{path}: {}", response.body);
        assert_eq!(
            response.body, r#"{"error":"hls_disabled"}"#,
            "{path} must answer the short disabled body"
        );
        assert!(
            response
                .header("Content-Type")
                .unwrap_or("")
                .starts_with("application/json"),
            "{path} is JSON"
        );
    }

    let stopped = post(addr, "/api/stream?action=stop");
    assert_eq!(stopped.status, 200, "stop: {}", stopped.body);
    thread::sleep(Duration::from_millis(300));

    assert!(
        !stamp.exists(),
        "no encoder child may be spawned with --hls off (marker {})",
        stamp.display()
    );
    println!("hls off: 404 hls_disabled, /stream.ts {delivered} bytes, no encoder child");

    let _ = fs::remove_dir_all(&work);
}

fn settings_instance() {
    let settings = unique_store("settings");
    let _ = fs::remove_file(&settings);
    let settings_arg = settings
        .to_str()
        .expect("a UTF-8 settings path")
        .to_string();

    let mut server = Server::start(&["--settings-store", &settings_arg]);
    let response = get(server.addr, "/api/settings");
    assert_eq!(response.status, 200, "GET /api/settings");
    assert_eq!(response.body, r#"{"hls_encoder":"software"}"#);

    let response = post_json(
        server.addr,
        "/api/settings",
        r#"{"hls_encoder":"hardware"}"#,
    );
    assert_eq!(response.status, 200, "POST /api/settings");
    assert_eq!(response.body, r#"{"hls_encoder":"hardware"}"#);
    assert_eq!(
        fs::read_to_string(&settings).expect("the settings file"),
        "{\"version\":1,\"hls_encoder\":\"hardware\"}\n"
    );
    let status = get(server.addr, "/api/status").body;
    assert!(
        status.contains(r#""encoder_setting":"hardware""#),
        "the status carries the saved choice: {status}"
    );
    assert!(
        status.contains(r#""encoder_active":null"#),
        "nothing has run yet: {status}"
    );
    assert!(
        status.contains(r#""encoder_fell_back":false"#),
        "no fallback yet: {status}"
    );

    // Invalid values are refused, not coerced, and leave the saved choice as
    // it was.
    for (body, code) in [
        (r#"{"hls_encoder":"GPU"}"#, "invalid_setting"),
        (r#"{"hls_encoder":"gpu"}"#, "invalid_setting"),
        (r#"{"hls_encoder":7}"#, "invalid_setting"),
        (r#"{"hls_encoder":null}"#, "invalid_setting"),
        (
            r#"{"hls_encoder":"software","future":1}"#,
            "unknown_setting",
        ),
        (r#"{"future":"hardware"}"#, "unknown_setting"),
        (r#"{}"#, "bad_request"),
        (r#"{"#, "bad_request"),
    ] {
        let response = post_json(server.addr, "/api/settings", body);
        assert_eq!(response.status, 400, "{body} must be refused");
        assert_eq!(response.code(), code, "{body}");
    }
    assert_eq!(
        fs::read_to_string(&settings).expect("the settings file"),
        "{\"version\":1,\"hls_encoder\":\"hardware\"}\n",
        "a refused POST does not touch the file"
    );

    // The body is bounded, and every other route still refuses one.
    let oversized = "x".repeat(5 * 1024);
    let response = post_json(server.addr, "/api/settings", &oversized);
    assert_eq!(response.status, 413, "an oversized body is refused");
    assert_eq!(response.code(), "payload_too_large");
    let mut raw = String::from("GET /api/status HTTP/1.1\r\nHost: xit-server\r\n");
    raw.push_str("Content-Length: 2\r\nConnection: close\r\n\r\n{}");
    let response = send(server.addr, &raw);
    assert_eq!(response.status, 400, "a GET body is refused");
    assert_eq!(response.code(), "bad_request");

    let status = server.terminate();
    assert!(status.success());
    server.cleanup();

    // A restart reads the same file and keeps the choice.
    let mut server = Server::start(&["--settings-store", &settings_arg]);
    let response = get(server.addr, "/api/settings");
    assert_eq!(response.status, 200);
    assert_eq!(response.body, r#"{"hls_encoder":"hardware"}"#);
    let status = get(server.addr, "/api/status").body;
    assert!(
        status.contains(r#""encoder_setting":"hardware""#),
        "the restarted server kept the choice: {status}"
    );
    let response = post_json(
        server.addr,
        "/api/settings",
        r#"{"hls_encoder":"software"}"#,
    );
    assert_eq!(response.status, 200, "switch back to software");
    let status = server.terminate();
    assert!(status.success());
    server.cleanup();
    let _ = fs::remove_file(&settings);
    let _ = fs::remove_file(settings.with_file_name("xit-settings.json.tmp"));
    println!("settings: strict validation, saved choice, restart persistence");
}

/// [HWENC] A real encoding run on each profile using a stand-in encoder that
/// records which profile it was started with. A settings POST stops the
/// running transcoder, and the next playlist starts the new profile.
fn hls_encoder_instance() {
    let work = env::temp_dir().join(format!("xit-hls-profile-{}", std::process::id()));
    let _ = fs::remove_dir_all(&work);
    fs::create_dir_all(&work).expect("create the profile test directory");
    let script = work.join("profile-encoder.sh");
    fs::write(
        &script,
        "#!/bin/sh\n\
         case \" $* \" in\n\
           *\" -vaapi_device \"*) profile=hardware ;;\n\
           *) profile=software ;;\n\
         esac\n\
         printf '%s' \"$profile\" > \"$XIT_HLS_DIR/profile.txt\"\n\
         i=0\n\
         while [ $i -lt 8 ]; do\n\
           printf 'PROFILE-%s-%05d' \"$profile\" $i > \"$XIT_HLS_DIR/$(printf 'seg%05d.ts' $i)\"\n\
           i=$((i+1))\n\
         done\n\
         exec sleep 60\n",
    )
    .expect("write the profile encoder");
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        fs::set_permissions(&script, fs::Permissions::from_mode(0o755))
            .expect("make the profile encoder executable");
    }
    let script_arg = script.to_str().expect("a UTF-8 script path").to_string();
    let work_arg = work.to_str().expect("a UTF-8 work path").to_string();
    let settings = unique_store("profile");
    let _ = fs::remove_file(&settings);
    let settings_arg = settings
        .to_str()
        .expect("a UTF-8 settings path")
        .to_string();
    let mut server = Server::start(&[
        "--fake-buffers",
        "0",
        // [LATCHFIX] The encoder map is pinned from the live PAT/PMT, so the
        // fake stream must carry the generated PSI multiplex.
        "--fake-psi",
        "--hls-cmd",
        &script_arg,
        "--hls-idle-secs",
        "30",
        "--hls-window",
        "3",
        "--hls-segment-secs",
        "1",
        "--hls-dir",
        &work_arg,
        "--settings-store",
        &settings_arg,
    ]);
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200);

    let deadline = Instant::now() + Duration::from_secs(15);
    loop {
        let response = get(server.addr, "/hls/live.m3u8");
        assert_eq!(response.status, 200);
        let status = get(server.addr, "/api/status").body;
        if hls_value(&status, "segments_total") >= 8 {
            break;
        }
        assert!(
            Instant::now() < deadline,
            "the software run never started: {status}"
        );
        thread::sleep(Duration::from_millis(50));
    }
    let status = get(server.addr, "/api/status").body;
    assert!(status.contains(r#""encoder":"libx264+aac""#), "{status}");
    assert!(
        status.contains(r#""encoder_setting":"software""#),
        "{status}"
    );
    assert!(
        status.contains(r#""encoder_active":"software""#),
        "{status}"
    );
    assert!(status.contains(r#""encoder_fell_back":false"#), "{status}");
    assert_eq!(run_file(&work, "profile.txt"), "software");
    println!("settings: software profile active, profile marker=software");

    // A POST stops the running transcoder synchronously.
    let response = post_json(
        server.addr,
        "/api/settings",
        r#"{"hls_encoder":"hardware"}"#,
    );
    assert_eq!(response.status, 200);
    assert_eq!(response.body, r#"{"hls_encoder":"hardware"}"#);
    let status = get(server.addr, "/api/status").body;
    assert!(
        status.contains(r#""hls":"on","hls_stage":{"state":"idle""#),
        "the settings POST stopped the transcoder: {status}"
    );
    assert!(
        status.contains(r#""encoder_active":"software""#),
        "idle keeps the last profile: {status}"
    );

    // The next playlist starts the hardware profile, which the stand-in sees
    // as the -vaapi_device argument.
    let response = get(server.addr, "/hls/live.m3u8");
    assert_eq!(response.status, 200, "the hardware run starts");
    let deadline = Instant::now() + Duration::from_secs(15);
    loop {
        let status = get(server.addr, "/api/status").body;
        if hls_value(&status, "segments_total") >= 16 {
            break;
        }
        assert!(
            Instant::now() < deadline,
            "the hardware run never started: {status}"
        );
        thread::sleep(Duration::from_millis(50));
    }
    let status = get(server.addr, "/api/status").body;
    assert!(status.contains(r#""encoder":"h264_vaapi+aac""#), "{status}");
    assert!(
        status.contains(r#""encoder_setting":"hardware""#),
        "{status}"
    );
    assert!(
        status.contains(r#""encoder_active":"hardware""#),
        "{status}"
    );
    assert!(status.contains(r#""encoder_fell_back":false"#), "{status}");
    assert_eq!(run_file(&work, "profile.txt"), "hardware");
    println!("settings: hardware profile active after the POST, marker=hardware");

    // A refused value does not stop the hardware run.
    let response = post_json(server.addr, "/api/settings", r#"{"hls_encoder":"gpu"}"#);
    assert_eq!(response.status, 400);
    let status = get(server.addr, "/api/status").body;
    assert!(
        status.contains(r#""hls":"on","hls_stage":{"state":"running""#),
        "an invalid POST leaves the run alone: {status}"
    );

    // Switching back stops the hardware run; the next start is software again.
    let response = post_json(
        server.addr,
        "/api/settings",
        r#"{"hls_encoder":"software"}"#,
    );
    assert_eq!(response.status, 200);
    let response = get(server.addr, "/hls/live.m3u8");
    assert_eq!(response.status, 200);
    let deadline = Instant::now() + Duration::from_secs(15);
    loop {
        let status = get(server.addr, "/api/status").body;
        if hls_value(&status, "segments_total") >= 24 {
            break;
        }
        assert!(
            Instant::now() < deadline,
            "the second software run never started: {status}"
        );
        thread::sleep(Duration::from_millis(50));
    }
    assert_eq!(run_file(&work, "profile.txt"), "software");
    let status = get(server.addr, "/api/status").body;
    assert!(
        status.contains(r#""encoder_active":"software""#),
        "{status}"
    );

    let status = server.terminate();
    assert!(status.success());
    server.cleanup();
    let _ = fs::remove_file(&settings);
    let _ = fs::remove_dir_all(&work);
}

/// [HWENC] A hardware encoder that dies during startup (no segment, exit 3) is
/// retried once with the software profile. The viewer keeps a served playlist
/// and the status reports the fallback.
fn hls_fallback_instance() {
    let work = env::temp_dir().join(format!("xit-hls-fallback-{}", std::process::id()));
    let _ = fs::remove_dir_all(&work);
    fs::create_dir_all(&work).expect("create the fallback test directory");
    let script = work.join("fallback-encoder.sh");
    fs::write(
        &script,
        "#!/bin/sh\n\
         case \" $* \" in\n\
           *\" -vaapi_device \"*)\n\
             printf 'hardware-attempt' > \"$XIT_HLS_DIR/hardware-attempt.txt\"\n\
             echo 'mock VAAPI failure' >&2\n\
             exit 3 ;;\n\
         esac\n\
         i=0\n\
         while [ $i -lt 8 ]; do\n\
           printf 'FALLBACK-SEGMENT-%05d' $i > \"$XIT_HLS_DIR/$(printf 'seg%05d.ts' $i)\"\n\
           i=$((i+1))\n\
         done\n\
         exec sleep 60\n",
    )
    .expect("write the fallback encoder");
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        fs::set_permissions(&script, fs::Permissions::from_mode(0o755))
            .expect("make the fallback encoder executable");
    }
    let script_arg = script.to_str().expect("a UTF-8 script path").to_string();
    let work_arg = work.to_str().expect("a UTF-8 work path").to_string();
    let settings = unique_store("fallback");
    let _ = fs::remove_file(&settings);
    let settings_arg = settings
        .to_str()
        .expect("a UTF-8 settings path")
        .to_string();
    let mut server = Server::start(&[
        "--fake-buffers",
        "0",
        // [LATCHFIX] The encoder map is pinned from the live PAT/PMT, so the
        // fake stream must carry the generated PSI multiplex.
        "--fake-psi",
        "--hls-cmd",
        &script_arg,
        "--hls-idle-secs",
        "30",
        "--hls-window",
        "3",
        "--hls-segment-secs",
        "1",
        "--hls-dir",
        &work_arg,
        "--settings-store",
        &settings_arg,
    ]);
    let response = post_json(
        server.addr,
        "/api/settings",
        r#"{"hls_encoder":"hardware"}"#,
    );
    assert_eq!(response.status, 200);
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200);

    // The first playlist starts hardware; the worker falls back on its own.
    let deadline = Instant::now() + Duration::from_secs(20);
    let playlist = loop {
        let response = get(server.addr, "/hls/live.m3u8");
        assert_eq!(
            response.status, 200,
            "the playlist stays served during fallback"
        );
        let status = get(server.addr, "/api/status").body;
        if hls_value(&status, "segments_total") >= 8
            && status.contains(r#""encoder_fell_back":true"#)
        {
            break response.body;
        }
        assert!(
            Instant::now() < deadline,
            "the fallback never served a segment: {status}"
        );
        thread::sleep(Duration::from_millis(50));
    };
    let segments: Vec<&str> = playlist
        .lines()
        .filter(|line| line.ends_with(".ts"))
        .collect();
    assert_eq!(
        segments.len(),
        3,
        "the software retry filled the window: {playlist}"
    );
    let status = get(server.addr, "/api/status").body;
    assert!(
        status.contains(r#""encoder_setting":"hardware""#),
        "{status}"
    );
    assert!(
        status.contains(r#""encoder_active":"software""#),
        "{status}"
    );
    assert!(status.contains(r#""encoder":"libx264+aac""#), "{status}");
    assert!(
        status.contains("the hardware encoder exited during startup"),
        "the fallback reason is reported: {status}"
    );
    // The hardware attempt really ran, and its log was kept.
    assert_eq!(run_file(&work, "hardware-attempt.txt"), "hardware-attempt");
    let hardware_log = run_file(&work, "encoder-hardware.log");
    assert!(
        hardware_log.contains("mock VAAPI failure"),
        "the hardware attempt's log is kept: {hardware_log:?}"
    );
    let response = get(server.addr, "/hls/seg00007.ts");
    assert_eq!(response.status, 200, "the fallback segment is served");
    assert_eq!(response.body, "FALLBACK-SEGMENT-00007");
    println!("settings: hardware startup failure fell back to software, feed served");

    // Choosing software ends the "hardware was requested" condition: the stale
    // fallback warning must clear at once, not only on the next run.
    let response = post_json(
        server.addr,
        "/api/settings",
        r#"{"hls_encoder":"software"}"#,
    );
    assert_eq!(response.status, 200);
    let status = get(server.addr, "/api/status").body;
    assert!(
        status.contains(r#""encoder_setting":"software""#),
        "{status}"
    );
    assert!(
        status.contains(r#""encoder_active":"software""#),
        "{status}"
    );
    assert!(status.contains(r#""encoder_fell_back":false"#), "{status}");

    let status = server.terminate();
    assert!(status.success());
    server.cleanup();
    let _ = fs::remove_file(&settings);
    let _ = fs::remove_dir_all(&work);
}

/// One file inside the live HLS run directory, read as UTF-8. The run
/// directory name carries the pid, run id and timestamp, so it is discovered by
/// its prefix.
fn run_file(work: &Path, name: &str) -> String {
    let deadline = Instant::now() + Duration::from_secs(5);
    loop {
        if let Ok(entries) = fs::read_dir(work) {
            for entry in entries.flatten() {
                let path = entry.path();
                let is_run = path
                    .file_name()
                    .and_then(|file| file.to_str())
                    .map(|file| file.starts_with("xit-hls-"))
                    .unwrap_or(false);
                if is_run {
                    if let Ok(text) = fs::read_to_string(path.join(name)) {
                        return text;
                    }
                }
            }
        }
        if Instant::now() >= deadline {
            panic!(
                "no live run directory under {} contains {name}",
                work.display()
            );
        }
        thread::sleep(Duration::from_millis(20));
    }
}

fn post_json(addr: SocketAddr, path: &str, body: &str) -> Response {
    let mut raw = String::from("POST ");
    raw.push_str(path);
    raw.push_str(" HTTP/1.1\r\nHost: xit-server\r\n");
    raw.push_str("Content-Type: application/json\r\n");
    raw.push_str(&format!("Content-Length: {}\r\n", body.len()));
    raw.push_str("Connection: close\r\n\r\n");
    raw.push_str(body);
    send(addr, &raw)
}

fn refresh_instance() {
    let store = unique_store("refresh");
    let mut server = Server::start(&[
        "--fake-psi",
        "--fake-lock-pat",
        "3.16",
        "--scan-store",
        store.to_str().expect("a UTF-8 temp path"),
    ]);
    let response = post(server.addr, "/api/scan?target=bs");
    assert_eq!(response.status, 200);
    let body = wait_for_job(server.addr, "scan", "done", Duration::from_secs(20));
    let bs = target_section(&body, "bs");
    assert_eq!(bs.matches("\"lock\":\"locked\"").count(), 6);
    let scanned_at = number_field(bs, "scanned_at");
    let status = server.terminate();
    assert!(status.success());
    server.cleanup();

    let mut server = Server::start(&[
        "--fake-psi",
        "--fake-lock-pat",
        "16",
        "--fake-scan-fail",
        "7",
        "--scan-store",
        store.to_str().expect("a UTF-8 temp path"),
    ]);
    let response = post(server.addr, "/api/refresh?target=bs");
    assert_eq!(response.status, 200);
    let body = wait_for_job(server.addr, "refresh", "done", Duration::from_secs(20));
    assert!(body.contains("\"target\":\"bs\",\"done\":6,\"total\":6"));
    let section = get(server.addr, "/api/scan?target=bs").body;
    assert_eq!(section.matches("\"label\":\"BS-").count(), 12);
    assert_eq!(section.matches("\"lock\":\"stale\"").count(), 6);
    assert_eq!(section.matches("\"lock\":\"no_signal\"").count(), 6);
    assert!(section.contains("\"service_name\":\"XIT Fake 1\""));
    assert_eq!(number_field(&section, "scanned_at"), scanned_at);
    assert!(number_field(&section, "listings_refreshed_at") > 0);
    println!("refresh bs: 6 stale, 6 no_signal kept, names preserved");
    let status = server.terminate();
    assert!(status.success());
    server.cleanup();
    let _ = fs::remove_file(&store);
}

/// [NAMEFIX] The scan/refresh path re-derives `service_name` for every stored
/// locked frequency. A store whose names were written by the pre-fix decoder
/// is seeded with a wrong name, then a refresh must overwrite it from the
/// capture, not merely bump `listings_refreshed_at`. This is the (b) check:
/// the refresh is not the stale half.
/// [FIX5] Amendment 4: a refresh updates names/titles over the stored locked
/// set only. The server is restarted with a no-signal lock pattern and
/// `--fake-scan-fail 7`: if the refresh tuned any of the six stored
/// no-signal rows it would attempt a seventh entry and fail, so a `done` job
/// proves the non-locked rows were never tuned. The six previously locked rows
/// become `stale` and keep their names; the stored set stays 12 rows.
fn refresh_rewrites_names_instance() {
    const STALE: &str = "STALE PRE-FIX NAME";
    let store = unique_store("refresh-names");
    let _ = fs::remove_file(&store);
    let mut server = Server::start(&[
        "--fake-psi",
        "--fake-lock-pat",
        "3",
        "--scan-store",
        store.to_str().expect("a UTF-8 temp path"),
    ]);
    let response = post(server.addr, "/api/scan?target=bs");
    assert_eq!(response.status, 200);
    let body = wait_for_job(server.addr, "scan", "done", Duration::from_secs(20));
    assert_eq!(
        target_section(&body, "bs")
            .matches("\"lock\":\"locked\"")
            .count(),
        12
    );
    let scanned_at = number_field(target_section(&body, "bs"), "scanned_at");
    let status = server.terminate();
    assert!(status.success());
    server.cleanup();

    let text = fs::read_to_string(&store).expect("the store exists");
    let seeded = text.replace(
        "\"service_name\":\"XIT Fake 1\"",
        &format!("\"service_name\":\"{STALE}\""),
    );
    assert_ne!(text, seeded, "the scan wrote at least one name to seed");
    fs::write(&store, seeded).expect("seed the store with a wrong name");

    let mut server = Server::start(&[
        "--fake-psi",
        "--fake-lock-pat",
        "3",
        "--scan-store",
        store.to_str().expect("a UTF-8 temp path"),
    ]);
    let response = post(server.addr, "/api/refresh?target=bs");
    assert_eq!(response.status, 200);
    let body = wait_for_job(server.addr, "refresh", "done", Duration::from_secs(20));
    assert!(
        body.contains("\"target\":\"bs\",\"done\":12,\"total\":12"),
        "{body}"
    );
    let section = get(server.addr, "/api/scan?target=bs").body;
    assert!(
        !section.contains(STALE),
        "refresh left a stale service_name in place: {section}"
    );
    assert!(section.contains("\"service_name\":\"XIT Fake 1\""));
    assert!(number_field(&section, "listings_refreshed_at") > 0);
    assert_eq!(number_field(&section, "scanned_at"), scanned_at);
    println!("refresh bs: re-derived 12 service names over seeded pre-fix values");
    let status = server.terminate();
    assert!(status.success());
    server.cleanup();
    let _ = fs::remove_file(&store);
}

/// [FIX5] Amendment 6: the access-triggered refresh is queued while a stream
/// is actively consumed (the tuner is not stolen), coalesces repeated page
/// loads, and runs when the client leaves.
fn auto_refresh_instance() {
    let store = unique_store("auto");
    let mut server = Server::start(&[
        "--fake-psi",
        "--scan-store",
        store.to_str().expect("a UTF-8 temp path"),
    ]);
    let response = post(server.addr, "/api/scan?target=bs");
    assert_eq!(response.status, 200);
    let _ = wait_for_job(server.addr, "scan", "done", Duration::from_secs(20));
    let status = server.terminate();
    assert!(status.success());
    server.cleanup();
    age_store(&store);

    let mut server = Server::start(&[
        "--fake-psi",
        "--scan-store",
        store.to_str().expect("a UTF-8 temp path"),
    ]);
    let response = post(server.addr, "/api/tune?band=isdb-s&freq_hz=11727480000");
    assert_eq!(response.status, 200);
    let response = post(server.addr, "/api/stream?action=start");
    assert_eq!(response.status, 200);
    let mut client = StreamClient::open(server.addr, "/stream.ts");
    assert_eq!(client.status, 200);
    let _ = client.next_chunk().expect("the stream delivers a chunk");
    wait_for_clients(server.addr, 1, Duration::from_secs(5));

    let response = post(server.addr, "/api/refresh?target=auto");
    assert_eq!(response.status, 200);
    assert!(
        response.body.contains("\"state\":\"queued\""),
        "auto refresh was not queued: {}",
        response.body
    );
    let response = post(server.addr, "/api/refresh?target=auto");
    assert_eq!(response.status, 200);
    assert!(response.body.contains("\"state\":\"queued\""), "coalesced");
    let status = get(server.addr, "/api/status").body;
    assert_eq!(number_field(&status, "freq_hz"), 11_727_480_000);
    println!("auto refresh: queued while the stream is consumed (coalesced)");

    drop(client);
    let body = wait_for_job(server.addr, "refresh", "done", Duration::from_secs(30));
    assert!(body.contains("\"target\":\"bs\",\"done\":12,\"total\":12"));
    let section = get(server.addr, "/api/scan?target=bs").body;
    assert!(number_field(&section, "listings_refreshed_at") > 1_000);
    println!("auto refresh: ran when the tuner became free");
    let status = server.terminate();
    assert!(status.success());
    server.cleanup();
    let _ = fs::remove_file(&store);
}

/// [FIX5] Amendment 3: a corrupt store file is logged and the server starts
/// with an empty store; the API still answers and a scan can replace it.
fn corrupt_store_instance() {
    let store = unique_store("corrupt");
    fs::write(&store, "{this is not json").expect("write a corrupt store");
    let mut server = Server::start(&["--scan-store", store.to_str().expect("a UTF-8 temp path")]);
    let body = get(server.addr, "/api/scan").body;
    assert!(body.contains("\"job\":null"));
    assert!(body.contains("\"terrestrial\":{\"target\":\"terrestrial\",\"state\":\"idle\""));
    assert!(body.contains("\"results\":[]"));
    println!("corrupt store: server started empty");
    let status = server.terminate();
    assert!(status.success());
    server.cleanup();
    let _ = fs::remove_file(&store);
}

/// [WATCHUI] The page is the viewing screen: a player wired to
/// `/hls/live.m3u8`, three tabs populated from the `/api/scan` store shape, a
/// settings section with the controls and the timestamps, no timestamp in the
/// service list, and no external request in the page or the one first-party
/// asset. The vendored hls.js is served by the server itself.
///
/// [WATCHUI2] The bootstrap order is pinned: hls.js/MSE is preferred whenever
/// `Hls.isSupported()` is true (a positive `canPlayType` is not trusted, it is
/// the Android Chrome false positive), native HLS is only the fallback, and a
/// native load error retries through hls.js.
///
/// [WATCHUI3] The bottom service-list section is gone: the same three tabs and
/// one tappable row per service now live in a translucent overlay inside the
/// player container, hidden by default and opened by the player's channel-list
/// button. Tapping a row runs the old stop -> tune -> start -> play flow and
/// closes the overlay; the × button and Escape also close it, and fullscreen
/// hides the button.
///
/// [WATCHUI4] The chrome moved to the player's upper right: the channel-list
/// button has a top offset and no bottom offset, a gear next to it opens the
/// settings overlay, and both buttons are hidden while a panel is open (the
/// chosen behaviour: the panel's × / Escape / row tap close it) and in
/// fullscreen. Nothing but the header and the player is in the page flow: the
/// whole Settings section lives in the settings overlay. The encoder selector
/// is wired to GET/POST `/api/settings` and refreshed from `/api/status`'s
/// `encoder_setting` / `encoder_active` / `encoder_fell_back` on the existing
/// poll. The hls.js path treats an empty level before the first segment as a
/// 20-second STARTING state instead of a failure.
///
/// [WATCHUI5] The channel rows are text only: station name plus `now_title`
/// when the store has one; no still, description, time range or meta. The old
/// Settings section's place under the player now holds the now-playing detail
/// panel (`#now-detail`) with station, title, still, short description and a
/// long-description expander. It is refreshed from `GET /api/live` on the
/// existing 2 s status tick, still exactly one polling timer.
fn ui_instance() {
    let mut server = Server::start(&[]);
    let response = get(server.addr, "/");
    assert_eq!(response.status, 200);
    let body = response.body;

    // --- the viewing screen -------------------------------------------------
    for needle in [
        "<video id=\"player\"",
        "const HLS_URL = \"/hls/live.m3u8\";",
        "href=\"/stream.ts\"",
        "id=\"now-service\"",
        "id=\"external-link\"",
        "地上波",
        "id=\"tab-terrestrial\"",
        "id=\"tab-bs\"",
        "id=\"tab-cs\"",
    ] {
        assert!(body.contains(needle), "the page is missing {needle:?}");
    }
    // The three tabs are filled from the store shape, not from invented data.
    for needle in [
        "scanData.targets",
        "target.results",
        "row.services",
        "service.service_name",
        "TARGETS = [\"terrestrial\", \"bs\", \"cs\"]",
    ] {
        assert!(body.contains(needle), "the page is missing {needle:?}");
    }
    // The programme line is the ENRICH store field, not invented data.
    assert!(
        body.contains("service.now_title"),
        "the programme line does not come from the ENRICH field"
    );

    // --- [WATCHUI2] the player bootstrap order ------------------------------
    // Android Chrome answers canPlayType("application/vnd.apple.mpegurl")
    // positively but fails to load the playlist that way, so MSE (the vendored
    // hls.js) must win whenever Hls.isSupported() is true; native HLS is only
    // the fallback for browsers without MSE (Safari/iOS).
    let tail = &body[body
        .find("const startPlayback = async function (token) {")
        .expect("startPlayback")..];
    let start_playback = &tail[..tail.find("/* --- tune and watch").expect("playback end")];
    let mse = start_playback
        .find("if (hlsJsSupported()) {")
        .expect("startPlayback must try hls.js/MSE first");
    let native_branch = start_playback
        .find("video.canPlayType(\"application/vnd.apple.mpegurl\")")
        .expect("the native HLS fallback");
    assert!(
        mse < native_branch,
        "hls.js/MSE must be preferred over native HLS"
    );
    assert!(
        !start_playback[..mse].contains("video.canPlayType("),
        "canPlayType must not gate the hls.js/MSE path"
    );
    assert!(
        start_playback[mse..native_branch].contains("playWithHlsJs(token)"),
        "the first branch plays through hls.js"
    );
    assert!(
        start_playback[native_branch..].contains("playWithNativeHls(token)"),
        "native HLS is the fallback branch"
    );
    // The native fallback retries through hls.js when its own load fails.
    let native_tail = &body[body
        .find("const playWithNativeHls = function (token) {")
        .expect("the native HLS fallback")..];
    let native_fn = &native_tail[..native_tail
        .find("const startPlayback")
        .expect("the end of the native fallback")];
    let error_listener = native_fn
        .find("video.addEventListener(\"error\", onError)")
        .expect("the native fallback listens for the load error");
    let on_error = native_fn
        .find("const onError = function () {")
        .expect("the native error handler");
    let retry = native_fn
        .find("if (hlsJsSupported()) {")
        .expect("a native load error may retry through hls.js");
    assert!(
        on_error < retry,
        "the retry belongs to the native error handler"
    );
    assert!(
        on_error < error_listener,
        "the native error handler is registered after it is defined"
    );
    assert!(
        native_fn[retry..].contains("playWithHlsJs(token,"),
        "the native error retries with hls.js"
    );
    let native_failure = native_fn
        .find("setPlayerState(\"Native HLS playback failed\")")
        .expect("the native failure line");
    assert!(
        retry < native_failure,
        "the native failure is reported only after the hls.js retry is offered"
    );
    // The state line names the path that is actually playing.
    assert!(
        native_fn.contains("showPlaying(\"native HLS\")"),
        "the state line names native HLS when it plays"
    );
    assert!(
        body.contains("showPlaying(hlsJsLabel())"),
        "the state line names hls.js when it plays"
    );
    assert!(
        !native_fn.contains("setPlayerState(\"Playing (native HLS)\")"),
        "native HLS is not declared playing before the element plays"
    );

    // --- [WATCHUI4] the empty-playlist STARTING state -----------------------
    // A channel switch restarts the transcoder, so the first playlist can be
    // empty. Before the first segment a fatal networkError / levelEmptyError
    // is a STARTING state retried for ~20 s, not a failure banner.
    assert!(
        body.contains("const START_GRACE_MS = 20000;"),
        "the start grace window is not about 20 s"
    );
    // [INVESTIGATE] A 503 hls_waiting must be retried, not shown as a dead end.
    for needle in [
        "const HLS_WAIT_BUDGET_MS = 30000;",
        "const HLS_WAIT_RETRY_MS = 500;",
        "const probeHlsPlaylist = async function (token) {",
        "code !== \"hls_waiting\"",
        "Waiting for a decodable programme",
        "await probeHlsPlaylist(token)",
    ] {
        assert!(body.contains(needle), "the page is missing {needle:?}");
    }
    let hls = &body[body
        .find("const isStartPhaseError = function (data) {")
        .expect("isStartPhaseError")..];
    let hls = &hls[..hls
        .find("/* The native HLS fallback")
        .expect("the end of playWithHlsJs")];
    for needle in [
        "START_GRACE_MS",
        "START_RETRY_MS",
        "levelEmptyError",
        "levelLoadError",
        "manifestLoadError",
        "sawSegment",
        "Starting…",
        "Hls.Events.FRAG_LOADED",
        "loadSource(HLS_URL)",
        "manifestLoadingMaxRetry",
        "isStartPhaseError(data)",
    ] {
        assert!(
            hls.contains(needle),
            "the start-phase handling is missing {needle:?}"
        );
    }
    assert!(
        hls.contains("if (!sawSegment && isStartPhaseError(data)) {"),
        "the start-phase branch is not gated on no segment yet"
    );
    assert!(
        hls.find("if (!sawSegment && isStartPhaseError(data)) {")
            .expect("the start-phase branch")
            < hls.find("showFailure(data);").expect("the genuine failure"),
        "a start-phase error must not reach the failure banner"
    );
    assert!(
        hls.matches("hlsInstance.loadSource(HLS_URL);").count() >= 2,
        "the start phase does not retry the manifest"
    );
    assert!(
        body.contains("noSegmentWithin"),
        "the 20 s watchdog does not report a no-segment failure"
    );

    // --- the settings panel -------------------------------------------------
    for needle in [
        "id=\"settings\"",
        "id=\"settings-table\"",
        "id=\"store-path\"",
        "id=\"status-lock\"",
        "id=\"status-current\"",
        "id=\"descramble-state\"",
        "id=\"descramble-keys\"",
        "id=\"init-button\"",
        "id=\"scan-all\"",
        "id=\"refresh-all\"",
        "id=\"stop-button\"",
        "id=\"job-line\"",
    ] {
        assert!(body.contains(needle), "settings is missing {needle:?}");
    }
    for needle in [
        "Scan all",
        "Refresh all listings",
        "Init device",
        "Start stream",
        "Stop stream",
        "Poll lock",
        "store_path",
        "formatWhen",
    ] {
        assert!(body.contains(needle), "settings is missing {needle:?}");
    }
    assert!(
        body.contains("startRefresh(\"auto\")"),
        "a page load stays the access-triggered refresh"
    );

    // --- [WATCHUI3] the channel list is an overlay on the player ------------
    // The bottom service-list section is gone from the page flow; the list is a
    // translucent panel inside the player, opened by its own button.
    for needle in [
        "id=\"services-section\"",
        "id=\"service-table\"",
        "id=\"service-rows\"",
    ] {
        assert!(
            !body.contains(needle),
            "the bottom service list is still in the page flow: {needle}"
        );
    }
    let player = &body[body.find("id=\"player-frame\"").expect("the player frame")..];
    let player = &player[..player.find("</section>").expect("the player section end")];
    // [WATCHUI5] First paint is the now-watching header/player plus the
    // now-playing detail panel in the old Settings section's place. The
    // settings controls themselves are still inside the overlay only.
    assert_eq!(
        body.matches("<section").count(),
        2,
        "first paint must carry the player section and the now-playing panel"
    );
    assert!(
        body.contains("<section id=\"now-detail\""),
        "the now-playing detail panel is missing from the page flow"
    );
    assert!(
        body.find("id=\"now-detail\"").expect("the detail panel")
            > body.find("</section>").expect("the player section end"),
        "the detail panel is not directly under the player"
    );
    assert!(
        !body.contains("<section id=\"settings\">"),
        "the Settings section is still in the page flow"
    );
    assert!(
        player.contains("<button id=\"channel-list-button\""),
        "the channel-list button is not inside the player container"
    );
    assert!(
        player.contains("<button id=\"settings-button\""),
        "the settings (gear) button is not inside the player container"
    );
    assert!(
        player.contains("id=\"channel-overlay\" hidden>"),
        "the channel overlay is not hidden by default"
    );
    assert!(
        player.contains("id=\"settings-overlay\" hidden>"),
        "the settings overlay is not hidden by default"
    );
    // [WATCHUI4] The chrome is at the UPPER right: the channel-list rule has a
    // top offset and no bottom offset; the old lower-right anchor is gone.
    let button_rule = css_rule(&body, "#channel-list-button");
    assert!(
        button_rule.contains("position: absolute;"),
        "the channel-list button is not positioned on the player: {button_rule}"
    );
    assert!(
        button_rule.contains("top: 0.6rem;"),
        "the channel-list button has no upper-right top offset: {button_rule}"
    );
    assert!(
        button_rule.contains("right: 0.6rem;"),
        "the channel-list button is not at the right edge: {button_rule}"
    );
    assert!(
        !button_rule.contains("bottom:"),
        "the channel-list button still carries a bottom offset: {button_rule}"
    );
    assert!(
        !body.contains("bottom: 3.1rem"),
        "the old lower-right channel-list position is still present"
    );
    let gear_rule = css_rule(&body, "#settings-button");
    assert!(
        gear_rule.contains("top: 0.6rem;") && gear_rule.contains("right: 0.6rem;"),
        "the gear is not grouped at the upper right: {gear_rule}"
    );
    // [WATCHUI4] The chosen button/overlay behaviour: the chrome hides while a
    // panel is open, so the panel's × / Escape / row tap are the close
    // affordances. Both panels and both buttons follow it.
    assert!(
        body.contains("#player-frame.panel-open #channel-list-button { display: none; }"),
        "the channel button is not hidden while a panel is open"
    );
    assert!(
        body.contains("#player-frame.panel-open #settings-button { display: none; }"),
        "the gear button is not hidden while a panel is open"
    );
    assert!(
        body.contains(
            "byId(\"player-frame\").classList.toggle(\"panel-open\", channelOpen || settingsOpen)"
        ),
        "the panel-open state is not applied to the player frame"
    );
    let overlay = &player[player
        .find("id=\"channel-overlay\"")
        .expect("the channel overlay")..];
    let overlay = &overlay[..overlay
        .find("id=\"settings-overlay\"")
        .expect("the settings overlay")];
    for needle in [
        "id=\"channel-tabs\"",
        "id=\"tab-terrestrial\"",
        "id=\"tab-bs\"",
        "id=\"tab-cs\"",
        "id=\"channel-rows\"",
        "id=\"channel-close\"",
        "id=\"stale-note\"",
        "id=\"service-empty\"",
    ] {
        assert!(
            overlay.contains(needle),
            "the channel overlay is missing {needle:?}"
        );
    }
    // A dark, partly see-through panel that scrolls when the list is long.
    for needle in [
        "background: rgba(13, 17, 23, 0.85)",
        "backdrop-filter: blur(6px)",
        "#channel-overlay[hidden] { display: none; }",
        "#channel-scroll { min-height: 0; overflow-y: auto;",
    ] {
        assert!(
            body.contains(needle),
            "the overlay panel is missing {needle:?}"
        );
    }
    // Fullscreen hands the screen to the native controls: no channel button,
    // gear or panel.
    for rule in [
        "#player-frame:fullscreen #channel-list-button",
        "#player-frame:-webkit-full-screen #channel-list-button",
        "#player-frame:fullscreen #settings-button",
        "#player-frame:-webkit-full-screen #settings-button",
        "#player-frame:fullscreen #settings-overlay",
        "#player-frame:-webkit-full-screen #settings-overlay",
    ] {
        assert!(
            body.contains(rule),
            "fullscreen does not hide the player chrome: {rule}"
        );
    }

    // --- [WATCHUI4] the settings overlay ------------------------------------
    // The whole former Settings section lives inside the player's translucent
    // overlay, in the channel panel's visual language, and is opened only by
    // the gear.
    let settings = &player[player
        .find("id=\"settings-overlay\"")
        .expect("the settings overlay")..];
    for needle in [
        "id=\"settings\"",
        "id=\"settings-head\"",
        "id=\"settings-close\"",
        "id=\"settings-scroll\"",
        "id=\"encoder-control\"",
        "id=\"encoder-software\"",
        "id=\"encoder-hardware\"",
        "id=\"encoder-status\"",
        "id=\"encoder-fallback\"",
        "id=\"encoder-error\"",
        "id=\"status-lock\"",
        "id=\"descramble-keys\"",
        "id=\"settings-table\"",
        "id=\"tune-form\"",
        "id=\"log\"",
    ] {
        assert!(
            settings.contains(needle),
            "the settings overlay is missing {needle:?}"
        );
    }
    for needle in [
        ">Software</button>",
        ">Hardware</button>",
        "Hardware encoder was unavailable",
    ] {
        assert!(
            settings.contains(needle),
            "the encoder control is missing {needle:?}"
        );
    }
    assert!(
        body.contains("#settings-overlay[hidden] { display: none; }"),
        "the settings overlay is not hidden by its attribute"
    );
    assert!(
        body.contains("#settings-overlay { position: absolute; inset: 0;"),
        "the settings overlay is not laid over the player"
    );
    assert!(
        body.contains(
            "#settings { display: flex; flex-direction: column; width: min(26rem, 100%);"
        ),
        "the settings panel does not use the channel panel's panel styling"
    );
    assert!(
        body.contains("#settings-scroll { min-height: 0; overflow-y: auto;"),
        "the settings panel body does not scroll"
    );
    // One panel at a time; the gear toggles its own overlay and × closes it.
    assert!(
        body.contains("setSettingsOpen(byId(\"settings-overlay\").hidden)"),
        "the gear button does not toggle the settings overlay"
    );
    assert!(
        body.contains(
            "byId(\"settings-close\").addEventListener(\"click\", function () { setSettingsOpen(false); });"
        ),
        "the settings × does not close the overlay"
    );
    assert!(
        body.contains("const setPanel = function (panel) {")
            && body.contains("byId(\"settings-overlay\").hidden = !settingsOpen;"),
        "the settings panel is not part of the one-panel state"
    );
    assert!(
        body.contains("if (document.fullscreenElement) { setPanel(null); }"),
        "fullscreen does not close the settings panel"
    );

    // --- [WATCHUI4] the encoder selector wiring -----------------------------
    let encoder = &body[body
        .find("const setEncoderControlsDisabled = function (disabled) {")
        .expect("the encoder block")..];
    let encoder = &encoder[..encoder
        .find("/* --- the channel-list overlay")
        .expect("the end of the encoder block")];
    for needle in [
        "request(\"/api/settings\"",
        "method: \"POST\"",
        "JSON.stringify({hls_encoder: value})",
        "body.hls_encoder",
        "setEncoderControlsDisabled(true)",
        "setEncoderControlsDisabled(false)",
        "button.disabled = encoderSaving;",
        "setEncoderError(",
        "encoderSetting = value;",
    ] {
        assert!(
            encoder.contains(needle),
            "the encoder wiring is missing {needle:?}"
        );
    }
    let status_body = &body[body
        .find("const renderStatusBody = function () {")
        .expect("renderStatusBody")..];
    let status_body = &status_body[..status_body
        .find("const syncView")
        .expect("the end of renderStatusBody")];
    for needle in [
        "h.encoder_setting",
        "h.encoder_active",
        "h.encoder_fell_back",
        "renderEncoder()",
    ] {
        assert!(
            status_body.contains(needle),
            "the status poll does not refresh the encoder state: {needle:?}"
        );
    }
    assert!(
        body.contains("loadEncoder();"),
        "the selector is not initialised from GET /api/settings on load"
    );
    assert_eq!(
        body.matches("setInterval(").count(),
        1,
        "no extra polling loop was added"
    );

    // One tappable row per service, built from the store shape. [WATCHUI5]
    // The row is text only: station name and `now_title`; the still,
    // description, time range and meta live in the detail panel instead.
    let render = &body[body
        .find("const renderServices = function () {")
        .expect("renderServices")..];
    let render = &render[..render
        .find("const renderSettings")
        .expect("the end of renderServices")];
    assert!(
        render.contains("byId(\"channel-rows\")"),
        "the service rows are not the overlay list"
    );
    assert!(
        render.contains("document.createElement(\"button\")"),
        "a service row is not tappable"
    );
    assert!(
        render.contains("selectService(row, service)"),
        "a tapped row does not tune the service"
    );
    for needle in ["service.now_title", "channel-prog", "channel-name"] {
        assert!(
            render.contains(needle),
            "the channel row is missing {needle:?}"
        );
    }
    assert!(
        render.contains("if (title !== \"\") {"),
        "a row without a title must show the station name only"
    );
    assert!(
        render.contains("button.className += \" current\";"),
        "the now-playing highlight was removed from the rows"
    );
    for gone in [
        "channel-thumb",
        "channel-desc",
        "channel-state",
        "service.thumb",
        "service.now_desc",
        "now_desc_long",
        "now_start",
        "now_end",
        "programmeLine",
        "programmeDescription",
    ] {
        assert!(
            !render.contains(gone),
            "the channel row still renders {gone:?}"
        );
    }
    assert!(
        !body.contains("channel-thumb") && !body.contains("channel-desc"),
        "the old thumbnail/description row styling is still in the page"
    );

    // --- [WATCHUI5] the now-playing detail panel ----------------------------
    // It lives in the old Settings section's place, shows the playing
    // service's station/title/still/descriptions, and degrades gracefully.
    for needle in [
        "id=\"now-detail\"",
        "id=\"now-detail-station\"",
        "id=\"now-detail-title\"",
        "id=\"now-detail-thumb\"",
        "id=\"now-detail-desc\"",
        "id=\"now-detail-long-wrap\"",
        "id=\"now-detail-long\"",
        "id=\"now-detail-hint\"",
        "<summary>More about this programme</summary>",
        "id=\"now-detail-thumb\" alt=\"\" hidden",
    ] {
        assert!(
            body.contains(needle),
            "the now-playing panel is missing {needle:?}"
        );
    }
    let detail = &body[body
        .find("const safeThumb = function (service) {")
        .expect("the detail panel helpers")..];
    let detail = &detail[..detail
        .find("const renderServices = function () {")
        .expect("the end of the detail panel helpers")];
    for needle in [
        "request(\"/api/live\"",
        "liveData.streaming",
        "liveData.target",
        "liveData.freq_hz",
        "liveData.services",
        "service[name]",
        "field(\"now_title\")",
        "field(\"now_desc\")",
        "field(\"now_desc_long\")",
        "safeThumb(service)",
        "byId(\"now-detail-station\")",
        "setDetailText(\"now-detail-title\"",
        "setDetailText(\"now-detail-desc\"",
        "setDetailText(\"now-detail-long\"",
        "now-detail-long-wrap",
        "setDetailImage(thumb)",
    ] {
        assert!(
            detail.contains(needle),
            "the detail panel is missing {needle:?}"
        );
    }
    assert!(
        detail.contains("if (url === \"\") {") && detail.contains("image.hidden = true;"),
        "an absent or broken still must hide the image element"
    );
    assert!(
        body.contains("await refreshLive();"),
        "the existing status tick does not refresh the live view"
    );
    let status_tick = &body[body
        .find("const renderStatus = async function () {")
        .expect("renderStatus")..];
    let status_tick = &status_tick[..status_tick
        .find("/* --- the encoder selector")
        .expect("the end of renderStatus")];
    assert!(
        status_tick.contains("await refreshLive();"),
        "the live refresh is not on the existing status poll"
    );
    assert!(
        body.contains("liveData === null") && body.contains("liveData.streaming !== true"),
        "the live view is not gated on the running stream"
    );

    // Close affordances: the toggle, the ×, and a service tap.
    assert!(
        body.contains("setChannelOpen(byId(\"channel-overlay\").hidden)"),
        "the channel-list button does not toggle the overlay"
    );
    assert!(
        body.contains(
            "byId(\"channel-close\").addEventListener(\"click\", function () { setChannelOpen(false); });"
        ),
        "the × button does not close the overlay"
    );
    let select = &body[body
        .find("const selectService = async function (row, service) {")
        .expect("selectService")..];
    let select = &select[..select
        .find("/* --- wiring")
        .expect("the end of selectService")];
    assert!(
        select.contains("setChannelOpen(false);"),
        "tapping a service does not close the overlay"
    );
    for step in [
        "/api/stream?action=stop",
        "tuneWithWait(token",
        "startStreamWithWait(token)",
        "startPlayback(token)",
    ] {
        assert!(
            select.contains(step),
            "the tap-to-watch flow is missing {step:?}"
        );
    }

    // --- timestamps stay out of the channel list ----------------------------
    for needle in [
        "scanned_at",
        "listings_refreshed_at",
        "formatWhen",
        "toLocaleString",
        "never",
    ] {
        assert!(
            !overlay.contains(needle),
            "the channel list carries {needle:?}"
        );
    }

    // --- first-party only ---------------------------------------------------
    // The page itself names no external origin at all, and loads exactly one
    // script: the vendored hls.js from this server.
    assert!(!body.contains("http://"), "the page names an http origin");
    assert!(!body.contains("https://"), "the page names an https origin");
    assert_eq!(
        body.matches("<script src=").count(),
        1,
        "exactly one external script tag"
    );
    assert!(
        body.contains("<script src=\"/assets/hls.min.js\"></script>"),
        "the one script is the vendored hls.js"
    );
    for cdn in ["cdn.", "cdnjs", "jsdelivr", "unpkg", "googleapis"] {
        assert!(!body.contains(cdn), "the page references a CDN: {cdn}");
    }

    // --- the vendored asset -------------------------------------------------
    let asset = get(server.addr, "/assets/hls.min.js");
    assert_eq!(asset.status, 200);
    assert_eq!(asset.header("content-type"), Some(JS_TYPE));
    assert_eq!(asset.header("cache-control"), Some("no-store"));
    let length: usize = asset
        .header("content-length")
        .expect("Content-Length")
        .parse()
        .expect("a decimal Content-Length");
    assert_eq!(length, asset.body.len(), "the asset's Content-Length");
    let vendored = fs::metadata(concat!(env!("CARGO_MANIFEST_DIR"), "/assets/hls.min.js"))
        .expect("the vendored hls.js")
        .len();
    assert_eq!(
        asset.body.len() as u64,
        vendored,
        "the served asset is the vendored file"
    );
    assert!(
        asset.body.contains("version 1.7.4"),
        "the vendored build is hls.js 1.7.4"
    );
    for cdn in ["cdn.", "cdnjs", "jsdelivr", "unpkg", "googleapis"] {
        assert!(
            !asset.body.contains(cdn),
            "the asset references a CDN: {cdn}"
        );
    }
    let head_asset = head(server.addr, "/assets/hls.min.js");
    assert_eq!(head_asset.status, 200);
    assert_eq!(
        head_asset.header("content-length"),
        asset.header("content-length"),
        "HEAD reports the asset's length"
    );
    assert!(head_asset.body.is_empty(), "HEAD carries no body");
    let missing = get(server.addr, "/assets/other.js");
    assert_eq!(missing.status, 404, "only the vendored asset is served");

    println!(
        "ui 200 viewing screen: player + 3 tabs + settings; no dates in the list; \
         no external reference; hls.js 1.7.4 {} B",
        asset.body.len()
    );
    let status = server.terminate();
    assert!(status.success());
    server.cleanup();
}

/// The body of the one CSS rule for `selector` in the served page.
fn css_rule<'a>(page: &'a str, selector: &str) -> &'a str {
    let open = format!("{selector} {{");
    let start = page
        .find(&open)
        .unwrap_or_else(|| panic!("the page has no CSS rule {selector:?}"));
    let rest = &page[start..];
    &rest[..rest.find('}').expect("the end of the CSS rule")]
}

/// [FIX5] Polls `/api/scan` until the job's kind/state match. The body keeps
/// the whole store, so the target sections can be asserted afterwards.
fn wait_for_job(addr: SocketAddr, kind: &str, want: &str, timeout: Duration) -> String {
    let deadline = Instant::now() + timeout;
    loop {
        let body = get(addr, "/api/scan").body;
        if job_state(&body).as_deref() == Some(want) {
            assert!(body.contains(&format!("\"kind\":\"{kind}\"")));
            return body;
        }
        if Instant::now() >= deadline {
            panic!("job never reached {want}: {body}");
        }
        thread::sleep(Duration::from_millis(20));
    }
}

/// The job object's `state`, or None when `"job":null`.
fn job_state(body: &str) -> Option<String> {
    let start = body.find("\"job\":{")?;
    Some(string_field(&body[start..], "state"))
}

/// The slice starting at one target's section object.
fn target_section<'a>(body: &'a str, target: &str) -> &'a str {
    let marker = format!("\"{target}\":{{\"target\":\"{target}\"");
    let start = body
        .find(&marker)
        .unwrap_or_else(|| panic!("no {target} section: {body}"));
    let rest = &body[start..];
    // The sections are ordered; bound the slice so a later target's null
    // timestamp is not read as this target's.
    let end = match target {
        "terrestrial" => rest.find(",\"bs\":{").unwrap_or(rest.len()),
        "bs" => rest.find(",\"cs\":{").unwrap_or(rest.len()),
        _ => rest.len(),
    };
    &rest[..end]
}

/// A unique scan-store path for one test instance.
fn unique_store(name: &str) -> PathBuf {
    env::temp_dir().join(format!("xit-scan-store-{}-{name}.json", std::process::id()))
}

/// Rewrites a store's timestamps to the distant past so the freshness window
/// treats the target as stale.
fn age_store(path: &PathBuf) {
    let text = fs::read_to_string(path).expect("the store exists");
    let text = set_timestamp(&text, "scanned_at", 1000);
    let text = set_timestamp(&text, "listings_refreshed_at", 1000);
    fs::write(path, text).expect("rewrite the store");
}

/// Replaces every value of one integer-or-null timestamp key.
fn set_timestamp(text: &str, key: &str, value: u64) -> String {
    let marker = format!("\"{key}\":");
    let mut out = String::with_capacity(text.len());
    let mut rest = text;
    while let Some(position) = rest.find(&marker) {
        let (head, tail) = rest.split_at(position + marker.len());
        out.push_str(head);
        out.push_str(&value.to_string());
        if let Some(after) = tail.strip_prefix("null") {
            rest = after;
        } else {
            let digits = tail.chars().take_while(char::is_ascii_digit).count();
            rest = &tail[digits..];
        }
    }
    out.push_str(rest);
    out
}

struct Server {
    child: Child,
    addr: SocketAddr,
    log_path: PathBuf,
    store_path: PathBuf,
    settings_path: PathBuf,
    /// [EPG] Per-instance guide/recordings paths so the suite never writes into
    /// the crate directory and two instances cannot share a guide.
    guide_path: PathBuf,
    recordings_dir: PathBuf,
}

impl Server {
    fn start(extra: &[&str]) -> Self {
        Self::start_with_guide(extra, None)
    }

    /// [RECLOCK] The same instance with a pre-seeded guide store, so a test can
    /// reserve an event on a mux the fake EIT did not come from.
    fn start_with_guide(extra: &[&str], guide: Option<String>) -> Self {
        Self::start_with_stores(extra, guide, None)
    }

    /// [CMINC] Seeds both stores: the guide and the recordings index beside it.
    /// Used to hand the actor a `recorded` entry whose ranges are already final.
    fn start_with_recording_index(
        extra: &[&str],
        guide: Option<String>,
        recordings: String,
    ) -> Self {
        Self::start_with_stores(extra, guide, Some(recordings))
    }

    fn start_with_stores(
        extra: &[&str],
        guide: Option<String>,
        recordings: Option<String>,
    ) -> Self {
        let port = free_port();
        let name = format!("xit-server-{}-{port}.log", std::process::id());
        let log_path = env::temp_dir().join(name);
        let _ = fs::remove_file(&log_path);
        // Every instance gets its own store unless the caller names one; the
        // default is emitted before `extra`, so an explicit --scan-store wins.
        let store_path = unique_store(&format!("default-{port}"));
        let _ = fs::remove_file(&store_path);
        // A per-instance settings file keeps the suite out of the crate's
        // working directory; an explicit --settings-store in `extra` wins
        // because it is emitted later on the command line.
        let settings_path = unique_store(&format!("settings-default-{port}"));
        let _ = fs::remove_file(&settings_path);
        /* [RECLOCK] The recordings index lives beside the guide store, so a
         * per-instance directory isolates both (the old flat /tmp name let two
         * test instances share one recordings index). */
        let guide_dir = env::temp_dir().join(format!("xit-guide-{}-{port}", std::process::id()));
        let _ = fs::remove_dir_all(&guide_dir);
        fs::create_dir_all(&guide_dir).expect("guide dir");
        let guide_path = guide_dir.join("xit-guide.json");
        if let Some(text) = guide {
            fs::write(&guide_path, text).expect("seed the guide store");
        }
        if let Some(text) = recordings {
            fs::write(guide_dir.join("xit-recordings.json"), text)
                .expect("seed the recordings index");
        }
        let recordings_dir =
            env::temp_dir().join(format!("xit-recordings-{}-{port}", std::process::id()));
        let _ = fs::remove_dir_all(&recordings_dir);
        let mut command = Command::new(env!("CARGO_BIN_EXE_xit-server"));
        command
            .arg("--listen")
            .arg(format!("127.0.0.1:{port}"))
            .arg("--log")
            .arg(&log_path)
            .arg("--scan-store")
            .arg(&store_path)
            .arg("--settings-store")
            .arg(&settings_path)
            .arg("--guide-store")
            .arg(&guide_path)
            .arg("--recordings-dir")
            .arg(&recordings_dir)
            .args(extra)
            .env_remove("XIT_FFI_RING_BYTES")
            .stdout(Stdio::null())
            .stderr(Stdio::null());
        let child = command.spawn().expect("cannot start the xit-server binary");
        let mut server = Self {
            child,
            addr: format!("127.0.0.1:{port}")
                .parse()
                .expect("a loopback address"),
            log_path,
            store_path,
            settings_path,
            guide_path,
            recordings_dir,
        };
        server.wait_until_ready();
        server
    }

    fn wait_until_ready(&mut self) {
        let deadline = Instant::now() + Duration::from_secs(10);
        loop {
            if let Ok(Some(status)) = self.child.try_wait() {
                panic!(
                    "the server exited early ({status}); log:\n{}",
                    self.log_contents()
                );
            }
            if TcpStream::connect(self.addr).is_ok() {
                return;
            }
            if Instant::now() >= deadline {
                panic!(
                    "no listener on {} after 10 s; log:\n{}",
                    self.addr,
                    self.log_contents()
                );
            }
            thread::sleep(Duration::from_millis(20));
        }
    }

    fn terminate(&mut self) -> ExitStatus {
        let pid = self.child.id();
        let sent = Command::new("sh")
            .arg("-c")
            .arg(format!("kill -TERM {pid}"))
            .status()
            .map(|status| status.success())
            .unwrap_or(false);
        if !sent {
            let _ = self.child.kill();
        }
        let deadline = Instant::now() + Duration::from_secs(5);
        loop {
            match self.child.try_wait() {
                Ok(Some(status)) => return status,
                Ok(None) if Instant::now() < deadline => thread::sleep(Duration::from_millis(20)),
                Ok(None) => {
                    let _ = self.child.kill();
                    panic!("the server did not exit within 5 s of SIGTERM");
                }
                Err(error) => panic!("cannot wait for the server: {error}"),
            }
        }
    }

    fn log_contents(&self) -> String {
        fs::read_to_string(&self.log_path).unwrap_or_default()
    }

    fn cleanup(&self) {
        let _ = fs::remove_file(&self.log_path);
        let _ = fs::remove_file(&self.store_path);
        let _ = fs::remove_file(&self.settings_path);
        let _ = fs::remove_file(self.settings_path.with_file_name(format!(
            "{}.tmp",
            self.settings_path
                .file_name()
                .and_then(|name| name.to_str())
                .unwrap_or("xit-settings.json")
        )));
        let _ = fs::remove_file(self.store_path.with_file_name(format!(
            "{}.tmp",
            self.store_path
                .file_name()
                .and_then(|name| name.to_str())
                .unwrap_or("xit-scan-results.json")
        )));
    }
}

impl Drop for Server {
    fn drop(&mut self) {
        if let Ok(None) = self.child.try_wait() {
            let _ = self.child.kill();
            let _ = self.child.wait();
        }
    }
}

/// Binds an ephemeral port and releases it for the server to reuse.
fn free_port() -> u16 {
    let listener = TcpListener::bind(("127.0.0.1", 0)).expect("an ephemeral port");
    let port = listener.local_addr().expect("the ephemeral address").port();
    drop(listener);
    port
}

/// One HTTP response: status, parsed headers and the body text.
struct Response {
    status: u16,
    headers: Vec<(String, String)>,
    body: String,
}

impl Response {
    fn header(&self, name: &str) -> Option<&str> {
        self.headers
            .iter()
            .find(|(key, _)| key.eq_ignore_ascii_case(name))
            .map(|(_, value)| value.as_str())
    }

    fn code(&self) -> String {
        let marker = "\"error\":\"";
        let start = match self.body.find(marker) {
            Some(position) => position + marker.len(),
            None => panic!("no error code in the body: {}", self.body),
        };
        let rest = &self.body[start..];
        let end = match rest.find('"') {
            Some(position) => position,
            None => panic!("unterminated error code: {}", self.body),
        };
        rest[..end].to_string()
    }
}

fn get(addr: SocketAddr, path: &str) -> Response {
    let mut raw = String::from("GET ");
    raw.push_str(path);
    raw.push_str(" HTTP/1.1\r\nHost: xit-server\r\nConnection: close\r\n\r\n");
    send(addr, &raw)
}

fn head(addr: SocketAddr, path: &str) -> Response {
    let mut raw = String::from("HEAD ");
    raw.push_str(path);
    raw.push_str(" HTTP/1.1\r\nHost: xit-server\r\nConnection: close\r\n\r\n");
    send(addr, &raw)
}

fn post(addr: SocketAddr, path: &str) -> Response {
    let mut raw = String::from("POST ");
    raw.push_str(path);
    raw.push_str(" HTTP/1.1\r\nHost: xit-server\r\n");
    raw.push_str("Content-Length: 0\r\nConnection: close\r\n\r\n");
    send(addr, &raw)
}

fn send(addr: SocketAddr, raw: &str) -> Response {
    let mut stream = TcpStream::connect(addr).expect("connect to the server");
    stream
        .set_read_timeout(Some(Duration::from_secs(15)))
        .expect("set the read timeout");
    stream.write_all(raw.as_bytes()).expect("send the request");
    let _ = stream.shutdown(Shutdown::Write);
    let mut data = Vec::new();
    stream.read_to_end(&mut data).expect("read the response");
    parse_response(&data)
}

fn parse_response(data: &[u8]) -> Response {
    let split = data
        .windows(4)
        .position(|window| window == b"\r\n\r\n".as_slice())
        .unwrap_or_else(|| panic!("no header terminator in the response"));
    let head = String::from_utf8_lossy(&data[..split]).into_owned();
    let body = String::from_utf8_lossy(&data[split + 4..]).into_owned();
    let mut lines = head.split("\r\n");
    let request_line = lines.next().unwrap_or("");
    let status = match request_line
        .split(' ')
        .nth(1)
        .map(|code| code.parse::<u16>())
    {
        Some(Ok(status)) => status,
        _ => panic!("bad status line: {request_line}"),
    };
    let mut headers = Vec::new();
    for line in lines {
        if line.is_empty() {
            continue;
        }
        if let Some((name, value)) = line.split_once(':') {
            headers.push((name.trim().to_string(), value.trim().to_string()));
        }
    }
    assert!(
        !headers
            .iter()
            .any(|(name, _)| name.eq_ignore_ascii_case("transfer-encoding")),
        "only /stream.ts answers chunked; this parser is close-delimited"
    );
    Response {
        status,
        headers,
        body,
    }
}

/// A chunked `/stream.ts` client: headers plus a de-chunking reader.
struct StreamClient {
    stream: TcpStream,
    pending: Vec<u8>,
    status: u16,
    headers: Vec<(String, String)>,
}

impl StreamClient {
    fn open(addr: SocketAddr, path: &str) -> Self {
        let mut stream = TcpStream::connect(addr).expect("connect to the server");
        stream
            .set_read_timeout(Some(Duration::from_secs(20)))
            .expect("set the read timeout");
        stream
            .set_write_timeout(Some(Duration::from_secs(20)))
            .expect("set the write timeout");
        let raw = format!("GET {path} HTTP/1.1\r\nHost: xit-server\r\nConnection: close\r\n\r\n");
        stream
            .write_all(raw.as_bytes())
            .expect("send the stream request");
        let mut client = Self {
            stream,
            pending: Vec::new(),
            status: 0,
            headers: Vec::new(),
        };
        client.read_head();
        client
    }

    fn read_head(&mut self) {
        loop {
            if let Some(end) = find_window(&self.pending, b"\r\n\r\n") {
                let window = &self.pending[..end];
                let head = String::from_utf8_lossy(window).into_owned();
                self.pending.drain(..end + 4);
                let mut lines = head.split("\r\n");
                let status_line = lines.next().unwrap_or("");
                self.status = status_line
                    .split(' ')
                    .nth(1)
                    .and_then(|code| code.parse().ok())
                    .unwrap_or_else(|| panic!("bad status line: {status_line}"));
                for line in lines {
                    if line.is_empty() {
                        continue;
                    }
                    if let Some((name, value)) = line.split_once(':') {
                        self.headers
                            .push((name.trim().to_string(), value.trim().to_string()));
                    }
                }
                return;
            }
            if !self.fill() {
                panic!("the connection closed before the header block");
            }
        }
    }

    fn header(&self, name: &str) -> Option<&str> {
        self.headers
            .iter()
            .find(|(key, _)| key.eq_ignore_ascii_case(name))
            .map(|(_, value)| value.as_str())
    }

    fn fill(&mut self) -> bool {
        let mut buffer = [0u8; 8192];
        match self.stream.read(&mut buffer) {
            Ok(0) => false,
            Ok(read) => {
                self.pending.extend_from_slice(&buffer[..read]);
                true
            }
            Err(_) => false,
        }
    }

    fn take(&mut self, count: usize) -> Vec<u8> {
        while self.pending.len() < count {
            assert!(
                self.fill(),
                "the server closed before the response was complete"
            );
        }
        let taken = self.pending[..count].to_vec();
        self.pending.drain(..count);
        taken
    }

    fn read_line(&mut self) -> String {
        loop {
            if let Some(end) = find_window(&self.pending, b"\r\n") {
                let window = &self.pending[..end];
                let line = String::from_utf8_lossy(window).into_owned();
                self.pending.drain(..end + 2);
                return line;
            }
            assert!(self.fill(), "the server closed inside a chunk header");
        }
    }

    /// One chunk; `None` is the terminating chunk.
    fn next_chunk(&mut self) -> Option<Vec<u8>> {
        let line = self.read_line();
        let size = usize::from_str_radix(line.trim(), 16)
            .unwrap_or_else(|_| panic!("bad chunk size line: {line:?}"));
        if size == 0 {
            return None;
        }
        let data = self.take(size);
        let tail = self.take(2);
        assert_eq!(tail, b"\r\n".to_vec(), "a chunk ends with CRLF");
        Some(data)
    }

    fn read_to_end(&mut self) -> (Vec<u8>, Vec<usize>) {
        let mut body = Vec::new();
        let mut sizes = Vec::new();
        while let Some(chunk) = self.next_chunk() {
            sizes.push(chunk.len());
            body.extend_from_slice(&chunk);
        }
        (body, sizes)
    }
}

/// Returns the first index of `needle` in `buffer`.
fn find_window(buffer: &[u8], needle: &[u8]) -> Option<usize> {
    buffer
        .windows(needle.len())
        .position(|window| window == needle)
}

/// Polls `/api/status` until the connected-client count matches.
fn wait_for_clients(addr: SocketAddr, expected: i64, timeout: Duration) -> String {
    let deadline = Instant::now() + timeout;
    loop {
        let body = get(addr, "/api/status").body;
        if number_field(&body, "clients") == expected {
            return body;
        }
        if Instant::now() >= deadline {
            panic!("clients never reached {expected}: {body}");
        }
        thread::sleep(Duration::from_millis(20));
    }
}

/// Replaces the two non-deterministic integers with `0` before a comparison.
fn normalize_status(body: &str) -> String {
    let mut normalized = body.to_string();
    for marker in ["\"uptime_s\":", "\"age_ms\":"] {
        if let Some(position) = normalized.find(marker) {
            let start = position + marker.len();
            let digits = normalized[start..]
                .chars()
                .take_while(char::is_ascii_digit)
                .count();
            assert!(digits > 0, "expected an integer after {marker}");
            normalized.replace_range(start..start + digits, "0");
        }
    }
    normalized
}

/// Reads one non-negative integer field, asserting it is present.
fn dynamic_value(body: &str, key: &str) -> u64 {
    let marker = format!("\"{key}\":");
    let start = match body.find(marker.as_str()) {
        Some(position) => position + marker.len(),
        None => panic!("no {key} in the status body"),
    };
    let digits: String = body[start..]
        .chars()
        .take_while(char::is_ascii_digit)
        .collect();
    assert!(!digits.is_empty(), "expected an integer after {key}");
    digits.parse().expect("a decimal integer")
}

/// Reads one integer field of the `hls` object.
///
/// A plain `dynamic_value` search would find the earlier `stream` object's
/// `dropped_bytes`, which is the ring's counter, not the stage's.
fn hls_value(body: &str, key: &str) -> u64 {
    let start = body
        .find("\"hls_stage\":{")
        .unwrap_or_else(|| panic!("no hls section in the status body: {body}"));
    dynamic_value(&body[start..], key)
}

/// Reads one integer field of a JSON object.
fn number_field(body: &str, key: &str) -> i64 {
    let marker = format!("\"{key}\":");
    let start = match body.find(marker.as_str()) {
        Some(position) => position + marker.len(),
        None => panic!("no {key} in the body: {body}"),
    };
    let rest = &body[start..];
    let end = match rest.find([',', '}']) {
        Some(position) => position,
        None => rest.len(),
    };
    rest[..end]
        .parse()
        .unwrap_or_else(|_| panic!("{key} is not an integer"))
}

/// Reads one string field of a JSON object.
fn string_field(body: &str, key: &str) -> String {
    let marker = format!("\"{key}\":\"");
    let start = match body.find(marker.as_str()) {
        Some(position) => position + marker.len(),
        None => panic!("no {key} in the body: {body}"),
    };
    let rest = &body[start..];
    let end = rest.find('"').expect("an unterminated JSON string");
    rest[..end].to_string()
}

/// Reads one boolean field of a JSON object.
fn bool_field(body: &str, key: &str) -> bool {
    let marker = format!("\"{key}\":");
    let start = match body.find(marker.as_str()) {
        Some(position) => position + marker.len(),
        None => panic!("no {key} in the body: {body}"),
    };
    let rest = &body[start..];
    if rest.starts_with("true") {
        true
    } else if rest.starts_with("false") {
        false
    } else {
        panic!("{key} is not a JSON boolean: {body}")
    }
}

/// The `client_drops` array body of a status document (without the brackets).
fn client_drops_json(body: &str) -> &str {
    let marker = "\"client_drops\":[";
    let start = match body.find(marker) {
        Some(position) => position + marker.len(),
        None => panic!("no client_drops in the body: {body}"),
    };
    let rest = &body[start..];
    let end = rest.find(']').unwrap_or(rest.len());
    &body[start..start + end]
}

/// How many `client_drops` entries a status document carries.
fn client_drop_entries(body: &str) -> usize {
    let section = client_drops_json(body);
    if section.is_empty() {
        0
    } else {
        section.matches("\"id\":").count()
    }
}

/// The `client_drops` ids, in accept order.
fn client_ids(body: &str) -> Vec<i64> {
    let section = client_drops_json(body);
    let mut ids = Vec::new();
    let mut rest = section;
    while let Some(position) = rest.find("\"id\":") {
        rest = &rest[position + "\"id\":".len()..];
        let digits: String = rest.chars().take_while(char::is_ascii_digit).collect();
        ids.push(digits.parse().expect("a decimal client id"));
    }
    ids
}

// ---------------------------------------------------------------- [EPG] routes

fn delete(addr: SocketAddr, path: &str) -> Response {
    let mut raw = String::from("DELETE ");
    raw.push_str(path);
    raw.push_str(" HTTP/1.1\r\nHost: xit-server\r\nConnection: close\r\n\r\n");
    send(addr, &raw)
}

/// The first decimal value of `"key":` at or after `from`.
fn json_number_after(text: &str, key: &str, from: usize) -> Option<u64> {
    let pattern = format!("\"{key}\":");
    let at = text[from..].find(&pattern)? + from + pattern.len();
    let tail = &text[at..];
    let end = tail
        .find(|character: char| !character.is_ascii_digit())
        .unwrap_or(tail.len());
    tail[..end].parse().ok()
}

fn json_string_after(text: &str, key: &str, from: usize) -> Option<String> {
    let pattern = format!("\"{key}\":\"");
    let at = text[from..].find(&pattern)? + from + pattern.len();
    let tail = &text[at..];
    let end = tail.find('"')?;
    Some(tail[..end].to_string())
}

fn wait_for_guide(addr: SocketAddr, needle: &str) -> String {
    let deadline = Instant::now() + Duration::from_secs(20);
    loop {
        let now = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|duration| duration.as_secs())
            .unwrap_or(0);
        let response = get(
            addr,
            &format!("/api/guide?from={now}&to={}", now + 2 * 86400),
        );
        if response.status == 200 && response.body.contains(needle) {
            return response.body;
        }
        if Instant::now() >= deadline {
            panic!(
                "no guide event {needle:?} within 20 s; last body:\n{}",
                response.body
            );
        }
        thread::sleep(Duration::from_millis(250));
    }
}

/// [EPG] A `/stream.ts` consumer: the actor only pumps while a client is
/// attached, and the live guide/recording paths both ride that pump.
fn attach_stream(
    addr: SocketAddr,
) -> (
    std::sync::Arc<std::sync::atomic::AtomicBool>,
    thread::JoinHandle<()>,
) {
    use std::sync::atomic::AtomicBool;
    use std::sync::Arc;
    let stop = Arc::new(AtomicBool::new(false));
    let flag = Arc::clone(&stop);
    let handle = thread::spawn(move || {
        let mut stream = TcpStream::connect(addr).expect("connect the stream client");
        stream
            .write_all(b"GET /stream.ts HTTP/1.1\r\nHost: xit-server\r\nConnection: close\r\n\r\n")
            .expect("request the stream");
        let mut buffer = [0u8; 32 * 1024];
        loop {
            if flag.load(std::sync::atomic::Ordering::Relaxed) {
                break;
            }
            match stream.read(&mut buffer) {
                Ok(0) => break,
                Ok(_) => {}
                Err(_) => break,
            }
        }
    });
    (stop, handle)
}

/// [EPG] Gate: the fake schedule EIT reaches /api/guide, a reservation fires on
/// the live stream (fan-out), the TS converts, the file plays, and Delete
/// removes it. Also covers cancelling a future reservation.
#[test]
fn guide_and_timer_recording_round_trip() {
    use std::os::unix::fs::PermissionsExt;

    let fixture = env::temp_dir().join(format!("xit-mp4-{}.mp4", std::process::id()));
    let mut bytes = vec![0u8; 70_000];
    bytes[4..8].copy_from_slice(b"ftyp");
    bytes[64..68].copy_from_slice(b"moov");
    fs::write(&fixture, &bytes).expect("write the MP4 fixture");
    let converter = env::temp_dir().join(format!("xit-conv-{}.sh", std::process::id()));
    fs::write(
        &converter,
        format!(
            "#!/bin/sh\nfor a in \"$@\"; do out=\"$a\"; done\ncp '{}' \"$out\"\n",
            fixture.display()
        ),
    )
    .expect("write the converter");
    let mut permissions = fs::metadata(&converter)
        .expect("converter metadata")
        .permissions();
    permissions.set_mode(0o755);
    fs::set_permissions(&converter, permissions).expect("make the converter executable");
    let converter_text = converter.to_string_lossy().into_owned();

    let server = Server::start(&[
        "--fake-psi",
        "--fake-buffers",
        "0",
        "--fake-bps",
        "8000000",
        "--record-cmd",
        &converter_text,
    ]);
    let addr = server.addr;

    let tuned = post(addr, "/api/tune?band=isdb-t&freq_hz=473142000");
    assert_eq!(tuned.status, 200, "tune: {}", tuned.body);
    let started = post(addr, "/api/stream?action=start");
    assert_eq!(started.status, 200, "stream start: {}", started.body);

    let (stream_stop, stream_handle) = attach_stream(addr);
    let guide = wait_for_guide(addr, "Fake Schedule 1-1");
    let service_at = guide.find("\"services\":[").expect("services array");
    let events_at = guide.find("\"events\":[").expect("events array");
    let freq_hz = json_number_after(&guide, "freq_hz", service_at).expect("freq_hz");
    let service_id = json_number_after(&guide, "service_id", service_at).expect("service_id");
    let event_id = json_number_after(&guide, "event_id", events_at).expect("event_id");
    let start = json_number_after(&guide, "start", events_at).expect("start");
    assert_eq!(freq_hz, 473_142_000);
    assert_eq!(service_id, 0x0400);

    let reservation = format!(
        "{{\"band\":\"isdb-t\",\"freq_hz\":{freq_hz},\"service_id\":{service_id},\
         \"event_id\":{event_id},\"start\":{start}}}"
    );
    let created = post_json(addr, "/api/recordings", &reservation);
    assert_eq!(created.status, 201, "reserve: {}", created.body);
    let id = json_string_after(&created.body, "id", 0).expect("recording id");
    assert!(created.body.contains("\"state\":\"reserved\""));

    let listed = get(addr, "/api/recordings");
    assert_eq!(listed.status, 200);
    assert!(listed.body.contains(&id), "list: {}", listed.body);

    /* Wait for the event to air, then for the 6 s capture and the conversion. */
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|duration| duration.as_secs())
        .unwrap_or(0);
    if start + 1 > now {
        thread::sleep(Duration::from_secs(start + 1 - now));
    }
    let deadline = Instant::now() + Duration::from_secs(40);
    let mut state = String::new();
    let mut body = String::new();
    loop {
        let list = get(addr, "/api/recordings");
        assert_eq!(list.status, 200);
        body = list.body;
        state = json_string_after(&body, "state", 0).unwrap_or_default();
        if matches!(
            state.as_str(),
            "ready" | "conversion_failed" | "interrupted" | "disk_full"
        ) {
            break;
        }
        if Instant::now() >= deadline {
            panic!("recording did not finish within 40 s; state={state} body={body}");
        }
        thread::sleep(Duration::from_millis(500));
    }
    assert!(
        state == "ready" || state == "conversion_failed",
        "unexpected recording state {state}: {body}"
    );

    /* Play it through the route: the locator, never a derived path. */
    let play_url = json_string_after(&body, "play_url", 0).expect("play_url");
    let played = get(addr, &play_url);
    assert_eq!(played.status, 200, "play {play_url}: {}", played.body);
    let length = played
        .header("Content-Length")
        .and_then(|value| value.parse::<u64>().ok())
        .unwrap_or(0);
    assert!(length > 0, "the recorded file is empty: {}", played.body);

    /* A range request selects the same locator. */
    let mut raw = String::from("GET ");
    raw.push_str(&play_url);
    raw.push_str(" HTTP/1.1\r\nHost: xit-server\r\nRange: bytes=0-63\r\nConnection: close\r\n\r\n");
    let ranged = send(addr, &raw);
    assert_eq!(ranged.status, 206, "range: {}", ranged.body);
    assert_eq!(ranged.header("Content-Range").is_some(), true);

    /* Delete a completed recording: the file goes away too. */
    let deleted = delete(addr, &format!("/api/recordings?id={id}"));
    assert_eq!(deleted.status, 200, "delete: {}", deleted.body);
    assert!(deleted.body.contains("\"deleted\":true"));
    let after = get(addr, "/api/recordings");
    assert!(!after.body.contains(&id), "still listed: {}", after.body);

    /* Cancel a future reservation (event 2 starts ten minutes after the run). */
    let far_start = start + 590;
    let far = format!(
        "{{\"band\":\"isdb-t\",\"freq_hz\":{freq_hz},\"service_id\":{service_id},\
         \"event_id\":2,\"start\":{far_start}}}"
    );
    let created = post_json(addr, "/api/recordings", &far);
    assert_eq!(created.status, 201, "second reserve: {}", created.body);
    let second = json_string_after(&created.body, "id", 0).expect("second id");
    let duplicate = post_json(addr, "/api/recordings", &far);
    assert_eq!(duplicate.status, 409, "duplicate: {}", duplicate.body);
    let cancelled = delete(addr, &format!("/api/recordings?id={second}"));
    assert_eq!(cancelled.status, 200, "cancel: {}", cancelled.body);

    let unknown = post_json(
        addr,
        "/api/recordings",
        "{\"band\":\"isdb-t\",\"freq_hz\":473142000,\"service_id\":1024,\"event_id\":99}",
    );
    assert_eq!(unknown.status, 404, "unknown event: {}", unknown.body);

    stream_stop.store(true, std::sync::atomic::Ordering::Relaxed);
    let stop = post(addr, "/api/stream?action=stop");
    assert_eq!(stop.status, 200);
    let _ = stream_handle.join();
    let _ = &server.guide_path;
    let _ = fs::remove_file(&fixture);
    let _ = fs::remove_file(&converter);
}

/// [HLSOPT] A timer recording still completes end to end with `--hls off`.
///
/// The capture comes off the device stream and the MP4 comes from
/// `--record-cmd`; the HLS encoder is a separate child that must never be
/// spawned. The converter and the encoder both leave a marker, so the test
/// proves which command ran.
#[test]
fn hls_off_recording_completes() {
    let dir = env::temp_dir().join(format!("xit-hlsoff-rec-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).expect("create the HLSOPT work dir");
    let fixture = dir.join("fixture.mp4");
    let mut bytes = vec![0u8; 70_000];
    bytes[4..8].copy_from_slice(b"ftyp");
    bytes[64..68].copy_from_slice(b"moov");
    fs::write(&fixture, &bytes).expect("write the MP4 fixture");

    let converted = dir.join("converted");
    let converter = dir.join("convert.sh");
    executable_script(
        &converter,
        &format!(
            "#!/bin/sh\nfor a in \"$@\"; do out=\"$a\"; done\ncp '{}' \"$out\"\ntouch '{}'\n",
            fixture.display(),
            converted.display()
        ),
    );
    let hls_stamp = dir.join("hls-invoked");
    let encoder = dir.join("encoder.sh");
    executable_script(
        &encoder,
        &format!(
            "#!/bin/sh\ncase \" $* \" in *\" -f hls \"*) touch '{}' ;; esac\nexit 1\n",
            hls_stamp.display()
        ),
    );
    let converter_arg = converter.to_string_lossy().into_owned();
    let encoder_arg = encoder.to_string_lossy().into_owned();

    let server = Server::start(&[
        "--fake-psi",
        "--fake-buffers",
        "0",
        "--fake-bps",
        "8000000",
        "--hls",
        "off",
        "--hls-cmd",
        &encoder_arg,
        "--record-cmd",
        &converter_arg,
    ]);
    let addr = server.addr;

    let tuned = post(addr, "/api/tune?band=isdb-t&freq_hz=473142000");
    assert_eq!(tuned.status, 200, "tune: {}", tuned.body);
    let started = post(addr, "/api/stream?action=start");
    assert_eq!(started.status, 200, "stream start: {}", started.body);

    let (stream_stop, stream_handle) = attach_stream(addr);
    let guide = wait_for_guide(addr, "Fake Schedule 1-1");
    let service_at = guide.find("\"services\":[").expect("services array");
    let events_at = guide.find("\"events\":[").expect("events array");
    let freq_hz = json_number_after(&guide, "freq_hz", service_at).expect("freq_hz");
    let service_id = json_number_after(&guide, "service_id", service_at).expect("service_id");
    let event_id = json_number_after(&guide, "event_id", events_at).expect("event_id");
    let start = json_number_after(&guide, "start", events_at).expect("start");

    let reservation = format!(
        "{{\"band\":\"isdb-t\",\"freq_hz\":{freq_hz},\"service_id\":{service_id},\
         \"event_id\":{event_id},\"start\":{start}}}"
    );
    let created = post_json(addr, "/api/recordings", &reservation);
    assert_eq!(created.status, 201, "reserve: {}", created.body);
    let id = json_string_after(&created.body, "id", 0).expect("recording id");

    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|duration| duration.as_secs())
        .unwrap_or(0);
    if start + 1 > now {
        thread::sleep(Duration::from_secs(start + 1 - now));
    }
    let deadline = Instant::now() + Duration::from_secs(45);
    let mut state = String::new();
    let mut body = String::new();
    loop {
        let list = get(addr, "/api/recordings");
        assert_eq!(list.status, 200);
        body = list.body;
        state = json_string_after(&body, "state", 0).unwrap_or_default();
        if matches!(
            state.as_str(),
            "ready" | "conversion_failed" | "interrupted" | "disk_full"
        ) {
            break;
        }
        if Instant::now() >= deadline {
            panic!("recording did not finish within 45 s; state={state} body={body}");
        }
        thread::sleep(Duration::from_millis(500));
    }
    assert_eq!(state, "ready", "recording state: {body}");

    let play_url = json_string_after(&body, "play_url", 0).expect("play_url");
    let played = get(addr, &play_url);
    assert_eq!(played.status, 200, "play {play_url}: {}", played.body);
    assert!(!played.body.is_empty(), "the converted MP4 is empty");
    assert!(
        converted.exists(),
        "the recording conversion ran --record-cmd"
    );
    assert!(
        !hls_stamp.exists(),
        "the recording path must not invoke the HLS encoder (marker {})",
        hls_stamp.display()
    );
    let status = get(addr, "/api/status").body;
    assert!(status.contains(r#""hls":"off""#), "{status}");
    println!("hls off: recording {id} ready, converter marker present, no HLS child");

    let deleted = delete(addr, &format!("/api/recordings?id={id}"));
    assert_eq!(deleted.status, 200, "delete: {}", deleted.body);
    stream_stop.store(true, std::sync::atomic::Ordering::Relaxed);
    let stopped = post(addr, "/api/stream?action=stop");
    assert_eq!(stopped.status, 200);
    let _ = stream_handle.join();
    let _ = fs::remove_dir_all(&dir);
}

/// [EPG] Gate: both new routes answer honestly with no scan/guide data, and
/// refuse malformed or unknown requests instead of inventing state.
#[test]
fn guide_and_recordings_start_empty() {
    let server = Server::start(&[]);
    let addr = server.addr;

    let guide = get(addr, "/api/guide");
    assert_eq!(guide.status, 200, "{}", guide.body);
    assert!(guide.body.contains("\"services\":[]"), "{}", guide.body);
    assert!(guide.body.contains("\"updated_at\":0"), "{}", guide.body);

    let list = get(addr, "/api/recordings");
    assert_eq!(list.status, 200, "{}", list.body);
    assert!(list.body.contains("\"recordings\":[]"), "{}", list.body);
    assert!(
        list.body.contains("\"floor_bytes\":10737418240"),
        "{}",
        list.body
    );

    let missing = delete(addr, "/api/recordings?id=nope");
    assert_eq!(missing.status, 404, "{}", missing.body);

    let bad = post_json(addr, "/api/recordings", "{\"band\":\"isdb-t\"}");
    assert_eq!(bad.status, 400, "{}", bad.body);

    let unknown = post_json(
        addr,
        "/api/recordings",
        "{\"band\":\"isdb-t\",\"freq_hz\":473142000,\"service_id\":1024,\"event_id\":1}",
    );
    assert_eq!(unknown.status, 404, "{}", unknown.body);

    let bad_window = get(addr, "/api/guide?from=10&to=5");
    assert_eq!(bad_window.status, 400, "{}", bad_window.body);
    assert_eq!(bad_window.code(), "bad_window");
}

/// [RECLOCK] One seeded guide event, in the store's own schema.
fn seeded_event(
    band: &str,
    freq_hz: u64,
    service_id: u64,
    event_id: u64,
    start: u64,
    duration: u64,
    title: &str,
) -> String {
    format!(
        "{{\"band\":\"{band}\",\"freq_hz\":{freq_hz},\"service_id\":{service_id},\
         \"event_id\":{event_id},\"start\":{start},\"duration\":{duration},\
         \"end\":{},\"title\":{},\"desc\":\"seed\",\"desc_long\":\"seed long\",\
         \"genre\":null}}",
        start + duration,
        serde_quote(title)
    )
}

fn serde_quote(text: &str) -> String {
    format!("\"{}\"", text.replace('\\', "\\\\").replace('"', "\\\""))
}

fn seeded_guide(events: &[String]) -> String {
    format!(
        "{{\"version\":1,\"updated_at\":1,\"coverage\":[],\"events\":[{}]}}",
        events.join(",")
    )
}

/// [GUIDE-SI-KEY] A minimal locked scan store that carries one service's SDT
/// home identity, so the guide load can re-key a legacy store.
fn seeded_scan_with_home(
    freq_hz: u64,
    service_id: u16,
    onid: u16,
    tsid: u16,
    name: &str,
) -> String {
    format!(
        "{{\"version\":1,\"targets\":{{\"terrestrial\":{{\"target\":\"terrestrial\",\
         \"scanned_at\":1,\"listings_refreshed_at\":null,\"results\":[{{\
         \"plan\":\"terrestrial\",\"band\":\"isdb-t\",\"label\":\"ch13\",\
         \"channel\":13,\"freq_hz\":{freq_hz},\"lock\":\"locked\",\"agc\":3,\
         \"acquire_ms\":10,\"tsid\":{tsid},\"services\":[{{\"service_id\":{service_id},\
         \"service_name\":{name},\"home_tsid\":{tsid},\"original_network_id\":{onid}}}]}}]}}}}}}",
        name = serde_quote(name)
    )
}

/// [GUIDE-SI-KEY] A one-entry recordings index holding a reservation placed
/// before the guide migration (or before an expiry pass).
fn seeded_reservation(
    now: u64,
    freq_hz: u64,
    service_id: u16,
    event_id: u16,
    start: u64,
    end: u64,
    title: &str,
) -> String {
    format!(
        "{{\"version\":1,\"updated_at\":{now},\"recordings\":[{{\
         \"id\":\"{start}-{service_id:04x}-{event_id:04x}\",\"band\":\"isdb-t\",\
         \"freq_hz\":{freq_hz},\"service_id\":{service_id},\"event_id\":{event_id},\
         \"title\":{},\"service_name\":\"Seeded\",\"start\":{start},\"end\":{end},\
         \"state\":\"reserved\",\"reason\":null,\"created_at\":{now},\
         \"late\":false,\"cm_policy\":\"cut\"}}]}}",
        serde_quote(title)
    )
}

fn executable_script(path: &PathBuf, body: &str) {
    use std::os::unix::fs::PermissionsExt;
    fs::write(path, body).expect("write the test script");
    let mut permissions = fs::metadata(path).expect("script metadata").permissions();
    permissions.set_mode(0o755);
    fs::set_permissions(path, permissions).expect("make the test script executable");
}

/// [RECLOCK] A viewer that counts every byte its single response receives.
fn attach_counting_stream(
    addr: SocketAddr,
) -> (
    std::sync::Arc<std::sync::atomic::AtomicBool>,
    std::sync::Arc<std::sync::atomic::AtomicU64>,
    thread::JoinHandle<()>,
) {
    use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
    use std::sync::Arc;
    let stop = Arc::new(AtomicBool::new(false));
    let bytes = Arc::new(AtomicU64::new(0));
    let flag = Arc::clone(&stop);
    let counter = Arc::clone(&bytes);
    let handle = thread::spawn(move || {
        let mut stream = TcpStream::connect(addr).expect("connect the counting viewer");
        stream
            .write_all(b"GET /stream.ts HTTP/1.1\r\nHost: xit-server\r\nConnection: close\r\n\r\n")
            .expect("request the stream");
        let mut buffer = [0u8; 32 * 1024];
        loop {
            if flag.load(Ordering::Relaxed) {
                break;
            }
            match stream.read(&mut buffer) {
                Ok(0) => break,
                Ok(read) => {
                    counter.fetch_add(read as u64, Ordering::Relaxed);
                }
                Err(_) => break,
            }
        }
    });
    (stop, bytes, handle)
}

fn ts_file_bytes(body: &str) -> u64 {
    let path = json_string_after(body, "ts_path", 0).unwrap_or_default();
    fs::metadata(path)
        .map(|metadata| metadata.len())
        .unwrap_or(0)
}

fn wait_for_recording_state(addr: SocketAddr, wanted: &[&str], secs: u64) -> String {
    let deadline = Instant::now() + Duration::from_secs(secs);
    loop {
        let list = get(addr, "/api/recordings");
        assert_eq!(list.status, 200);
        let state = json_string_after(&list.body, "state", 0).unwrap_or_default();
        if wanted.contains(&state.as_str()) {
            return list.body;
        }
        if Instant::now() >= deadline {
            panic!(
                "recording never reached {wanted:?}; last body: {}",
                list.body
            );
        }
        thread::sleep(Duration::from_millis(250));
    }
}

/// [RECLOCK] (a) a reservation fires while a viewer streams another mux: the
/// tuner retunes, the viewer's response survives, and the recording runs;
/// (b) tune/scan/refresh are refused with `recording_in_progress`; (c) a viewer
/// stop detaches viewing without touching the recording.
#[test]
fn recording_owning_the_tuner_retunes_and_refuses_tuner_requests() {
    let now = crate_now();
    let event_start = now + 4;
    let guide = seeded_guide(&[seeded_event(
        "isdb-t",
        527_142_000,
        0x0500,
        7,
        event_start,
        8,
        "Network Seven",
    )]);
    let dir = env::temp_dir().join(format!("xit-reclock-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).expect("test dir");
    let fixture = dir.join("fixture.mp4");
    let mut bytes = vec![0u8; 70_000];
    bytes[4..8].copy_from_slice(b"ftyp");
    bytes[64..68].copy_from_slice(b"moov");
    fs::write(&fixture, &bytes).expect("write the MP4 fixture");
    let converter = dir.join("conv.sh");
    executable_script(
        &converter,
        &format!(
            "#!/bin/sh\nfor a in \"$@\"; do out=\"$a\"; done\ncp '{}' \"$out\"\n",
            fixture.display()
        ),
    );
    let cmdet = dir.join("cmdet.sh");
    executable_script(
        &cmdet,
        "#!/bin/sh\nprintf '{\"duration\":8.0,\"ranges\":[]}\\n'\n",
    );
    let converter_text = converter.to_string_lossy().into_owned();
    let cmdet_text = cmdet.to_string_lossy().into_owned();
    /* One refreshable row: without stored work a refresh is an honest no-op
     * (200), and the brief only refuses a refresh that would retune. */
    let scan_path = unique_store(&format!("reclock-scan-{}", std::process::id()));
    fs::write(
        &scan_path,
        r#"{"version":1,"targets":{"terrestrial":{"target":"terrestrial","scanned_at":1,"listings_refreshed_at":null,"results":[{"plan":"terrestrial","band":"isdb-t","label":"ch13","channel":13,"freq_hz":473142000,"lock":"locked","agc":3,"acquire_ms":10,"services":[]}]}}}"#,
    )
    .expect("seed the scan store");
    let scan_text = scan_path.to_string_lossy().into_owned();

    let server = Server::start_with_guide(
        &[
            "--fake-psi",
            "--fake-buffers",
            "0",
            "--fake-bps",
            "8000000",
            "--record-cmd",
            &converter_text,
            "--cmdet-cmd",
            &cmdet_text,
            "--scan-store",
            &scan_text,
        ],
        Some(guide),
    );
    let addr = server.addr;

    assert_eq!(
        post(addr, "/api/tune?band=isdb-t&freq_hz=473142000").status,
        200
    );
    assert_eq!(post(addr, "/api/stream?action=start").status, 200);
    let (viewer_stop, viewer_bytes, viewer_handle) = attach_counting_stream(addr);
    thread::sleep(Duration::from_millis(800));
    let before_fire = viewer_bytes.load(std::sync::atomic::Ordering::Relaxed);
    assert!(before_fire > 0, "the viewer receives the initial mux");

    let reservation = format!(
        "{{\"band\":\"isdb-t\",\"freq_hz\":527142000,\"service_id\":1280,\
         \"event_id\":7,\"start\":{event_start}}}"
    );
    let created = post_json(addr, "/api/recordings", &reservation);
    assert_eq!(created.status, 201, "reserve: {}", created.body);
    let id = json_string_after(&created.body, "id", 0).expect("recording id");

    let body = wait_for_recording_state(addr, &["recording"], 20);
    assert!(body.contains(&id));

    /* The tuner really moved and the old response is still flowing. */
    let status = get(addr, "/api/status");
    assert_eq!(number_field(&status.body, "freq_hz"), 527_142_000);
    assert!(
        status.body.contains("\"recording_lock\":{"),
        "{}",
        status.body
    );
    thread::sleep(Duration::from_millis(1200));
    let after_fire = viewer_bytes.load(std::sync::atomic::Ordering::Relaxed);
    assert!(
        after_fire > before_fire,
        "the viewer connection continued across the retune: {before_fire} -> {after_fire}"
    );

    /* (b) every tuner-stealing request names the recording and its end. */
    for (path, label) in [
        ("/api/tune?band=isdb-t&freq_hz=473142000", "tune"),
        ("/api/scan?target=terrestrial", "scan"),
        ("/api/refresh?target=terrestrial", "refresh"),
    ] {
        let refused = post(addr, path);
        assert_eq!(refused.status, 409, "{label}: {}", refused.body);
        assert!(
            refused.body.contains("\"error\":\"recording_in_progress\""),
            "{}",
            refused.body
        );
        assert!(
            refused.body.contains(&format!("\"recording_id\":\"{id}\"")),
            "{}",
            refused.body
        );
        assert!(
            refused.body.contains("\"recording_end\":"),
            "{}",
            refused.body
        );
        assert!(
            refused.body.contains("録画中はチャンネル変更できません"),
            "{}",
            refused.body
        );
    }

    /* The recording is still live and growing after the refusals. The index
     * publishes ts_bytes when the writer finishes, so growth is measured on
     * the live file the entry names. */
    let during = wait_for_recording_state(addr, &["recording"], 5);
    let during_bytes = ts_file_bytes(&during);
    thread::sleep(Duration::from_millis(1200));
    let later = wait_for_recording_state(addr, &["recording"], 5);
    let later_bytes = ts_file_bytes(&later);
    assert!(
        later_bytes > during_bytes,
        "{during_bytes} -> {later_bytes}"
    );

    /* (c) a viewer stop detaches viewing only. */
    let stopped = post(addr, "/api/stream?action=stop");
    assert_eq!(stopped.status, 200, "{}", stopped.body);
    assert_eq!(stopped.body, "{\"running\":false}");
    let after_stop = wait_for_recording_state(addr, &["recording"], 5);
    assert!(after_stop.contains(&id));

    let terminal =
        wait_for_recording_state(addr, &["ready", "conversion_failed", "interrupted"], 30);
    let state = json_string_after(&terminal, "state", 0).unwrap_or_default();
    assert_ne!(
        state, "interrupted",
        "viewer stop must not end the recording: {terminal}"
    );
    assert!(terminal.contains(&id));

    let log = server.log_contents();
    assert!(log.contains("retuned the tuner from the live mux"), "{log}");
    assert!(log.contains("viewing detached"), "{log}");

    viewer_stop.store(true, std::sync::atomic::Ordering::Relaxed);
    let _ = viewer_handle.join();
}

/// [RECLOCK] (d) a reservation on the mux already being watched is a fan-out:
/// no retune, same frequency, and the tuner is still locked for tune.
#[test]
fn a_same_mux_reservation_fans_out_without_a_retune() {
    let now = crate_now();
    let event_start = now + 3;
    let guide = seeded_guide(&[seeded_event(
        "isdb-t",
        473_142_000,
        0x0400,
        9,
        event_start,
        6,
        "Same Mux Nine",
    )]);
    let dir = env::temp_dir().join(format!("xit-reclock-same-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).expect("test dir");
    let fixture = dir.join("fixture.mp4");
    let mut bytes = vec![0u8; 70_000];
    bytes[4..8].copy_from_slice(b"ftyp");
    bytes[64..68].copy_from_slice(b"moov");
    fs::write(&fixture, &bytes).expect("write the MP4 fixture");
    let converter = dir.join("conv.sh");
    executable_script(
        &converter,
        &format!(
            "#!/bin/sh\nfor a in \"$@\"; do out=\"$a\"; done\ncp '{}' \"$out\"\n",
            fixture.display()
        ),
    );
    let cmdet = dir.join("cmdet.sh");
    executable_script(
        &cmdet,
        "#!/bin/sh\nprintf '{\"duration\":6.0,\"ranges\":[]}\\n'\n",
    );
    let converter_text = converter.to_string_lossy().into_owned();
    let cmdet_text = cmdet.to_string_lossy().into_owned();
    let server = Server::start_with_guide(
        &[
            "--fake-psi",
            "--fake-buffers",
            "0",
            "--fake-bps",
            "8000000",
            "--record-cmd",
            &converter_text,
            "--cmdet-cmd",
            &cmdet_text,
        ],
        Some(guide),
    );
    let addr = server.addr;
    assert_eq!(
        post(addr, "/api/tune?band=isdb-t&freq_hz=473142000").status,
        200
    );
    assert_eq!(post(addr, "/api/stream?action=start").status, 200);
    let (stop, _bytes, handle) = attach_counting_stream(addr);
    thread::sleep(Duration::from_millis(500));
    let reservation = format!(
        "{{\"band\":\"isdb-t\",\"freq_hz\":473142000,\"service_id\":1024,\
         \"event_id\":9,\"start\":{event_start}}}"
    );
    let created = post_json(addr, "/api/recordings", &reservation);
    assert_eq!(created.status, 201, "{}", created.body);
    let _body = wait_for_recording_state(addr, &["recording"], 20);
    assert_eq!(
        number_field(&get(addr, "/api/status").body, "freq_hz"),
        473_142_000
    );
    let refused = post(addr, "/api/tune?band=isdb-t&freq_hz=527142000");
    assert_eq!(refused.status, 409, "{}", refused.body);
    let log = server.log_contents();
    assert!(
        log.contains("live=true"),
        "the recorder fan-out flag: {log}"
    );
    assert!(
        !log.contains("retuned the tuner from the live mux"),
        "{log}"
    );
    stop.store(true, std::sync::atomic::Ordering::Relaxed);
    let _ = handle.join();
    let _ = wait_for_recording_state(addr, &["ready", "conversion_failed", "interrupted"], 30);
}

fn crate_now() -> u64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|duration| duration.as_secs())
        .unwrap_or(0)
}

/// [CMCUT] A synthetic TS is not decodable, so the E2E uses the external
/// detector seam for the decision and a conversion stub that records the trim
/// arguments it was given. The built-in detector's signal math is unit-tested
/// in `cmdet.rs` against CMDET1's labelled features.
struct CmCutStubs {
    converter: String,
    detector: String,
    log: PathBuf,
    detector_ran: PathBuf,
}

fn cm_cut_stubs(dir: &PathBuf, ranges_json: &str) -> CmCutStubs {
    let _ = fs::remove_dir_all(dir);
    fs::create_dir_all(dir).expect("CM stub dir");
    let fixture = dir.join("fixture.mp4");
    let mut bytes = vec![0u8; 70_000];
    bytes[4..8].copy_from_slice(b"ftyp");
    bytes[64..68].copy_from_slice(b"moov");
    fs::write(&fixture, &bytes).expect("write the MP4 fixture");
    let log = dir.join("args.log");
    let converter = dir.join("conv.sh");
    executable_script(
        &converter,
        &format!(
            r#"#!/bin/sh
out=""
filter=""
prev=""
for a in "$@"; do
  if [ "$prev" = "-filter_complex" ]; then filter="$a"; fi
  prev="$a"; out="$a"
done
printf '%s\n' "$*" >> '{log}'
dur=6.000
if [ -n "$filter" ]; then
  dur=$(printf '%s' "$filter" | tr ';' '\n' | sed -n 's/.*\[0:v\]trim=start=\([0-9.]*\):end=\([0-9.]*\).*/\1 \2/p' | awk '{{s+=$2-$1}} END{{printf "%.3f", s}}')
  [ -n "$dur" ] || dur=6.000
fi
cp '{fixture}' "$out"
printf '%s\n' "$dur" > "$out.duration"
"#,
            log = log.display(),
            fixture = fixture.display()
        ),
    );
    let ffprobe = dir.join("ffprobe");
    executable_script(
        &ffprobe,
        r#"#!/bin/sh
path=""
for a in "$@"; do path="$a"; done
case "$path" in
  *.ts) printf '{"format":{"duration":"6.000"}}\n' ;;
  *) d=$(cat "$path.duration" 2>/dev/null || echo 6.000)
     printf '{"format":{"duration":"%s"},"streams":[{"codec_type":"video"}]}\n' "$d" ;;
esac
"#,
    );
    let detector = dir.join("cmdet.sh");
    if ranges_json.starts_with('!') {
        executable_script(&detector, "#!/bin/sh\necho detector exploded >&2\nexit 1\n");
    } else {
        executable_script(
            &detector,
            &format!(
                "#!/bin/sh\ntouch '{}'\ncat <<'EOF'\n{ranges_json}\nEOF\n",
                dir.join("detector-ran").display()
            ),
        );
    }
    CmCutStubs {
        converter: converter.to_string_lossy().into_owned(),
        detector: detector.to_string_lossy().into_owned(),
        log,
        detector_ran: dir.join("detector-ran"),
    }
}

fn run_one_cm_cut(
    ranges_json: &str,
    name: &str,
    policy: Option<&str>,
) -> (String, String, PathBuf, PathBuf, PathBuf) {
    let now = crate_now();
    let event_start = now + 2;
    let guide = seeded_guide(&[seeded_event(
        "isdb-t",
        473_142_000,
        0x0400,
        11,
        event_start,
        6,
        "Cut Me Eleven",
    )]);
    let dir = env::temp_dir().join(format!("xit-cmcut-{}-{name}", std::process::id()));
    let stubs = cm_cut_stubs(&dir, ranges_json);
    let server = Server::start_with_guide(
        &[
            "--fake-psi",
            "--fake-buffers",
            "0",
            "--fake-bps",
            "8000000",
            "--record-cmd",
            &stubs.converter,
            "--cmdet-cmd",
            &stubs.detector,
        ],
        Some(guide),
    );
    let addr = server.addr;
    let policy_field = policy
        .map(|policy| format!(",\"cm_policy\":\"{policy}\""))
        .unwrap_or_default();
    let reservation = format!(
        "{{\"band\":\"isdb-t\",\"freq_hz\":473142000,\"service_id\":1024,\
         \"event_id\":11,\"start\":{event_start}{policy_field}}}"
    );
    let created = post_json(addr, "/api/recordings", &reservation);
    assert_eq!(created.status, 201, "{}", created.body);
    let body = wait_for_recording_state(addr, &["ready", "conversion_failed", "interrupted"], 40);
    let args = fs::read_to_string(&stubs.log).unwrap_or_default();
    let mp4 = server
        .recordings_dir
        .join(json_string_after(&body, "id", 0).expect("recording id") + ".mp4");
    (body, args, mp4, stubs.log, stubs.detector_ran)
}

/// [CMCUT] A known CM segment is removed from the saved MP4: the conversion is
/// asked for the two programme segments only, the index carries the range, and
/// the TS is deleted only after the duration check.
#[test]
fn cm_cut_removes_the_detected_segment_and_records_the_range() {
    let (body, args, mp4, _log, _ran) =
        run_one_cm_cut("{\"duration\":6.0,\"ranges\":[[2.0,4.0]]}", "applied", None);
    assert!(body.contains("\"state\":\"ready\""), "{body}");
    assert!(body.contains("\"cm_ranges\":[[2,4]]"), "{body}");
    assert!(body.contains("\"cm_cut\":\"applied\""), "{body}");
    let ts_path = json_string_after(&body, "ts_path", 0).unwrap_or_default();
    assert!(
        !Path::new(&ts_path).exists(),
        "the TS is deleted only after verify: {ts_path}"
    );
    assert!(
        args.contains("trim=start=0.000:end=2.000"),
        "the first programme segment: {args}"
    );
    assert!(
        args.contains("trim=start=4.000:end=6.000"),
        "the second programme segment: {args}"
    );
    assert!(
        !args.contains("trim=start=2.000:end=4.000"),
        "the CM is not encoded: {args}"
    );
    let duration: f64 = fs::read_to_string(mp4.with_extension("mp4.duration"))
        .unwrap_or_default()
        .trim()
        .parse()
        .unwrap_or(0.0);
    assert!(
        (duration - 4.0).abs() < 0.001,
        "the cut MP4 is 4 s, not {duration}"
    );
}

/// [CMCUT] Detection that finds nothing sane falls back to today's full
/// conversion and says so in the index.
#[test]
fn cm_cut_with_no_ranges_falls_back_to_the_full_conversion() {
    let (body, args, mp4, _log, _ran) =
        run_one_cm_cut("{\"duration\":6.0,\"ranges\":[]}", "skipped", None);
    assert!(body.contains("\"state\":\"ready\""), "{body}");
    assert!(body.contains("\"cm_ranges\":[]"), "{body}");
    assert!(body.contains("\"cm_cut\":\"skipped\""), "{body}");
    assert!(
        body.contains("\"cm_cut_reason\":\"no_cm_ranges\""),
        "{body}"
    );
    assert!(
        !args.contains("trim=start="),
        "the full conversion has no trim: {args}"
    );
    let duration: f64 = fs::read_to_string(mp4.with_extension("mp4.duration"))
        .unwrap_or_default()
        .trim()
        .parse()
        .unwrap_or(0.0);
    assert!(
        (duration - 6.0).abs() < 0.001,
        "the full MP4 is 6 s, not {duration}"
    );
}

/// [CMCUT] A detector that fails is the other safe path: the TS is kept until
/// a normal full conversion verifies, and the index records why the cut did
/// not happen.
#[test]
fn cm_cut_with_a_broken_detector_falls_back_to_the_full_conversion() {
    let (body, args, mp4, _log, _ran) = run_one_cm_cut("!fail", "broken", None);
    assert!(body.contains("\"state\":\"ready\""), "{body}");
    assert!(body.contains("\"cm_ranges\":[]"), "{body}");
    assert!(body.contains("\"cm_cut\":\"skipped\""), "{body}");
    assert!(
        body.contains("CM detection failed"),
        "the reason survives in the index: {body}"
    );
    assert!(
        !args.contains("trim=start="),
        "the full conversion has no trim: {args}"
    );
    let duration: f64 = fs::read_to_string(mp4.with_extension("mp4.duration"))
        .unwrap_or_default()
        .trim()
        .parse()
        .unwrap_or(0.0);
    assert!(
        (duration - 6.0).abs() < 0.001,
        "the full MP4 is 6 s, not {duration}"
    );
}

/// [CMINC] `keep` is a per-recording choice: no analysis runs (the detector's
/// marker stays absent), conversion keeps the whole programme, and the index
/// records `cm_cut:"kept"` rather than a skipped cut.
#[test]
fn a_keep_recording_is_not_analyzed_and_keeps_the_whole_programme() {
    let (body, args, mp4, _log, detector_ran) = run_one_cm_cut(
        "{\"duration\":6.0,\"ranges\":[[2.0,4.0]]}",
        "keep",
        Some("keep"),
    );
    assert!(body.contains("\"state\":\"ready\""), "{body}");
    assert!(body.contains("\"cm_policy\":\"keep\""), "{body}");
    assert!(body.contains("\"cm_cut\":\"kept\""), "{body}");
    assert!(body.contains("\"cm_analysis\":null"), "{body}");
    assert!(
        !detector_ran.exists(),
        "a keep recording must not run the detector: {}",
        detector_ran.display()
    );
    assert!(
        !args.contains("trim=start="),
        "the keep conversion has no trim: {args}"
    );
    let duration: f64 = fs::read_to_string(mp4.with_extension("mp4.duration"))
        .unwrap_or_default()
        .trim()
        .parse()
        .unwrap_or(0.0);
    assert!(
        (duration - 6.0).abs() < 0.001,
        "the keep MP4 is the full 6 s, not {duration}"
    );
}

/// [CMINC] The API carries the policy in both directions: a posted `keep` is
/// echoed and listed, an omitted field means today's `cut`, and a value other
/// than cut/keep is refused instead of silently defaulting.
#[test]
fn recordings_api_round_trips_cm_policy() {
    let now = crate_now();
    let guide = seeded_guide(&[
        seeded_event("isdb-t", 473_142_000, 0x0400, 21, now + 600, 120, "Keep Me"),
        seeded_event(
            "isdb-t",
            473_142_000,
            0x0400,
            22,
            now + 800,
            120,
            "Default Me",
        ),
        seeded_event("isdb-t", 473_142_000, 0x0400, 23, now + 1000, 120, "Bad Me"),
    ]);
    let server = Server::start_with_guide(&[], Some(guide));
    let addr = server.addr;

    let keep = post_json(
        addr,
        "/api/recordings",
        &format!(
            "{{\"band\":\"isdb-t\",\"freq_hz\":473142000,\"service_id\":1024,\
             \"event_id\":21,\"start\":{},\"cm_policy\":\"keep\"}}",
            now + 600
        ),
    );
    assert_eq!(keep.status, 201, "{}", keep.body);
    assert!(
        keep.body.contains("\"cm_policy\":\"keep\""),
        "{}",
        keep.body
    );

    let defaulted = post_json(
        addr,
        "/api/recordings",
        &format!(
            "{{\"band\":\"isdb-t\",\"freq_hz\":473142000,\"service_id\":1024,\
             \"event_id\":22,\"start\":{}}}",
            now + 800
        ),
    );
    assert_eq!(defaulted.status, 201, "{}", defaulted.body);
    assert!(
        defaulted.body.contains("\"cm_policy\":\"cut\""),
        "{}",
        defaulted.body
    );

    let refused = post_json(
        addr,
        "/api/recordings",
        &format!(
            "{{\"band\":\"isdb-t\",\"freq_hz\":473142000,\"service_id\":1024,\
             \"event_id\":23,\"start\":{},\"cm_policy\":\"sometimes\"}}",
            now + 1000
        ),
    );
    assert_eq!(refused.status, 400, "{}", refused.body);
    assert!(refused.body.contains("bad_cm_policy"), "{}", refused.body);

    let list = get(addr, "/api/recordings");
    assert!(
        list.body.contains("\"cm_policy\":\"keep\""),
        "{}",
        list.body
    );
    assert!(list.body.contains("\"cm_policy\":\"cut\""), "{}", list.body);
    let first = json_string_after(&list.body, "id", 0).expect("first id");
    let second = json_string_after(&list.body, "id", 1).expect("second id");
    let _ = delete(addr, &format!("/api/recordings?id={first}"));
    let _ = delete(addr, &format!("/api/recordings?id={second}"));
}

/// [GUIDE-SI-KEY] A reservation placed before the guide migration still fires
/// its lookup after it: the legacy event is re-keyed at boot, and POSTing the
/// same reservation again must reach the guide lookup (409 already_reserved),
/// not 404 unknown_event. The stored entry itself survives untouched.
#[test]
fn a_preexisting_reservation_survives_the_guide_migration() {
    let now = crate_now();
    let start = now + 600;
    let end = start + 600;
    let title = "Placed before the migration";
    let guide = seeded_guide(&[seeded_event(
        "isdb-t",
        473_142_000,
        1024,
        7,
        start,
        600,
        title,
    )]);
    let scan = seeded_scan_with_home(473_142_000, 1024, 4, 32740, "Seeded One");
    let scan_path = unique_store(&format!("sikey-scan-{}", std::process::id()));
    fs::write(&scan_path, &scan).expect("seed the scan store");
    let scan_text = scan_path.to_string_lossy().into_owned();
    let index = seeded_reservation(now, 473_142_000, 1024, 7, start, end, title);
    let server =
        Server::start_with_recording_index(&["--scan-store", &scan_text], Some(guide), index);
    let addr = server.addr;

    let listed = get(addr, "/api/recordings");
    assert_eq!(listed.status, 200, "list: {}", listed.body);
    assert!(
        listed.body.contains("\"state\":\"reserved\""),
        "{}",
        listed.body
    );
    assert!(listed.body.contains(title));

    let again = post_json(
        addr,
        "/api/recordings",
        &format!(
            "{{\"band\":\"isdb-t\",\"freq_hz\":473142000,\"service_id\":1024,\
             \"event_id\":7,\"start\":{start}}}"
        ),
    );
    assert_eq!(
        again.status, 409,
        "the pre-migration reservation's guide lookup must still fire: {}",
        again.body
    );
    assert!(again.body.contains("already_reserved"), "{}", again.body);

    let guide_body = get(addr, &format!("/api/guide?from={now}&to={}", now + 86_400));
    assert_eq!(guide_body.status, 200);
    assert!(
        guide_body.body.contains(title),
        "the migrated event is still in the guide: {}",
        guide_body.body
    );
}

/// [GUIDE-TTL] An expired service leaves the guide with its events, but the
/// reservation document is not deleted: the entry is still listed (and is
/// resolved by the scheduler, which owns its window), just as before.
#[test]
fn an_expired_service_does_not_delete_its_reservation() {
    let now = crate_now();
    let start = now + 600;
    let end = start + 600;
    let title = "Expired service programme";
    let guide = format!(
        "{{\"version\":1,\"updated_at\":1,\"coverage\":[{{\"band\":\"isdb-t\",\
         \"freq_hz\":473142000,\"onid\":4,\"tsid\":32740,\"service_id\":1024,\
         \"updated_at\":1,\"last_seen\":{old}}}],\"events\":[{}]}}",
        seeded_event("isdb-t", 473_142_000, 1024, 7, start, 600, title),
        old = now - 15 * 86_400
    );
    let scan = seeded_scan_with_home(473_142_000, 1024, 4, 32740, "Seeded One");
    let scan_path = unique_store(&format!("sikey-expiry-scan-{}", std::process::id()));
    fs::write(&scan_path, &scan).expect("seed the scan store");
    let scan_text = scan_path.to_string_lossy().into_owned();
    let index = seeded_reservation(now, 473_142_000, 1024, 7, start, end, title);
    let server =
        Server::start_with_recording_index(&["--scan-store", &scan_text], Some(guide), index);
    let addr = server.addr;

    let listed = get(addr, "/api/recordings");
    assert_eq!(listed.status, 200, "list: {}", listed.body);
    assert!(listed.body.contains(title), "{}", listed.body);
    assert!(
        listed.body.contains("\"state\":\"reserved\""),
        "the reservation must not be deleted or missed: {}",
        listed.body
    );

    let guide_body = get(addr, &format!("/api/guide?from={now}&to={}", now + 86_400));
    assert_eq!(guide_body.status, 200);
    assert!(
        !guide_body.body.contains(title),
        "the expired service's events are gone: {}",
        guide_body.body
    );
}

/// [CMINC] The conversion stage consumes ranges that incremental analysis
/// already finalized: it must not call the batch detector again. The entry is
/// handed to a fresh server in state `recorded` with `cm_ranges` present and
/// `cm_analysis:"done"`; the detector stub leaves a marker if invoked.
#[test]
fn finalized_incremental_ranges_convert_without_batch_detection() {
    let now = crate_now();
    let dir = env::temp_dir().join(format!("xit-cminc-finalized-{}", std::process::id()));
    let stubs = cm_cut_stubs(&dir, "{\"duration\":6.0,\"ranges\":[[2.0,4.0]]}");
    let ts = dir.join("finalized.ts");
    fs::write(&ts, vec![0u8; 4096]).expect("the recorded TS fixture");
    let id = format!("{}-0400-0031", now - 100);
    let index = format!(
        "{{\"version\":1,\"updated_at\":{now},\"recordings\":[{{\
         \"id\":\"{id}\",\"band\":\"isdb-t\",\"freq_hz\":473142000,\
         \"service_id\":1024,\"event_id\":49,\"title\":\"Finalized\",\
         \"service_name\":\"S\",\"start\":{start},\"end\":{end},\"state\":\"recorded\",\
         \"reason\":null,\"ts_path\":\"{ts}\",\"mp4_path\":null,\"ts_bytes\":4096,\
         \"mp4_bytes\":0,\"created_at\":{now},\"started_at\":{start},\"finished_at\":{now},\
         \"late\":false,\"filter\":\"service\",\"source\":\"capture\",\"verify\":null,\
         \"cm_ranges\":[[2,4]],\"cm_cut\":null,\"cm_cut_reason\":null,\
         \"cm_policy\":\"cut\",\"cm_analysis\":\"done\",\"cm_analysis_reason\":null}}]}}",
        start = now - 100,
        end = now - 10,
        ts = ts.display()
    );
    let server = Server::start_with_recording_index(
        &[
            "--fake-psi",
            "--fake-buffers",
            "0",
            "--record-cmd",
            &stubs.converter,
            "--cmdet-cmd",
            &stubs.detector,
        ],
        Some(seeded_guide(&[])),
        index,
    );
    let addr = server.addr;
    let body = wait_for_recording_state(addr, &["ready", "conversion_failed"], 30);
    assert!(body.contains("\"state\":\"ready\""), "{body}");
    assert!(body.contains("\"cm_ranges\":[[2,4]]"), "{body}");
    assert!(body.contains("\"cm_cut\":\"applied\""), "{body}");
    assert!(body.contains("\"cm_analysis\":\"done\""), "{body}");
    assert!(
        !stubs.detector_ran.exists(),
        "conversion must not re-run batch detection: {}",
        stubs.detector_ran.display()
    );
    let args = fs::read_to_string(&stubs.log).unwrap_or_default();
    assert!(args.contains("trim=start=0.000:end=2.000"), "{args}");
    assert!(args.contains("trim=start=4.000:end=6.000"), "{args}");
    assert!(!Path::new(&ts).exists(), "the verified MP4 lets the TS go");
}

/// [PIPORT] Phase-2 sink switch: with `--record-sink tcp://...` the live TS
/// leaves the box over TCP and no `recordings/<id>.ts` is created locally. The
/// Pi-side index still records the bytes and the X390 locator; conversion is
/// deliberately not started (the X390 owns it once the file lands there).
#[test]
fn tcp_sink_hands_the_ts_to_the_receiver_without_a_local_file() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind the fake receiver");
    let receiver_port = listener.local_addr().expect("receiver addr").port();
    let (sender, received) = std::sync::mpsc::channel();
    let peer = thread::spawn(move || {
        if let Ok((mut stream, _)) = listener.accept() {
            let mut bytes = Vec::new();
            let _ = stream.read_to_end(&mut bytes);
            let _ = sender.send(bytes);
        }
    });

    let marker = env::temp_dir().join(format!("xit-tcp-sink-conv-{}", std::process::id()));
    let _ = fs::remove_file(&marker);
    let converter = env::temp_dir().join(format!("xit-tcp-sink-{}.sh", std::process::id()));
    executable_script(
        &converter,
        &format!("#!/bin/sh\ntouch '{}'\nexit 1\n", marker.display()),
    );
    let converter_arg = converter.to_string_lossy().into_owned();
    let sink_arg = format!("tcp://127.0.0.1:{receiver_port}");
    let server = Server::start(&[
        "--fake-psi",
        "--fake-buffers",
        "0",
        "--fake-bps",
        "8000000",
        "--record-sink",
        &sink_arg,
        "--record-cmd",
        &converter_arg,
    ]);
    let addr = server.addr;

    assert_eq!(
        post(addr, "/api/tune?band=isdb-t&freq_hz=473142000").status,
        200
    );
    assert_eq!(post(addr, "/api/stream?action=start").status, 200);
    let (stream_stop, stream_handle) = attach_stream(addr);
    let guide = wait_for_guide(addr, "Fake Schedule 1-1");
    let service_at = guide.find("\"services\":[").expect("services array");
    let events_at = guide.find("\"events\":[").expect("events array");
    let freq_hz = json_number_after(&guide, "freq_hz", service_at).expect("freq_hz");
    let service_id = json_number_after(&guide, "service_id", service_at).expect("service_id");
    let event_id = json_number_after(&guide, "event_id", events_at).expect("event_id");
    let start = json_number_after(&guide, "start", events_at).expect("start");
    let reservation = format!(
        "{{\"band\":\"isdb-t\",\"freq_hz\":{freq_hz},\"service_id\":{service_id},\
         \"event_id\":{event_id},\"start\":{start}}}"
    );
    let created = post_json(addr, "/api/recordings", &reservation);
    assert_eq!(created.status, 201, "reserve: {}", created.body);
    let id = json_string_after(&created.body, "id", 0).expect("recording id");

    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|duration| duration.as_secs())
        .unwrap_or(0);
    if start + 1 > now {
        thread::sleep(Duration::from_secs(start + 1 - now));
    }
    let deadline = Instant::now() + Duration::from_secs(40);
    let mut body = String::new();
    let mut state = String::new();
    loop {
        let list = get(addr, "/api/recordings");
        body = list.body;
        state = json_string_after(&body, "state", 0).unwrap_or_default();
        if matches!(state.as_str(), "recorded" | "interrupted" | "ready") {
            break;
        }
        assert!(
            Instant::now() < deadline,
            "TCP-sink recording did not finish: state={state} body={body}"
        );
        thread::sleep(Duration::from_millis(500));
    }
    assert_eq!(state, "recorded", "unexpected state: {body}");
    assert!(
        body.contains(&format!("tcp://127.0.0.1:{receiver_port}/{id}.ts")),
        "the index does not name the X390 locator: {body}"
    );
    assert!(
        !server.recordings_dir.join(format!("{id}.ts")).exists(),
        "a TCP-sink recording wrote a local TS"
    );

    let bytes = received
        .recv_timeout(Duration::from_secs(5))
        .expect("the receiver saw no bytes");
    let newline = bytes
        .iter()
        .position(|byte| *byte == b'\n')
        .expect("handshake");
    let handshake = String::from_utf8_lossy(&bytes[..newline]);
    assert_eq!(handshake, format!("XIT-TS/1 {id}"));
    let ts = &bytes[newline + 1..];
    assert!(!ts.is_empty(), "the receiver got an empty TS");
    assert_eq!(
        ts[0], 0x47,
        "the handed-off bytes do not start with a TS sync"
    );
    assert_eq!(ts.len() % 188, 0, "the hand-off is not whole TS packets");

    assert!(!marker.exists(), "a TCP-sink recording started conversion");
    stream_stop.store(true, std::sync::atomic::Ordering::Relaxed);
    assert_eq!(post(addr, "/api/stream?action=stop").status, 200);
    let _ = stream_handle.join();
    let _ = peer.join();
    let _ = fs::remove_file(&converter);
}

/// [PIPORT] Failure semantics: if the X390 is unreachable at fire time, the
/// recording is interrupted with the connect error in the index and nothing is
/// written to the Pi's recordings directory (never a silent local buffer).
#[test]
fn tcp_sink_unreachable_fails_loudly_without_a_local_file() {
    let probe = TcpListener::bind("127.0.0.1:0").expect("pick a closed port");
    let closed_port = probe.local_addr().expect("closed addr").port();
    drop(probe);
    let sink_arg = format!("tcp://127.0.0.1:{closed_port}");
    let server = Server::start(&[
        "--fake-psi",
        "--fake-buffers",
        "0",
        "--fake-bps",
        "8000000",
        "--record-sink",
        &sink_arg,
    ]);
    let addr = server.addr;

    assert_eq!(
        post(addr, "/api/tune?band=isdb-t&freq_hz=473142000").status,
        200
    );
    assert_eq!(post(addr, "/api/stream?action=start").status, 200);
    let (stream_stop, stream_handle) = attach_stream(addr);
    let guide = wait_for_guide(addr, "Fake Schedule 1-1");
    let service_at = guide.find("\"services\":[").expect("services array");
    let events_at = guide.find("\"events\":[").expect("events array");
    let freq_hz = json_number_after(&guide, "freq_hz", service_at).expect("freq_hz");
    let service_id = json_number_after(&guide, "service_id", service_at).expect("service_id");
    let event_id = json_number_after(&guide, "event_id", events_at).expect("event_id");
    let start = json_number_after(&guide, "start", events_at).expect("start");
    let reservation = format!(
        "{{\"band\":\"isdb-t\",\"freq_hz\":{freq_hz},\"service_id\":{service_id},\
         \"event_id\":{event_id},\"start\":{start}}}"
    );
    let created = post_json(addr, "/api/recordings", &reservation);
    assert_eq!(created.status, 201, "reserve: {}", created.body);
    let id = json_string_after(&created.body, "id", 0).expect("recording id");

    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|duration| duration.as_secs())
        .unwrap_or(0);
    if start + 1 > now {
        thread::sleep(Duration::from_secs(start + 1 - now));
    }
    let deadline = Instant::now() + Duration::from_secs(20);
    let mut body = String::new();
    let mut state = String::new();
    loop {
        body = get(addr, "/api/recordings").body;
        state = json_string_after(&body, "state", 0).unwrap_or_default();
        if state == "interrupted" {
            break;
        }
        assert!(
            Instant::now() < deadline,
            "unreachable sink did not fail the recording: state={state} body={body}"
        );
        thread::sleep(Duration::from_millis(250));
    }
    assert!(
        body.contains(&format!(
            "recording sink tcp://127.0.0.1:{closed_port} unreachable"
        )),
        "the index does not carry the connect error: {body}"
    );
    assert_eq!(
        json_number_after(&body, "ts_bytes", 0).unwrap_or(1),
        0,
        "bytes were counted for a failed hand-off: {body}"
    );
    assert!(
        !server.recordings_dir.join(format!("{id}.ts")).exists(),
        "an unreachable sink wrote a local TS"
    );

    stream_stop.store(true, std::sync::atomic::Ordering::Relaxed);
    assert_eq!(post(addr, "/api/stream?action=stop").status, 200);
    let _ = stream_handle.join();
}

#[test]
fn pi_tcp_sink_and_local_sink_report_expected_disk_floor_bytes() {
    let tcp_server = Server::start(&[
        "--ring-bytes",
        "1048576",
        "--hls",
        "off",
        "--record-sink",
        "tcp://127.0.0.1:9100",
    ]);
    let tcp_body = get(tcp_server.addr, "/api/recordings").body;
    assert!(
        tcp_body.contains("\"floor_bytes\":67108864"),
        "TCP sink mode must report 64 MiB floor_bytes: {tcp_body}"
    );

    let local_server = Server::start(&[]);
    let local_body = get(local_server.addr, "/api/recordings").body;
    assert!(
        local_body.contains("\"floor_bytes\":10737418240"),
        "local sink mode must keep 10 GiB floor_bytes: {local_body}"
    );
}

#[test]
fn x390_push_ingest_idempotent_finish_and_orphan_recovery() {
    use std::os::unix::fs::PermissionsExt;

    let dir = env::temp_dir().join(format!("xit-push-ingest-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).expect("create temp dir");

    let fixture = dir.join("ok.mp4");
    let mut mp4_bytes = vec![0u8; 70_000];
    mp4_bytes[4..8].copy_from_slice(b"ftyp");
    mp4_bytes[64..68].copy_from_slice(b"moov");
    fs::write(&fixture, &mp4_bytes).expect("write mp4 fixture");

    let det_marker = dir.join("det-called");
    let detector = dir.join("det.sh");
    fs::write(
        &detector,
        format!("#!/bin/sh\ntouch '{}'\necho '[]'\n", det_marker.display()),
    )
    .expect("write detector");
    let mut dperm = fs::metadata(&detector).unwrap().permissions();
    dperm.set_mode(0o755);
    fs::set_permissions(&detector, dperm).unwrap();

    let conv_count = dir.join("conv-count");
    let converter = dir.join("conv.sh");
    fs::write(
        &converter,
        format!(
            "#!/bin/sh\necho 1 >> '{}'\nfor a in \"$@\"; do out=\"$a\"; done\ncp '{}' \"$out\"\n",
            conv_count.display(),
            fixture.display()
        ),
    )
    .expect("write converter");
    let mut cperm = fs::metadata(&converter).unwrap().permissions();
    cperm.set_mode(0o755);
    fs::set_permissions(&converter, cperm).unwrap();

    let x390 = Server::start(&[
        "--no-init",
        "--hls",
        "off",
        "--record-cmd",
        converter.to_str().unwrap(),
        "--cmdet-cmd",
        detector.to_str().unwrap(),
    ]);
    let xaddr = x390.addr;

    // 1. Cut policy + idempotent finish:
    let cut_id = "push-cut-1";
    let start_cut = post_json(
        xaddr,
        "/api/recordings/push/start",
        &format!(
            "{{\"id\":\"{cut_id}\",\"title\":\"Cut Show\",\"service_name\":\"MX1\",\"cm_policy\":\"cut\",\"start\":1700000000,\"end\":1700000600}}"
        ),
    );
    assert_eq!(start_cut.status, 201, "push/start cut: {}", start_cut.body);
    fs::write(x390.recordings_dir.join(format!("{cut_id}.ts")), vec![0x47u8; 188 * 20])
        .expect("write cut ts");

    let fin1 = post_json(
        xaddr,
        "/api/recordings/push/finish",
        &format!("{{\"id\":\"{cut_id}\",\"ok\":true,\"ts_bytes\":3760}}"),
    );
    assert_eq!(fin1.status, 200, "finish 1: {}", fin1.body);
    let fin2 = post_json(
        xaddr,
        "/api/recordings/push/finish",
        &format!("{{\"id\":\"{cut_id}\",\"ok\":true,\"ts_bytes\":3760}}"),
    );
    assert_eq!(fin2.status, 200, "finish 2: {}", fin2.body);
    assert!(
        fin2.body.contains("\"idempotent\":true"),
        "second finish must be idempotent: {}",
        fin2.body
    );

    let deadline = Instant::now() + Duration::from_secs(20);
    let mut list_body = String::new();
    loop {
        list_body = get(xaddr, "/api/recordings").body;
        if list_body.contains("\"state\":\"ready\"") {
            break;
        }
        assert!(Instant::now() < deadline, "cut push did not reach ready: {list_body}");
        thread::sleep(Duration::from_millis(200));
    }
    assert!(
        !x390.recordings_dir.join(format!("{cut_id}.ts")).exists(),
        ".ts must be deleted after verified MP4"
    );
    assert_eq!(
        fs::read_to_string(&conv_count).unwrap_or_default().lines().count(),
        1,
        "idempotent finish must trigger conversion only once"
    );

    // 2. Keep policy: detector stub must NOT be invoked, cm_cut == kept.
    let _ = fs::remove_file(&det_marker);
    let keep_id = "push-keep-1";
    let start_keep = post_json(
        xaddr,
        "/api/recordings/push/start",
        &format!(
            "{{\"id\":\"{keep_id}\",\"title\":\"Keep Show\",\"service_name\":\"MX2\",\"cm_policy\":\"keep\",\"start\":1700000700,\"end\":1700001300}}"
        ),
    );
    assert_eq!(start_keep.status, 201, "push/start keep: {}", start_keep.body);
    fs::write(x390.recordings_dir.join(format!("{keep_id}.ts")), vec![0x47u8; 188 * 20])
        .expect("write keep ts");
    let fin_keep = post_json(
        xaddr,
        "/api/recordings/push/finish",
        &format!("{{\"id\":\"{keep_id}\",\"ok\":true,\"ts_bytes\":3760}}"),
    );
    assert_eq!(fin_keep.status, 200, "finish keep: {}", fin_keep.body);

    let deadline2 = Instant::now() + Duration::from_secs(20);
    loop {
        let body = get(xaddr, "/api/recordings").body;
        if body.contains(keep_id) && body.contains("\"cm_cut\":\"kept\"") {
            break;
        }
        assert!(Instant::now() < deadline2, "keep push did not reach ready/kept: {body}");
        thread::sleep(Duration::from_millis(200));
    }
    assert!(
        !det_marker.exists(),
        "keep policy must never invoke CM detector"
    );

    // 3. Full Pi -> ts-recv -> X390 E2E (if ts-recv binary is built in workspace):
    let manifest_dir = std::path::PathBuf::from(env!("CARGO_MANIFEST_DIR"));
    let ts_recv_bin = [
        manifest_dir.join("../../build-tsrecv/tools/ts-recv"),
        manifest_dir.join("../../build-ffi-on/tools/ts-recv"),
    ]
    .into_iter()
    .find(|p| p.exists());
    if let Some(ts_recv_bin) = ts_recv_bin {
        let probe = TcpListener::bind("127.0.0.1:0").expect("bind ephemeral");
        let recv_port = probe.local_addr().unwrap().port();
        drop(probe);
        let mut ts_recv_child = std::process::Command::new(&ts_recv_bin)
            .args([
                "--listen",
                &format!("127.0.0.1:{recv_port}"),
                "--dir",
                x390.recordings_dir.to_str().unwrap(),
                "--notify-port",
                &xaddr.port().to_string(),
            ])
            .spawn()
            .expect("spawn ts-recv");
        thread::sleep(Duration::from_millis(200));

        // 3a. Crash-safe orphan recovery: push/start + stream to ts-recv + EOF (no Pi push/finish).
        let orphan_id = "push-orphan-1";
        let st_orphan = post_json(
            xaddr,
            "/api/recordings/push/start",
            &format!("{{\"id\":\"{orphan_id}\",\"title\":\"Orphan\",\"service_name\":\"MX1\",\"cm_policy\":\"keep\"}}"),
        );
        assert_eq!(st_orphan.status, 201);
        let mut conn = TcpStream::connect(("127.0.0.1", recv_port)).expect("connect ts-recv");
        use std::io::Write;
        conn.write_all(format!("XIT-TS/1 {orphan_id}\n").as_bytes()).unwrap();
        conn.write_all(&vec![0x47u8; 188 * 10 + 50]).unwrap();
        drop(conn);

        let deadline3 = Instant::now() + Duration::from_secs(20);
        loop {
            let body = get(xaddr, "/api/recordings").body;
            if let Some(pos) = body.find(orphan_id) {
                if body[pos..].contains("\"state\":\"ready\"") {
                    break;
                }
            }
            assert!(Instant::now() < deadline3, "orphan did not reach ready: {body}");
            thread::sleep(Duration::from_millis(200));
        }

        // 3b. Full Pi -> ts-recv -> X390 E2E:
        let sink_arg = format!("tcp://127.0.0.1:{recv_port}");
        let api_arg = format!("http://127.0.0.1:{}", xaddr.port());
        let pi = Server::start(&[
            "--fake-psi",
            "--fake-buffers",
            "0",
            "--fake-bps",
            "8000000",
            "--record-sink",
            &sink_arg,
            "--record-api",
            &api_arg,
        ]);
        assert_eq!(post(pi.addr, "/api/tune?band=isdb-t&freq_hz=473142000").status, 200);
        assert_eq!(post(pi.addr, "/api/stream?action=start").status, 200);
        let (stream_stop, stream_handle) = attach_stream(pi.addr);
        let guide = wait_for_guide(pi.addr, "Fake Schedule 1-1");
        let service_at = guide.find("\"services\":[").unwrap();
        let events_at = guide.find("\"events\":[").unwrap();
        let freq_hz = json_number_after(&guide, "freq_hz", service_at).unwrap();
        let service_id = json_number_after(&guide, "service_id", service_at).unwrap();
        let event_id = json_number_after(&guide, "event_id", events_at).unwrap();
        let start = json_number_after(&guide, "start", events_at).unwrap();
        let created = post_json(
            pi.addr,
            "/api/recordings",
            &format!("{{\"band\":\"isdb-t\",\"freq_hz\":{freq_hz},\"service_id\":{service_id},\"event_id\":{event_id},\"start\":{start},\"cm_policy\":\"keep\"}}"),
        );
        assert_eq!(created.status, 201, "pi reserve: {}", created.body);
        let pi_rec_id = json_string_after(&created.body, "id", 0).unwrap();

        let deadline4 = Instant::now() + Duration::from_secs(35);
        loop {
            let xbody = get(xaddr, "/api/recordings").body;
            if let Some(pos) = xbody.find(&pi_rec_id) {
                if xbody[pos..].contains("\"state\":\"ready\"") {
                    break;
                }
            }
            assert!(Instant::now() < deadline4, "Pi->X390 E2E did not reach ready: {xbody}");
            thread::sleep(Duration::from_millis(250));
        }

        stream_stop.store(true, std::sync::atomic::Ordering::Relaxed);
        assert_eq!(post(pi.addr, "/api/stream?action=stop").status, 200);
        let _ = stream_handle.join();
        let _ = ts_recv_child.kill();
        let _ = ts_recv_child.wait();
    }

    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn push_finish_refuses_non_push_entries_and_respects_interrupted_reason_ordering() {
    let server = Server::start(&[
        "--fake-psi",
        "--fake-buffers",
        "0",
        "--fake-bps",
        "8000000",
    ]);
    let addr = server.addr;

    assert_eq!(post(addr, "/api/tune?band=isdb-t&freq_hz=473142000").status, 200);
    assert_eq!(post(addr, "/api/stream?action=start").status, 200);
    let (stream_stop, stream_handle) = attach_stream(addr);
    let guide = wait_for_guide(addr, "Fake Schedule 1-1");
    let service_at = guide.find("\"services\":[").unwrap();
    let events_at = guide.find("\"events\":[").unwrap();
    let freq_hz = json_number_after(&guide, "freq_hz", service_at).unwrap();
    let service_id = json_number_after(&guide, "service_id", service_at).unwrap();
    let event_id = json_number_after(&guide, "event_id", events_at).unwrap();
    let start = json_number_after(&guide, "start", events_at).unwrap();

    // Active local recording (source != "push"):
    let active_res = post_json(
        addr,
        "/api/recordings",
        &format!("{{\"band\":\"isdb-t\",\"freq_hz\":{freq_hz},\"service_id\":{service_id},\"event_id\":{event_id},\"start\":{start},\"cm_policy\":\"keep\"}}"),
    );
    assert_eq!(active_res.status, 201, "active reserve: {}", active_res.body);
    let active_id = json_string_after(&active_res.body, "id", 0).unwrap();

    // Wait for it to enter Recording:
    let deadline = Instant::now() + Duration::from_secs(15);
    loop {
        let body = get(addr, "/api/recordings").body;
        if let Some(pos) = body.find(&active_id) {
            if body[pos..].contains("\"state\":\"recording\"") {
                break;
            }
        }
        assert!(Instant::now() < deadline, "active recording did not start: {body}");
        thread::sleep(Duration::from_millis(150));
    }

    // Future Reserved entry (source != "push"):
    let second_at = guide[events_at + 10..].find("\"event_id\":").map(|o| events_at + 10 + o);
    let res_id = if let Some(at) = second_at {
        let eid2 = json_number_after(&guide, "event_id", at).unwrap();
        let st2 = json_number_after(&guide, "start", at).unwrap();
        let r2 = post_json(
            addr,
            "/api/recordings",
            &format!("{{\"band\":\"isdb-t\",\"freq_hz\":{freq_hz},\"service_id\":{service_id},\"event_id\":{eid2},\"start\":{st2},\"cm_policy\":\"keep\"}}"),
        );
        if r2.status == 201 {
            json_string_after(&r2.body, "id", 0)
        } else {
            None
        }
    } else {
        None
    };

    // F1: push/finish on non-push entries must return 409 not_push and leave them unchanged:
    let fin_active = post_json(
        addr,
        "/api/recordings/push/finish",
        &format!("{{\"id\":\"{active_id}\",\"ok\":true,\"ts_bytes\":1880}}"),
    );
    assert_eq!(fin_active.status, 409, "active non-push must be refused: {}", fin_active.body);
    assert!(fin_active.body.contains("\"error\":\"not_push\""), "{}", fin_active.body);

    if let Some(ref rid) = res_id {
        let fin_res = post_json(
            addr,
            "/api/recordings/push/finish",
            &format!("{{\"id\":\"{rid}\",\"ok\":false,\"reason\":\"hijack\"}}"),
        );
        assert_eq!(fin_res.status, 409, "reserved non-push must be refused: {}", fin_res.body);
        assert!(fin_res.body.contains("\"error\":\"not_push\""), "{}", fin_res.body);
    }

    let after_f1 = get(addr, "/api/recordings").body;
    let apos = after_f1.find(&active_id).unwrap();
    assert!(after_f1[apos..].contains("\"state\":\"recording\""), "active mutated: {after_f1}");
    if let Some(ref rid) = res_id {
        let rpos = after_f1.find(rid).unwrap();
        assert!(after_f1[rpos..].contains("\"state\":\"reserved\""), "reserved mutated: {after_f1}");
    }

    // F4 ordering A: Pi ok:false with reason first -> ts-recv ok:true second must stay interrupted with reason.
    let f4a = "f4-err-first";
    assert_eq!(
        post_json(addr, "/api/recordings/push/start", &format!("{{\"id\":\"{f4a}\",\"title\":\"F4A\",\"service_name\":\"MX1\",\"cm_policy\":\"keep\"}}")).status,
        201
    );
    fs::write(server.recordings_dir.join(format!("{f4a}.ts")), vec![0x47u8; 188 * 4]).unwrap();
    let f4a_1 = post_json(addr, "/api/recordings/push/finish", &format!("{{\"id\":\"{f4a}\",\"ok\":false,\"reason\":\"pi_lost\"}}"));
    assert_eq!(f4a_1.status, 200, "{}", f4a_1.body);
    let f4a_2 = post_json(addr, "/api/recordings/push/finish", &format!("{{\"id\":\"{f4a}\",\"ok\":true,\"ts_bytes\":752}}"));
    assert_eq!(f4a_2.status, 200, "{}", f4a_2.body);
    assert!(f4a_2.body.contains("\"idempotent\":true"), "{}", f4a_2.body);
    let body_a = get(addr, "/api/recordings").body;
    let pa = body_a.find(f4a).unwrap();
    assert!(body_a[pa..].contains("\"state\":\"interrupted\"") && body_a[pa..].contains("pi_lost"), "{body_a}");

    // F4 ordering B: ts-recv ok:true first -> Pi ok:false second must stay recorded/ready.
    let f4b = "f4-ok-first";
    assert_eq!(
        post_json(addr, "/api/recordings/push/start", &format!("{{\"id\":\"{f4b}\",\"title\":\"F4B\",\"service_name\":\"MX1\",\"cm_policy\":\"keep\"}}")).status,
        201
    );
    fs::write(server.recordings_dir.join(format!("{f4b}.ts")), vec![0x47u8; 188 * 4]).unwrap();
    let f4b_1 = post_json(addr, "/api/recordings/push/finish", &format!("{{\"id\":\"{f4b}\",\"ok\":true,\"ts_bytes\":752}}"));
    assert_eq!(f4b_1.status, 200, "{}", f4b_1.body);
    let f4b_2 = post_json(addr, "/api/recordings/push/finish", &format!("{{\"id\":\"{f4b}\",\"ok\":false,\"reason\":\"late_pi_err\"}}"));
    assert_eq!(f4b_2.status, 200, "{}", f4b_2.body);
    assert!(f4b_2.body.contains("\"idempotent\":true"), "{}", f4b_2.body);
    let body_b = get(addr, "/api/recordings").body;
    let pb = body_b.find(f4b).unwrap();
    assert!(!body_b[pb..].contains("late_pi_err"), "{body_b}");

    stream_stop.store(true, std::sync::atomic::Ordering::Relaxed);
    assert_eq!(post(addr, "/api/stream?action=stop").status, 200);
    let _ = stream_handle.join();
}

fn prepare_t3b_stubs(dir: &Path) -> Option<(PathBuf, PathBuf, PathBuf)> {
    use std::os::unix::fs::PermissionsExt;

    let manifest_dir = PathBuf::from(env!("CARGO_MANIFEST_DIR"));
    let root = manifest_dir.parent().unwrap().parent().unwrap();
    if !root.join("tools/ts-recv.c").exists() || !root.join("tools/ts_recv.c").exists() {
        return None;
    }

    let _ = fs::remove_dir_all(dir);
    fs::create_dir_all(dir).expect("create temp dir");
    let fixture = dir.join("ok.mp4");
    let mut mp4_bytes = vec![0u8; 70_000];
    mp4_bytes[4..8].copy_from_slice(b"ftyp");
    mp4_bytes[64..68].copy_from_slice(b"moov");
    fs::write(&fixture, &mp4_bytes).expect("write mp4 fixture");

    let converter = dir.join("conv.sh");
    fs::write(
        &converter,
        format!(
            "#!/bin/sh\nfor a in \"$@\"; do out=\"$a\"; done\ncp '{}' \"$out\"\n",
            fixture.display()
        ),
    )
    .expect("write converter");
    let mut cperm = fs::metadata(&converter).unwrap().permissions();
    cperm.set_mode(0o755);
    fs::set_permissions(&converter, cperm).unwrap();

    let ts_recv_bin = dir.join("ts-recv");
    let st = Command::new("cc")
        .args([
            "-std=c11",
            "-O2",
            "-I",
            root.join("tools").to_str().unwrap(),
            root.join("tools/ts-recv.c").to_str().unwrap(),
            root.join("tools/ts_recv.c").to_str().unwrap(),
            "-o",
            ts_recv_bin.to_str().unwrap(),
        ])
        .status()
        .expect("compile ts-recv");
    assert!(st.success(), "cc ts-recv failed");
    Some((converter, ts_recv_bin, fixture))
}

fn connect_retry(port: u16) -> TcpStream {
    let addr: SocketAddr = format!("127.0.0.1:{port}").parse().unwrap();
    for _ in 0..50 {
        if let Ok(s) = TcpStream::connect(addr) {
            return s;
        }
        thread::sleep(Duration::from_millis(25));
    }
    panic!("could not connect to 127.0.0.1:{port}");
}

fn wait_ready(addr: SocketAddr, id: &str) {
    let deadline = Instant::now() + Duration::from_secs(20);
    loop {
        let body = get(addr, "/api/recordings").body;
        if let Some(pos) = body.find(id) {
            if body[pos..].contains("\"state\":\"ready\"") {
                return;
            }
        }
        assert!(Instant::now() < deadline, "recording {id} did not reach ready: {body}");
        thread::sleep(Duration::from_millis(200));
    }
}

#[test]
fn x390_ingest_worker_restart_mid_recording_reaches_ready() {
    let dir = env::temp_dir().join(format!("xit-t3b-restart-{}", std::process::id()));
    let Some((converter, ts_recv_bin, _)) = prepare_t3b_stubs(&dir) else {
        eprintln!("skip: tools/ts-recv.c not present");
        return;
    };
    let rec_dir = dir.join("recordings");
    fs::create_dir_all(&rec_dir).unwrap();
    let guide_path = dir.join("xit-guide.json");
    let scan_path = dir.join("xit-scan.json");
    let settings_path = dir.join("xit-settings.json");
    let listen_port = free_port();
    let listen_addr: SocketAddr = format!("127.0.0.1:{listen_port}").parse().unwrap();
    let listen_arg = listen_addr.to_string();
    let xit_bin = PathBuf::from(env!("CARGO_BIN_EXE_xit-server"));

    let spawn_worker = || {
        let child = Command::new(&xit_bin)
            .args([
                "--backend",
                "fake",
                "--no-init",
                "--hls",
                "off",
                "--listen",
                &listen_arg,
                "--scan-store",
                scan_path.to_str().unwrap(),
                "--settings-store",
                settings_path.to_str().unwrap(),
                "--guide-store",
                guide_path.to_str().unwrap(),
                "--recordings-dir",
                rec_dir.to_str().unwrap(),
                "--record-cmd",
                converter.to_str().unwrap(),
                "--ingest-sweep",
            ])
            .spawn()
            .expect("spawn xit-server");
        drop(connect_retry(listen_port));
        child
    };

    let mut x390_1 = spawn_worker();

    let recv_port = free_port();
    let mut ts_recv = Command::new(&ts_recv_bin)
        .args([
            "--dir",
            rec_dir.to_str().unwrap(),
            "--listen",
            &format!("127.0.0.1:{recv_port}"),
            "--notify-port",
            &listen_port.to_string(),
        ])
        .spawn()
        .expect("spawn ts-recv");

    let id = "t3b-restart-1";
    let start_resp = post_json(
        listen_addr,
        "/api/recordings/push/start",
        &format!("{{\"id\":\"{id}\",\"title\":\"Restart Show\",\"service_name\":\"MX1\",\"cm_policy\":\"keep\"}}"),
    );
    assert_eq!(start_resp.status, 201, "{}", start_resp.body);

    let mut stream = connect_retry(recv_port);
    stream
        .write_all(format!("XIT-TS/1 {id}\n").as_bytes())
        .unwrap();
    stream.write_all(&vec![0x47u8; 188 * 10]).unwrap();
    stream.flush().unwrap();

    // Wait until ts-recv has written bytes on disk, then kill and restart the worker.
    let ts_file = rec_dir.join(format!("{id}.ts"));
    let dl = Instant::now() + Duration::from_secs(5);
    while fs::metadata(&ts_file).map(|m| m.len()).unwrap_or(0) < 188 * 10 {
        assert!(Instant::now() < dl, "ts-recv did not write partial TS");
        thread::sleep(Duration::from_millis(20));
    }

    let _ = x390_1.kill();
    let _ = x390_1.wait();

    let mut x390_2 = spawn_worker();
    let after_boot = get(listen_addr, "/api/recordings").body;
    assert!(
        after_boot.contains("\"state\":\"recording\""),
        "boot recover with --ingest-sweep must keep push entry in Recording: {after_boot}"
    );

    // Finish stream -> ts-recv EOF notify hits x390_2 -> reaches ready unattended.
    stream.write_all(&vec![0x47u8; 188 * 10]).unwrap();
    stream.flush().unwrap();
    drop(stream);

    wait_ready(listen_addr, id);
    let _ = x390_2.kill();
    let _ = x390_2.wait();
    let _ = ts_recv.kill();
    let _ = ts_recv.wait();
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn x390_ingest_lost_start_adopted_by_sweep_and_reaches_ready() {
    let dir = env::temp_dir().join(format!("xit-t3b-lost-start-{}", std::process::id()));
    let Some((converter, ts_recv_bin, _)) = prepare_t3b_stubs(&dir) else {
        eprintln!("skip: tools/ts-recv.c not present");
        return;
    };
    let rec_dir = dir.join("recordings");
    fs::create_dir_all(&rec_dir).unwrap();
    let guide_path = dir.join("xit-guide.json");

    let x390 = Server::start(&[
        "--no-init",
        "--hls",
        "off",
        "--guide-store",
        guide_path.to_str().unwrap(),
        "--recordings-dir",
        rec_dir.to_str().unwrap(),
        "--record-cmd",
        converter.to_str().unwrap(),
        "--ingest-sweep",
        "--ingest-settle-secs",
        "1",
        "--ingest-sweep-secs",
        "1",
    ]);

    let recv_port = free_port();
    let mut ts_recv = Command::new(&ts_recv_bin)
        .args([
            "--dir",
            rec_dir.to_str().unwrap(),
            "--listen",
            &format!("127.0.0.1:{recv_port}"),
            "--notify-port",
            &x390.addr.port().to_string(),
        ])
        .spawn()
        .expect("spawn ts-recv");

    let id = "1700000200-5c38-0042";
    let mut stream = connect_retry(recv_port);
    stream
        .write_all(format!("XIT-TS/1 {id}\n").as_bytes())
        .unwrap();
    stream.write_all(&vec![0x47u8; 188 * 8]).unwrap();
    stream.flush().unwrap();
    drop(stream);

    // No push/start: ts-recv EOF notify gets 404, sweep adopts after ~1s settle -> ready.
    wait_ready(x390.addr, id);
    let _ = ts_recv.kill();
    let _ = ts_recv.wait();
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn x390_ingest_ts_recv_killed_mid_recording_finalized_by_sweep() {
    let dir = env::temp_dir().join(format!("xit-t3b-killrecv-{}", std::process::id()));
    let Some((converter, ts_recv_bin, _)) = prepare_t3b_stubs(&dir) else {
        eprintln!("skip: tools/ts-recv.c not present");
        return;
    };
    let rec_dir = dir.join("recordings");
    fs::create_dir_all(&rec_dir).unwrap();
    let guide_path = dir.join("xit-guide.json");

    let x390 = Server::start(&[
        "--no-init",
        "--hls",
        "off",
        "--guide-store",
        guide_path.to_str().unwrap(),
        "--recordings-dir",
        rec_dir.to_str().unwrap(),
        "--record-cmd",
        converter.to_str().unwrap(),
        "--ingest-sweep",
        "--ingest-settle-secs",
        "1",
        "--ingest-sweep-secs",
        "1",
    ]);

    let recv_port = free_port();
    let mut ts_recv = Command::new(&ts_recv_bin)
        .args([
            "--dir",
            rec_dir.to_str().unwrap(),
            "--listen",
            &format!("127.0.0.1:{recv_port}"),
            "--notify-port",
            &x390.addr.port().to_string(),
        ])
        .spawn()
        .expect("spawn ts-recv");

    let id = "t3b-killrecv-1";
    let start_resp = post_json(
        x390.addr,
        "/api/recordings/push/start",
        &format!("{{\"id\":\"{id}\",\"title\":\"Kill Recv\",\"service_name\":\"MX1\",\"cm_policy\":\"keep\"}}"),
    );
    assert_eq!(start_resp.status, 201, "{}", start_resp.body);

    let mut stream = connect_retry(recv_port);
    stream
        .write_all(format!("XIT-TS/1 {id}\n").as_bytes())
        .unwrap();
    stream.write_all(&vec![0x47u8; 188 * 12]).unwrap();
    stream.flush().unwrap();

    let ts_file = rec_dir.join(format!("{id}.ts"));
    let dl = Instant::now() + Duration::from_secs(5);
    while fs::metadata(&ts_file).map(|m| m.len()).unwrap_or(0) < 188 * 12 {
        assert!(Instant::now() < dl, "ts-recv did not write partial TS");
        thread::sleep(Duration::from_millis(20));
    }

    // SIGKILL ts-recv mid-recording: no EOF notify, kernel drops flock -> sweep case (i) finalizes -> ready.
    let _ = ts_recv.kill();
    let _ = ts_recv.wait();
    drop(stream);

    wait_ready(x390.addr, id);
    let _ = fs::remove_dir_all(&dir);
}

#[cfg(unix)]
fn write_executable(path: &std::path::Path, body: &str) {
    use std::os::unix::fs::PermissionsExt as _;
    fs::write(path, body).expect("write script");
    fs::set_permissions(path, fs::Permissions::from_mode(0o755)).expect("chmod +x");
}

fn delete_req(addr: SocketAddr, path: &str) -> Response {
    let mut stream = TcpStream::connect(addr).expect("connect");
    stream
        .set_read_timeout(Some(Duration::from_secs(5)))
        .expect("timeout");
    write!(
        stream,
        "DELETE {path} HTTP/1.1\r\nHost: {addr}\r\nConnection: close\r\n\r\n"
    )
    .expect("write");
    let mut buf = Vec::new();
    let _ = stream.read_to_end(&mut buf);
    let raw = String::from_utf8_lossy(&buf);
    let (head, body) = raw.split_once("\r\n\r\n").unwrap_or((&raw, ""));
    let status = head
        .lines()
        .next()
        .and_then(|l| l.split_whitespace().nth(1))
        .and_then(|s| s.parse::<u16>().ok())
        .unwrap_or(0);
    Response {
        status,
        headers: Vec::new(),
        body: body.to_string(),
    }
}

fn make_test_mp4_bytes(size: usize) -> Vec<u8> {
    let mut b = vec![0u8; size];
    b[4..8].copy_from_slice(b"ftyp");
    b[64..68].copy_from_slice(b"moov");
    b
}

#[test]
fn t5_retry_reencodes_failed_entry_once() {
    let dir = env::temp_dir().join(format!("xit-t5-3a-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();

    let id = "t5-reencode-1";
    let ts_path = dir.join(format!("{id}.ts"));
    fs::write(&ts_path, vec![0x47u8; 4096]).unwrap();

    let fixture = dir.join("fixture.mp4");
    fs::write(&fixture, make_test_mp4_bytes(70_000)).unwrap();
    let count_file = dir.join("conv.count");

    let converter = dir.join("conv.sh");
    write_executable(
        &converter,
        &format!(
            "#!/bin/sh\necho 1 >> \"{}\"\n# last arg is out mp4\nfor last; do :; done\ncp \"{}\" \"$last\"\n",
            count_file.display(),
            fixture.display()
        ),
    );
    let ffprobe = dir.join("ffprobe");
    write_executable(
        &ffprobe,
        "#!/bin/sh\necho '{\"format\":{\"duration\":\"20.0\"},\"streams\":[{\"codec_type\":\"video\"}]}'\n",
    );

    let index = format!(
        "{{\"version\":1,\"updated_at\":1700000000,\"recordings\":[{{\"id\":\"{id}\",\"band\":\"isdb-t\",\"freq_hz\":527142000,\"service_id\":1048,\"event_id\":101,\"title\":\"T5 Reencode\",\"service_name\":\"MX1\",\"start\":1700000000,\"end\":1700000600,\"state\":\"conversion_failed\",\"reason\":\"ffmpeg exited non-zero\",\"ts_path\":\"{}\",\"mp4_path\":null,\"ts_bytes\":4096,\"mp4_bytes\":0,\"created_at\":1700000000,\"started_at\":1700000000,\"finished_at\":1700000600,\"late\":false,\"source\":\"push\",\"cm_policy\":\"keep\"}}]}}",
        ts_path.display()
    );
    let mut server = Server::start_with_recording_index(
        &[
            "--no-init",
            "--hls",
            "off",
            "--recordings-dir",
            dir.to_str().unwrap(),
            "--record-cmd",
            converter.to_str().unwrap(),
        ],
        None,
        index,
    );

    let resp = post_json(server.addr, &format!("/api/recordings/{id}/retry"), "{}");
    assert_eq!(resp.status, 202, "{}", resp.body);
    assert!(resp.body.contains("\"queued\":true"), "{}", resp.body);

    let list = wait_for_recording_state(server.addr, &["ready"], 15);
    assert!(list.contains(&format!("\"id\":\"{id}\"")), "{list}");
    assert_eq!(list.matches(&format!("\"id\":\"{id}\"")).count(), 1);
    assert!(!ts_path.exists(), "TS must be removed after ready");
    assert!(dir.join(format!("{id}.mp4")).exists(), "MP4 must exist");
    let count_lines = fs::read_to_string(&count_file).unwrap_or_default();
    assert_eq!(count_lines.lines().count(), 1, "converter invoked once");

    let _ = server.terminate();
    server.cleanup();
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn t5_retry_adopts_verified_mp4_without_converter() {
    let dir = env::temp_dir().join(format!("xit-t5-3b-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();

    let id = "t5-adopt-1";
    let ts_path = dir.join(format!("{id}.ts"));
    let mp4_path = dir.join(format!("{id}.mp4"));
    fs::write(&ts_path, vec![0x47u8; 4096]).unwrap();
    fs::write(&mp4_path, make_test_mp4_bytes(70_000)).unwrap();

    let marker = dir.join("conv.marker");
    let converter = dir.join("conv.sh");
    write_executable(
        &converter,
        &format!("#!/bin/sh\ntouch \"{}\"\nexit 1\n", marker.display()),
    );
    let ffprobe = dir.join("ffprobe");
    write_executable(
        &ffprobe,
        "#!/bin/sh\necho '{\"format\":{\"duration\":\"20.0\"},\"streams\":[{\"codec_type\":\"video\"}]}'\n",
    );

    let index = format!(
        "{{\"version\":1,\"updated_at\":1700000000,\"recordings\":[{{\"id\":\"{id}\",\"band\":\"isdb-t\",\"freq_hz\":527142000,\"service_id\":1048,\"event_id\":101,\"title\":\"T5 Adopt\",\"service_name\":\"MX1\",\"start\":1700000000,\"end\":1700000600,\"state\":\"conversion_failed\",\"reason\":\"previous fail\",\"ts_path\":\"{}\",\"mp4_path\":null,\"ts_bytes\":4096,\"mp4_bytes\":0,\"created_at\":1700000000,\"started_at\":1700000000,\"finished_at\":1700000600,\"late\":false,\"source\":\"push\",\"cm_policy\":\"keep\"}}]}}",
        ts_path.display()
    );
    let mut server = Server::start_with_recording_index(
        &[
            "--no-init",
            "--hls",
            "off",
            "--recordings-dir",
            dir.to_str().unwrap(),
            "--record-cmd",
            converter.to_str().unwrap(),
        ],
        None,
        index,
    );

    let resp = post_json(server.addr, &format!("/api/recordings/{id}/retry"), "");
    assert_eq!(resp.status, 202, "{}", resp.body);

    let list = wait_for_recording_state(server.addr, &["ready"], 15);
    assert!(!marker.exists(), "converter must NOT run on adoption");
    assert!(!ts_path.exists(), "TS must be removed after adoption");
    assert!(mp4_path.exists(), "MP4 must remain");
    assert!(list.contains("\"mp4_bytes\":70000"), "{list}");
    assert!(list.contains("\"verify\":\"ffprobe\""), "{list}");
    assert!(list.contains("\"reason\":null"), "{list}");

    let _ = server.terminate();
    server.cleanup();
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn t5_retry_refuses_unverified_mp4_and_keeps_both_files() {
    let dir = env::temp_dir().join(format!("xit-t5-3c-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();

    let id = "t5-badmp4-1";
    let ts_path = dir.join(format!("{id}.ts"));
    let mp4_path = dir.join(format!("{id}.mp4"));
    fs::write(&ts_path, vec![0x47u8; 4096]).unwrap();
    fs::write(&mp4_path, make_test_mp4_bytes(70_000)).unwrap();

    let marker = dir.join("conv.marker");
    let converter = dir.join("conv.sh");
    write_executable(
        &converter,
        &format!("#!/bin/sh\ntouch \"{}\"\nexit 1\n", marker.display()),
    );
    // Return 20.0s for .ts and 99.0s for .mp4
    let ffprobe = dir.join("ffprobe");
    write_executable(
        &ffprobe,
        "#!/bin/sh\nfor last; do :; done\ncase \"$last\" in\n  *.mp4) echo '{\"format\":{\"duration\":\"99.0\"},\"streams\":[{\"codec_type\":\"video\"}]}' ;;\n  *) echo '{\"format\":{\"duration\":\"20.0\"},\"streams\":[{\"codec_type\":\"video\"}]}' ;;\nesac\n",
    );

    let index = format!(
        "{{\"version\":1,\"updated_at\":1700000000,\"recordings\":[{{\"id\":\"{id}\",\"band\":\"isdb-t\",\"freq_hz\":527142000,\"service_id\":1048,\"event_id\":101,\"title\":\"T5 BadMp4\",\"service_name\":\"MX1\",\"start\":1700000000,\"end\":1700000600,\"state\":\"conversion_failed\",\"reason\":\"previous fail\",\"ts_path\":\"{}\",\"mp4_path\":null,\"ts_bytes\":4096,\"mp4_bytes\":0,\"created_at\":1700000000,\"started_at\":1700000000,\"finished_at\":1700000600,\"late\":false,\"source\":\"push\",\"cm_policy\":\"keep\"}}]}}",
        ts_path.display()
    );
    let mut server = Server::start_with_recording_index(
        &[
            "--no-init",
            "--hls",
            "off",
            "--recordings-dir",
            dir.to_str().unwrap(),
            "--record-cmd",
            converter.to_str().unwrap(),
        ],
        None,
        index,
    );

    let resp = post_json(server.addr, &format!("/api/recordings/{id}/retry"), "{}");
    assert_eq!(resp.status, 202, "{}", resp.body);

    let list = wait_for_recording_state(server.addr, &["conversion_failed"], 15);
    assert!(!marker.exists(), "converter must NOT run when adoption refuses");
    assert!(ts_path.exists(), "TS must be kept");
    assert!(mp4_path.exists(), "unverified MP4 must be kept");
    assert!(list.contains("did not verify"), "{list}");
    assert_eq!(list.matches(&format!("\"id\":\"{id}\"")).count(), 1);

    let _ = server.terminate();
    server.cleanup();
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn t5_retry_refusals_and_idempotency() {
    let dir = env::temp_dir().join(format!("xit-t5-3d-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();

    let ts_intr = dir.join("s-intr.ts");
    fs::write(&ts_intr, vec![0x47u8; 1024]).unwrap();

    let converter = dir.join("slow-conv.sh");
    write_executable(&converter, "#!/bin/sh\nsleep 10\n");

    let ts_conv = dir.join("s-conv.ts");
    fs::write(&ts_conv, vec![0x47u8; 1024]).unwrap();

    let entry = |id: &str, state: &str, ts: Option<&str>| -> String {
        let ts_json = ts.map(|p| format!("\"{p}\"")).unwrap_or_else(|| "null".to_string());
        format!(
            "{{\"id\":\"{id}\",\"band\":\"isdb-t\",\"freq_hz\":527142000,\"service_id\":1048,\"event_id\":101,\"title\":\"{id}\",\"service_name\":\"MX1\",\"start\":1700000000,\"end\":1700000600,\"state\":\"{state}\",\"ts_path\":{ts_json},\"mp4_path\":null,\"ts_bytes\":1024,\"mp4_bytes\":0,\"created_at\":1700000000,\"source\":\"push\",\"cm_policy\":\"keep\"}}"
        )
    };
    let entries = [
        entry("s-conv", "recorded", Some(ts_conv.to_str().unwrap())),
        entry("s-ready", "ready", None),
        entry("s-res", "reserved", None),
        entry("s-conf", "conflict", None),
        entry("s-miss", "missed", None),
        entry("s-full", "disk_full", None),
        entry("s-nots", "conversion_failed", None),
        entry("s-intr", "interrupted", Some(ts_intr.to_str().unwrap())),
    ];
    let index = format!("{{\"version\":1,\"updated_at\":1700000000,\"recordings\":[{}]}}", entries.join(","));

    let mut server = Server::start_with_recording_index(
        &[
            "--no-init",
            "--hls",
            "off",
            "--recordings-dir",
            dir.to_str().unwrap(),
            "--record-cmd",
            converter.to_str().unwrap(),
        ],
        None,
        index,
    );

    // Wait for s-conv to enter `converting`
    let _ = wait_for_recording_state(server.addr, &["converting"], 10);

    // Create live `recording` entry via push/start
    let ps = post_json(
        server.addr,
        "/api/recordings/push/start",
        "{\"id\":\"s-rec\",\"title\":\"Live Rec\",\"service_name\":\"MX1\",\"cm_policy\":\"keep\"}",
    );
    assert_eq!(ps.status, 201, "{}", ps.body);

    let cases = [
        ("s-ready", 409, "already_ready"),
        ("s-rec", 409, "recording_active"),
        ("s-conv", 409, "conversion_active"),
        ("s-res", 409, "not_retryable"),
        ("s-conf", 409, "not_retryable"),
        ("s-miss", 409, "not_retryable"),
        ("s-full", 409, "not_retryable"),
        ("s-nots", 409, "ts_missing"),
        ("unknown-id", 404, "not_found"),
        ("bad!id", 400, "bad_request"),
        ("..", 400, "bad_request"),
    ];
    for (id, status, code) in cases {
        let r = post_json(server.addr, &format!("/api/recordings/{id}/retry"), "{}");
        assert_eq!(r.status, status, "for {id}: {}", r.body);
        assert!(r.body.contains(code), "for {id}: {}", r.body);
    }

    // s-intr succeeds 202, second POST returns 409 already_queued (or conversion_active)
    let r1 = post_json(server.addr, "/api/recordings/s-intr/retry", "{}");
    assert_eq!(r1.status, 202, "{}", r1.body);
    let r2 = post_json(server.addr, "/api/recordings/s-intr/retry", "{}");
    assert_eq!(r2.status, 409, "{}", r2.body);
    assert!(
        r2.body.contains("already_queued") || r2.body.contains("conversion_active"),
        "{}",
        r2.body
    );

    let list = get(server.addr, "/api/recordings").body;
    assert_eq!(list.matches("\"id\":\"s-intr\"").count(), 1, "{list}");

    let _ = server.terminate();
    server.cleanup();
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn t5_f5_delete_logs_unlink_error_and_ignores_tcp_stub() {
    let dir = env::temp_dir().join(format!("xit-t5-3e-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    let locked_dir = dir.join("locked");
    fs::create_dir_all(&locked_dir).unwrap();
    let locked_ts = locked_dir.join("f5-err.ts");
    fs::write(&locked_ts, b"data").unwrap();

    let index = format!(
        "{{\"version\":1,\"updated_at\":1700000000,\"recordings\":[{{\"id\":\"f5-err\",\"band\":\"isdb-t\",\"freq_hz\":527142000,\"service_id\":1048,\"event_id\":101,\"title\":\"F5 Err\",\"service_name\":\"MX1\",\"start\":1700000000,\"end\":1700000600,\"state\":\"conversion_failed\",\"ts_path\":\"{}\",\"mp4_path\":null,\"ts_bytes\":4,\"mp4_bytes\":0,\"created_at\":1700000000,\"source\":\"push\",\"cm_policy\":\"keep\"}},{{\"id\":\"f5-tcp\",\"band\":\"isdb-t\",\"freq_hz\":527142000,\"service_id\":1048,\"event_id\":102,\"title\":\"F5 Tcp\",\"service_name\":\"MX1\",\"start\":1700000600,\"end\":1700001200,\"state\":\"recorded\",\"ts_path\":\"tcp://192.0.2.10:9100/f5-tcp.ts\",\"mp4_path\":null,\"ts_bytes\":0,\"mp4_bytes\":0,\"created_at\":1700000000,\"source\":\"capture\",\"cm_policy\":\"keep\"}}]}}",
        locked_ts.display()
    );
    let mut server = Server::start_with_recording_index(&["--no-init", "--hls", "off"], None, index);
    let log_path = server.log_path.clone();

    let is_root = Command::new("id")
        .arg("-u")
        .output()
        .ok()
        .is_some_and(|o| String::from_utf8_lossy(&o.stdout).trim() == "0");

    if !is_root {
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt as _;
            fs::set_permissions(&locked_dir, fs::Permissions::from_mode(0o555)).unwrap();
        }
        let d1 = delete_req(server.addr, "/api/recordings?id=f5-err");
        assert_eq!(d1.status, 200, "{}", d1.body);
        assert!(d1.body.contains("\"deleted\":true"), "{}", d1.body);
        assert!(!d1.body.contains("f5-err.ts"), "{}", d1.body);
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt as _;
            let _ = fs::set_permissions(&locked_dir, fs::Permissions::from_mode(0o755));
        }
    }

    let d2 = delete_req(server.addr, "/api/recordings?id=f5-tcp");
    assert_eq!(d2.status, 200, "{}", d2.body);
    assert!(d2.body.contains("\"deleted\":true"), "{}", d2.body);

    let _ = server.terminate();
    let log_text = fs::read_to_string(&log_path).unwrap_or_default();
    if !is_root {
        assert!(log_text.contains("failed to unlink"), "{log_text}");
        assert!(
            log_text.contains(&locked_ts.display().to_string()),
            "{log_text}"
        );
    }
    assert!(!log_text.contains("tcp://"), "{log_text}");
    server.cleanup();
    let _ = fs::remove_dir_all(&dir);
}

fn t6_now_unix() -> u64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0)
}

fn t6_scan_store_json(mux_count: usize) -> String {
    let mut rows = String::new();
    for idx in 0..mux_count {
        if idx > 0 {
            rows.push(',');
        }
        let freq_hz = 473_142_000u64 + (idx as u64) * 6_000_000;
        let ch = 13 + idx;
        rows.push_str(&format!(
            "{{\"channel\":{ch},\"label\":\"ch{ch}\",\"freq_hz\":{freq_hz},\"lock\":\"locked\",\"agc\":100,\"acquire_ms\":10,\"services\":[]}}"
        ));
    }
    format!(
        "{{\"version\":1,\"targets\":{{\"terrestrial\":{{\"scanned_at\":1700000000,\"listings_refreshed_at\":null,\"results\":[{rows}]}}}}}}"
    )
}

fn t6_wait_for_status<F>(addr: SocketAddr, timeout: Duration, pred: F) -> String
where
    F: Fn(&str) -> bool,
{
    let deadline = Instant::now() + timeout;
    loop {
        let body = get(addr, "/api/status").body;
        if pred(&body) {
            return body;
        }
        assert!(Instant::now() < deadline, "timed out waiting for status; last={body}");
        thread::sleep(Duration::from_millis(50));
    }
}

#[test]
fn t6_a_idle_cadence_completes_and_persists_last_auto_refresh() {
    let dir = env::temp_dir().join(format!("xit-t6-a-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();
    let scan_path = dir.join("scan.json");
    let guide_path = dir.join("guide.json");
    fs::write(&scan_path, t6_scan_store_json(1)).unwrap();

    let mut server = Server::start(&[
        "--scan-store",
        scan_path.to_str().unwrap(),
        "--guide-store",
        guide_path.to_str().unwrap(),
        "--guide-refresh-secs",
        "300",
        "--guide-boot-grace-secs",
        "0",
        "--guide-dwell-secs",
        "1",
        "--hls",
        "off",
    ]);

    let status = t6_wait_for_status(server.addr, Duration::from_secs(10), |b| {
        b.contains("\"last_outcome\":\"ok\"")
    });
    assert!(status.contains("\"running\":false"), "{status}");
    assert!(!status.contains("\"last_auto_refresh\":null"), "{status}");

    let guide_disk = fs::read_to_string(&guide_path).expect("guide persisted");
    assert!(guide_disk.contains("\"last_auto_refresh\":"), "{guide_disk}");

    let _ = server.terminate();
    server.cleanup();
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn t6_b_cadence_skips_when_viewer_connected() {
    let dir = env::temp_dir().join(format!("xit-t6-b-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();
    let scan_path = dir.join("scan.json");
    fs::write(&scan_path, t6_scan_store_json(1)).unwrap();

    let mut server = Server::start(&[
        "--scan-store",
        scan_path.to_str().unwrap(),
        "--guide-refresh-secs",
        "300",
        "--guide-boot-grace-secs",
        "1",
        "--guide-dwell-secs",
        "1",
        "--hls",
        "off",
    ]);

    let t = post(server.addr, "/api/tune?band=isdb-t&freq_hz=473142000");
    assert_eq!(t.status, 200, "{}", t.body);
    let s = post(server.addr, "/api/stream?action=start");
    assert_eq!(s.status, 200, "{}", s.body);
    let (stop, handle) = attach_stream(server.addr);
    t6_wait_for_status(server.addr, Duration::from_secs(3), |b| {
        b.contains("\"clients\":1")
    });
    thread::sleep(Duration::from_millis(2200));
    let status = get(server.addr, "/api/status").body;
    assert!(status.contains("\"running\":false"), "{status}");
    assert!(status.contains("\"last_auto_refresh\":null"), "{status}");

    stop.store(true, std::sync::atomic::Ordering::Relaxed);
    let _ = handle.join();
    let _ = server.terminate();
    server.cleanup();
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn t6_c_cadence_skips_when_reservation_within_lead() {
    let dir = env::temp_dir().join(format!("xit-t6-c-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();
    let scan_path = dir.join("scan.json");
    fs::write(&scan_path, t6_scan_store_json(1)).unwrap();

    let now = t6_now_unix();
    let rec_index = format!(
        "{{\"version\":1,\"updated_at\":{now},\"recordings\":[{{\"id\":\"t6-lead\",\"band\":\"isdb-t\",\"freq_hz\":473142000,\"service_id\":1024,\"event_id\":1,\"title\":\"Soon\",\"service_name\":\"NHK\",\"start\":{},\"end\":{},\"state\":\"reserved\",\"ts_path\":\"\",\"mp4_path\":null,\"ts_bytes\":0,\"mp4_bytes\":0,\"created_at\":{now},\"source\":\"capture\",\"cm_policy\":\"keep\"}}]}}",
        now + 300,
        now + 900
    );
    let mut server = Server::start_with_recording_index(
        &[
            "--scan-store",
            scan_path.to_str().unwrap(),
            "--guide-refresh-secs",
            "300",
            "--guide-boot-grace-secs",
            "0",
            "--guide-lead-secs",
            "900",
            "--guide-dwell-secs",
            "1",
            "--hls",
            "off",
        ],
        None,
        rec_index,
    );

    thread::sleep(Duration::from_millis(1800));
    let status = get(server.addr, "/api/status").body;
    assert!(status.contains("\"running\":false"), "{status}");
    assert!(status.contains("\"last_auto_refresh\":null"), "{status}");

    let _ = server.terminate();
    server.cleanup();
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn t6_d_cadence_preempted_by_viewer_tune_under_2s() {
    let dir = env::temp_dir().join(format!("xit-t6-d-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();
    let scan_path = dir.join("scan.json");
    fs::write(&scan_path, t6_scan_store_json(4)).unwrap();

    let mut server = Server::start(&[
        "--scan-store",
        scan_path.to_str().unwrap(),
        "--guide-refresh-secs",
        "300",
        "--guide-boot-grace-secs",
        "0",
        "--guide-dwell-secs",
        "5",
        "--hls",
        "off",
    ]);

    t6_wait_for_status(server.addr, Duration::from_secs(5), |b| {
        b.contains("\"running\":true")
    });

    let t0 = Instant::now();
    let tune = post(server.addr, "/api/tune?band=isdb-t&freq_hz=473142000");
    let elapsed = t0.elapsed();
    assert_eq!(tune.status, 200, "viewer tune must not 409: {}", tune.body);
    assert!(
        elapsed < Duration::from_millis(2000),
        "preemption took {:?}",
        elapsed
    );

    let status = t6_wait_for_status(server.addr, Duration::from_secs(3), |b| {
        b.contains("\"running\":false")
    });
    assert!(status.contains("\"last_preempt_reason\":\"viewer\""), "{status}");

    let _ = server.terminate();
    server.cleanup();
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn t6_e_cadence_preempted_by_due_recording_under_2s() {
    let dir = env::temp_dir().join(format!("xit-t6-e-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();
    let scan_path = dir.join("scan.json");
    fs::write(&scan_path, t6_scan_store_json(4)).unwrap();

    let now = t6_now_unix();
    let guide_seed = format!(
        "{{\"version\":1,\"updated_at\":{now},\"coverage\":[{{\"band\":\"isdb-t\",\"freq_hz\":473142000,\"service_id\":1024,\"last_seen\":{now},\"first_start\":{now},\"last_start\":{}}}],\"events\":[{{\"band\":\"isdb-t\",\"freq_hz\":473142000,\"service_id\":1024,\"event_id\":99,\"start\":{},\"duration\":60,\"title\":\"DueNow\",\"desc\":\"\",\"desc_long\":\"\",\"genre\":null}}]}}",
        now + 60,
        now + 1
    );
    let mut server = Server::start_with_guide(
        &[
            "--scan-store",
            scan_path.to_str().unwrap(),
            "--guide-refresh-secs",
            "300",
            "--guide-boot-grace-secs",
            "0",
            "--guide-lead-secs",
            "900",
            "--guide-dwell-secs",
            "5",
            "--hls",
            "off",
        ],
        Some(guide_seed),
    );

    t6_wait_for_status(server.addr, Duration::from_secs(5), |b| {
        b.contains("\"running\":true")
    });

    let t0 = Instant::now();
    let res = post_json(
        server.addr,
        "/api/recordings",
        &format!(
            "{{\"band\":\"isdb-t\",\"freq_hz\":473142000,\"service_id\":1024,\"event_id\":99,\"start\":{}}}",
            now + 1
        ),
    );
    assert_eq!(res.status, 201, "{}", res.body);

    let status = t6_wait_for_status(server.addr, Duration::from_millis(2000), |b| {
        b.contains("\"last_preempt_reason\":\"recording\"") && b.contains("\"running\":false")
    });
    let elapsed = t0.elapsed();
    assert!(
        elapsed < Duration::from_millis(2000),
        "recording preemption took {:?}",
        elapsed
    );
    assert!(status.contains("\"last_preempt_reason\":\"recording\""), "{status}");

    let _ = server.terminate();
    server.cleanup();
    let _ = fs::remove_dir_all(&dir);
}
