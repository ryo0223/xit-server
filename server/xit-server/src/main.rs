//! `xit-server` — the Step 2 control server (M4).
//!
//! The binary parses the CLI, starts the device actor, wires the streaming hub
//! between the actor and the connection threads, and serves the control API, the
//! browser page and the chunked TS stream until SIGINT or SIGTERM.

mod api;
mod cmdet;
mod cminc;
mod device;
mod guide;
mod hls;
mod http;
mod json;
mod pids;
mod recordings;
mod scan;
mod settings;
mod state;
mod stream;
mod thumbs;
mod ui;

use std::io::{self, Write};
use std::net::{SocketAddr, TcpListener};
use std::process::ExitCode;
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};

/// Default loopback listener (`PLAN-STEP2.md` section 5.6).
const DEFAULT_LISTEN: &str = "127.0.0.1:8077";
/// Default ring capacity: 4 MiB rounded down to whole packets (NOTES section 13).
const DEFAULT_RING_BYTES: u64 = 4_194_280;
/// Smallest ring the FFI accepts (one TS packet).
const MIN_RING_BYTES: u64 = 188;
/// Largest ring the FFI accepts (64 MiB before packet rounding).
const MAX_RING_BYTES: u64 = 64 * 1024 * 1024;
/// Bytes in one MPEG-TS packet.
const PACKET_SIZE: u64 = 188;
/// Concurrent connection threads (`PLAN-STEP2.md` section 7.1 budget).
const MAX_CLIENTS: usize = 8;
/// 188 x 1024 bytes per stream read (`PLAN-STEP2.md` section 5.4).
const READ_CHUNK: usize = 192_512;
/// Connection-thread stack budget.
const HTTP_STACK_BYTES: usize = 512 * 1024;
/// Accept-loop poll interval; bounds shutdown latency (S17 asks for 2 s) and
/// the delay between a streaming client connecting and being registered.
const ACCEPT_POLL: Duration = Duration::from_millis(5);
/// How long shutdown waits for streaming writers to finish their responses
/// (`BRIEF-STEP2-M4.md`, the shutdown pin).
const STREAM_DRAIN: Duration = Duration::from_millis(500);
/// The largest fake transfer the C FFI accepts (`XIT_FFI_FAKE_BUF_MAX`).
const FAKE_BUFFER_SIZE_MAX: u32 = 153_408;
/// [FIX4] The largest fake per-channel scan pause the C ABI accepts
/// (`XIT_FFI_SCAN_DELAY_MAX_MS`).
const FAKE_SCAN_MS_MAX: u32 = 3000;

/// The parsed command line.
struct Cli {
    backend: device::Backend,
    listen: SocketAddr,
    fake_buffers: Option<u64>,
    fake_buffer_size: Option<u32>,
    fake_bps: Option<u64>,
    /// [FIX4] Fake-only scan fixtures: a per-channel pause (so an HTTP client
    /// can observe a running scan) and a one-shot channel failure.
    fake_scan_ms: Option<u32>,
    fake_scan_fail: Option<u32>,
    /// [INVESTIGATE] Fake-only: the next N stream stops answer a timeout, so
    /// the bounded teardown + context replacement can be exercised offline.
    fake_stop_fail: Option<u32>,
    /// [FIX5] Fake-only: the capture stream emits a generated PSI multiplex.
    fake_psi: bool,
    /// [FIX5] Fake-only: the scan's scripted lock-byte cycle.
    fake_lock_pat: Option<String>,
    /// [FIX5] The persisted scan store (Amendment 3).
    scan_store: String,
    /// [EPG] The persisted guide store (`--guide-store`).
    guide_store: String,
    /// [EPG] Where recording files live (`--recordings-dir`).
    recordings_dir: String,
    /// [PIPORT] Where live TS bytes go: `local` or `tcp://HOST:PORT`.
    record_sink: String,
    /// [PHASE3] Optional X390 HTTP ingest API (`http://HOST:PORT`) for push start/finish.
    record_api: Option<String>,
    /// [PHASE3-HARDEN] Enable boot + 60s periodic sweep for stranded push recordings.
    ingest_sweep: bool,
    /// [PHASE3-HARDEN] Hidden/test settle age in seconds (default 30).
    ingest_settle_secs: u64,
    /// [PHASE3-HARDEN] Hidden/test sweep interval in seconds (default 60).
    ingest_sweep_secs: u64,
    /// [EPG] The conversion command prefix (VAAPI ffmpeg by default).
    record_cmd: String,
    /// [T6] Idle-only automatic 8-day guide refresh interval in seconds (default 21600; 0 disables).
    guide_refresh_secs: u64,
    /// [T6] Reservation lead-time guard in seconds before a recording (default 900).
    guide_lead_secs: u64,
    /// [T6] Per-mux dwell ceiling in seconds during cadence refresh (default 12).
    guide_dwell_secs: u64,
    /// [T6] Boot grace period in seconds before first cadence eligibility (default 60).
    guide_boot_grace_secs: u64,
    /// [CMCUT] Optional external CM detector command; None = built-in ffmpeg
    /// detector over the recorded TS.
    cmdet_cmd: Option<String>,
    /// [HWENC] The persisted server settings; `None` puts the file beside the
    /// scan store.
    settings_store: Option<String>,
    /// External TS decoder command (`--decoder <command>`); None = pass through unchanged.
    decoder: Option<String>,
    /// [HLSOPT] `--hls on|off`: the HLS stage is optional. Off never spawns
    /// the transcoder and answers `/hls/*` with 404; on keeps today's gating
    /// on `--hls-cmd` (a server without an encoder command stays inert).
    hls: bool,
    /// [HLS] `--hls-cmd`: the encoder command prefix; None = no encoder.
    hls_cmd: Option<String>,
    /// [HLS] Stop the transcoder after this many seconds without a request.
    hls_idle_secs: u64,
    /// [HLS] Segments kept in the live window.
    hls_window: usize,
    /// [HLS] Requested segment length in seconds.
    hls_segment_secs: u32,
    /// [HLS] Parent directory for per-run work directories.
    hls_dir: Option<String>,
    run_init: bool,
    ring_bytes: Option<u64>,
    log_level: logging::Level,
    log_path: Option<String>,
}

impl Default for Cli {
    fn default() -> Self {
        Self {
            backend: device::Backend::Fake,
            listen: DEFAULT_LISTEN.parse().expect("the default listen address"),
            fake_buffers: None,
            fake_buffer_size: None,
            fake_bps: None,
            fake_scan_ms: None,
            fake_scan_fail: None,
            fake_stop_fail: None,
            fake_psi: false,
            fake_lock_pat: None,
            scan_store: "./xit-scan-results.json".to_string(),
            guide_store: "./xit-guide.json".to_string(),
            recordings_dir: "./xit-recordings".to_string(),
            record_sink: "local".to_string(),
            record_api: None,
            ingest_sweep: false,
            ingest_settle_secs: 30,
            ingest_sweep_secs: 60,
            record_cmd: "ffmpeg -hide_banner -loglevel error -y -vaapi_device /dev/dri/renderD128"
                .to_string(),
            guide_refresh_secs: 21_600,
            guide_lead_secs: 900,
            guide_dwell_secs: 12,
            guide_boot_grace_secs: 60,
            cmdet_cmd: None,
            settings_store: None,
            decoder: None,
            hls: true,
            hls_cmd: None,
            hls_idle_secs: hls::DEFAULT_IDLE_SECS,
            hls_window: hls::DEFAULT_WINDOW,
            hls_segment_secs: hls::DEFAULT_SEGMENT_SECS,
            hls_dir: None,
            run_init: true,
            ring_bytes: None,
            log_level: logging::Level::Info,
            log_path: None,
        }
    }
}

enum Parsed {
    Run(Box<Cli>),
    Help,
}

fn main() -> ExitCode {
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(code) => ExitCode::from(code),
    }
}

fn run() -> Result<(), u8> {
    let cli = match parse_args() {
        Ok(Parsed::Help) => {
            print_usage(&mut io::stdout());
            return Ok(());
        }
        Ok(Parsed::Run(cli)) => *cli,
        Err(message) => {
            eprintln!("xit-server: {message}");
            let _ = writeln!(io::stderr());
            print_usage(&mut io::stderr());
            return Err(2);
        }
    };
    let log = match logging::Log::open(cli.log_path.as_deref(), cli.log_level) {
        Ok(log) => log,
        Err(error) => {
            eprintln!("xit-server: cannot open the log file: {error}");
            return Err(1);
        }
    };
    // Publish the *resolved* capacity (clamped, packet-rounded), never the
    // raw request: the FFI reads this variable, and the status document and
    // the config line advertise the resolved value, so all three must agree
    // (GLM review of M3, finding main1-1).
    let ring_bytes = resolve_ring_bytes(cli.ring_bytes);
    std::env::set_var("XIT_FFI_RING_BYTES", ring_bytes.to_string());
    if let Err(error) = device::install_signal_handlers() {
        eprintln!("xit-server: cannot install the signal handlers: {error}");
        return Err(1);
    }
    // The fan-out hub lives between the actor (the only producer) and the
    // connection threads. Its per-client queue capacity is the effective ring
    // size: queue bytes x max_clients is the stated H4 budget (A4.5).
    let hub = Arc::new(stream::Hub::new(ring_bytes as usize));
    let store_path = std::path::PathBuf::from(&cli.scan_store);
    let store = match scan::Store::load_with_report(&store_path) {
        Ok((store, stats)) => {
            /* [GHOSTDEDUP] The live stores of the ghosted build heal here,
             * before the first request and with no rescan. */
            log.info(&format!(
                "scan store ghostdedup: {} duplicate service entr(ies) collapsed",
                stats.collapsed
            ));
            if stats.collapsed != 0 {
                if let Err(error) = store.save(&store_path) {
                    log.error(&format!(
                        "scan store {} could not persist the collapse: {error}",
                        store_path.display()
                    ));
                }
            }
            store
        }
        Err(error) => {
            log.error(&format!(
                "scan store {} is unusable; starting empty: {error}",
                store_path.display()
            ));
            scan::Store::new()
        }
    };
    for target in scan::TARGETS {
        if let Some(section) = store.section(target) {
            log.info(&format!(
                "scan store: {} has {} row(s), scanned_at={:?}",
                target.as_str(),
                section.results.len(),
                section.scanned_at
            ));
        }
    }
    // [EPG] The guide store and the recordings index are separate documents
    // with the scan store's failure rule: a corrupt file is a log line and an
    // empty store, never a startup failure.
    let guide_path = std::path::PathBuf::from(&cli.guide_store);
    /* [GHOSTDEDUP]/[GUIDE-SI-KEY] The scan store is already collapsed, so it
     * is the home identity map the guide load migration keys services by. */
    let guide_homes = store.guide_home_map();
    let guide_store = match guide::Store::load_with_homes(&guide_path, &guide_homes) {
        Ok((store, stats)) => {
            log.info(&format!(
                "guide store ghostdedup: {} event(s) moved to a home frequency, \
                 {} duplicate event(s) dropped, {} coverage record(s) collapsed",
                stats.events_moved, stats.events_dropped, stats.coverage_collapsed
            ));
            log.info(&format!(
                "guide store migration: {} event(s) re-keyed to (onid,tsid,service), \
                 {} service(s) re-keyed, {} duplicate event(s) merged, \
                 {} legacy last_seen defaulted to the load time, \
                 {} service(s) expired at load ({} event(s) removed)",
                stats.events_rekeyed,
                stats.services_rekeyed,
                stats.events_merged,
                stats.last_seen_initialized,
                stats.services_expired,
                stats.events_expired
            ));
            if stats.changed() {
                if let Err(error) = store.save(&guide_path) {
                    log.error(&format!(
                        "guide store {} could not persist the migration: {error}",
                        guide_path.display()
                    ));
                }
            }
            store
        }
        Err(error) => {
            log.error(&format!(
                "guide store {} is unusable; starting empty: {error}",
                guide_path.display()
            ));
            guide::Store::new()
        }
    };
    let recordings_dir = std::path::PathBuf::from(&cli.recordings_dir);
    if let Err(error) = std::fs::create_dir_all(&recordings_dir) {
        eprintln!(
            "xit-server: cannot create {}: {error}",
            recordings_dir.display()
        );
        return Err(1);
    }
    let record_sink = match recordings::SinkSpec::parse(&cli.record_sink) {
        Ok(sink) => sink,
        Err(error) => {
            eprintln!("xit-server: {error}");
            return Err(2);
        }
    };
    let record_api = match cli.record_api.as_deref() {
        Some(raw) => match recordings::parse_record_api(raw) {
            Ok(url) => Some(url),
            Err(error) => {
                eprintln!("xit-server: {error}");
                return Err(2);
            }
        },
        None => None,
    };
    if !record_sink.is_local() && record_api.is_none() {
        log.info(
            "warning: recordings will land on the receiver without registration; the X390 ingest sweep will adopt them without metadata",
        );
    }
    let recordings_index = recordings::index_path_beside(&guide_path);
    let recordings_store = match recordings::Store::load(&recordings_index) {
        Ok(store) => store,
        Err(error) => {
            log.error(&format!(
                "recordings index {} is unusable; starting empty: {error}",
                recordings_index.display()
            ));
            recordings::Store::new()
        }
    };
    log.info(&format!(
        "guide: {} event(s), store {}; recordings: {} entr(ies), dir {}, sink {}",
        guide_store.event_count(),
        guide_path.display(),
        recordings_store.entries.len(),
        recordings_dir.display(),
        record_sink.describe()
    ));
    /* [GHOSTDEDUP] Presentation dedupe is a pure projection, so an existing
     * store needs no rewrite; log what the first guide window would collapse. */
    {
        let columns = guide::all_columns(&store, &guide_store);
        let now = scan::now_unix();
        let keep = guide::mirrored_columns(&guide_store, &columns, now, now + guide::HORIZON_SECS);
        let collapsed = keep.iter().filter(|keep| !**keep).count();
        log.info(&format!(
            "guide columns: {} service column(s), {} mirrored sub-service column(s) \
             collapsed",
            columns.len(),
            collapsed
        ));
    }

    // [HWENC] The persisted settings sit beside the scan store unless the
    // operator names another file. A missing file means the defaults; a
    // corrupt one is logged and replaced in memory, never a startup failure.
    let settings_path = match cli.settings_store.as_deref() {
        Some(path) => std::path::PathBuf::from(path),
        None => settings::path_beside(&store_path),
    };
    let saved_settings = match settings::Settings::load(&settings_path) {
        Ok(settings) => settings,
        Err(error) => {
            log.error(&format!(
                "settings {} are unusable; using the defaults: {error}",
                settings_path.display()
            ));
            settings::Settings::default()
        }
    };
    log.info(&format!(
        "settings: {} hls_encoder={}",
        settings_path.display(),
        saved_settings.hls_encoder.as_str()
    ));
    let hls_words = match cli.hls_cmd.as_deref() {
        Some(text) => {
            let words = hls::split_command(text);
            if words.is_empty() {
                eprintln!("xit-server: --hls-cmd needs an encoder command");
                return Err(2);
            }
            Some(words)
        }
        None => None,
    };
    let hls = Arc::new(hls::Hls::new(
        hls::Config {
            enabled: cli.hls,
            cmd: hls_words.clone(),
            idle: Duration::from_secs(cli.hls_idle_secs),
            window: cli.hls_window,
            segment_secs: cli.hls_segment_secs,
            pid_wait: hls::DEFAULT_PID_WAIT,
            dir: cli.hls_dir.as_ref().map(std::path::PathBuf::from),
        },
        saved_settings.hls_encoder,
        Some(settings_path),
    ));
    let shared = Arc::new(
        state::Shared::new(
            cli.backend.abi_name(),
            MAX_CLIENTS,
            ring_bytes,
            READ_CHUNK,
            Arc::clone(&hub),
            store,
            cli.scan_store.clone(),
            guide_store,
            cli.guide_store.clone(),
            recordings_store,
            recordings_dir.clone(),
        )
        .with_record_sink(record_sink.clone())
        .with_record_tools(
            cli.record_cmd.clone(),
            recordings::ffprobe_for(&cli.record_cmd),
        )
        .with_ingest_sweep(cli.ingest_sweep)
        .with_ingest_sweep_timings(
            std::time::Duration::from_secs(cli.ingest_settle_secs),
            std::time::Duration::from_secs(cli.ingest_sweep_secs),
        ),
    );
    let path = match cli.backend {
        device::Backend::Fake => fake_path(
            cli.fake_buffers,
            cli.fake_buffer_size,
            cli.fake_bps,
            cli.fake_scan_ms,
            cli.fake_scan_fail,
            cli.fake_stop_fail,
            cli.fake_psi,
            cli.fake_lock_pat.as_deref(),
        ),
        device::Backend::Libusb => None,
    };
    let config = device::DeviceConfig {
        backend: cli.backend,
        path: path.clone(),
        run_init: cli.run_init,
        stream_urb_size: stream_urb_size(cli.backend, cli.fake_buffer_size),
        stream_urb_count: stream_urb_count(cli.backend),
        read_chunk: READ_CHUNK,
        decoder: cli.decoder.clone(),
        // [ENRICH] The still grabber reuses the HLS encoder binary when one was
        // given; the stills live beside the scan store.
        thumbs: thumbs::Grabber::new(hls_words.as_deref(), thumbs::dir_beside(&store_path)),
        // [EPG] Timer recording: file home, conversion prefix and probe.
        recordings_dir: recordings_dir.clone(),
        record_sink: record_sink.clone(),
        record_api,
        record_cmd: cli.record_cmd.clone(),
        cmdet_cmd: cli.cmdet_cmd.clone(),
        ffprobe: recordings::ffprobe_for(&cli.record_cmd),
        guide_refresh_secs: cli.guide_refresh_secs,
        guide_lead_secs: cli.guide_lead_secs,
        guide_dwell_secs: cli.guide_dwell_secs,
        guide_boot_grace_secs: cli.guide_boot_grace_secs,
    };
    let opened = device::spawn(config, Arc::clone(&shared), Arc::clone(&hub), log.clone());
    if cli.ingest_sweep {
        state::spawn_ingest_sweep(&shared, &log);
    }
    let mut actor = match opened {
        Ok(actor) => actor,
        Err(failure) => {
            log.error(&format!("open failed: {}", failure.message));
            if failure.message.contains("was not built into this binary") {
                eprintln!(
                    "--real/--backend libusb needs the Linux libusb backend, which was not built"
                );
                return Err(2);
            }
            eprintln!("open failed: {}", failure.message);
            return Err(1);
        }
    };
    log.info(&format!(
        "device opened: backend={}",
        cli.backend.abi_name()
    ));
    let listener = match http::bind(cli.listen) {
        Ok(listener) => listener,
        Err(error) => {
            eprintln!("xit-server: cannot listen on {}: {error}", cli.listen);
            log.error(&format!("cannot listen on {}: {error}", cli.listen));
            return Err(1);
        }
    };
    let address = listener.local_addr().unwrap_or(cli.listen);
    log.info(&format!(
        "listening on http://{address} backend={}",
        cli.backend.abi_name()
    ));
    let mut config_line = format!(
        "config backend={} listen={address} log_level={} ring_bytes={ring_bytes} no_init={} scan_store={} settings_store={} guide_store={} recordings_dir={} decoder={}",
        cli.backend.abi_name(),
        cli.log_level.as_str(),
        !cli.run_init,
        cli.scan_store,
        cli.settings_store.as_deref().unwrap_or("beside-scan-store"),
        cli.guide_store,
        cli.recordings_dir,
        cli.decoder.as_deref().unwrap_or("off")
    );
    if let (device::Backend::Fake, Some(fake_path)) = (cli.backend, path.as_deref()) {
        config_line.push_str(&format!(" fake_path={fake_path}"));
    }
    log.debug(&config_line);
    let api = Arc::new(api::Api {
        state: Arc::clone(&shared),
        device: actor.client(),
        hub: Arc::clone(&hub),
        hls: Arc::clone(&hls),
        read_chunk: READ_CHUNK,
        log: log.clone(),
    });
    // The HLS waiting state must not depend on a client retry: the watcher
    // leaves it as soon as the decoder gate names a decodable programme.
    let mut gate_watcher = hls::spawn_gate_watcher(
        Arc::clone(&hls),
        Arc::clone(&hub),
        Arc::clone(&shared),
        log.clone(),
    );
    accept_loop(&listener, &api);
    drop(listener);
    // The watcher can hold a hub client and call `ensure_running`; stop it
    // before the actor and the HLS stage wind down.
    gate_watcher.stop();
    log.info("shutdown requested; stopping the device actor");
    actor.shutdown();
    // The HLS worker is a hub client: stop it before waiting for the hub to go
    // idle, so a transcoder cannot hold the drain open or outlive the process.
    hls.shutdown();
    // Let the streaming writers finish their responses before the process
    // leaves: the actor ended the stream, so each writer writes the terminating
    // chunk and leaves the hub (`BRIEF-STEP2-M4.md`, the shutdown pin).
    hub.wait_until_idle(Instant::now() + STREAM_DRAIN);
    log.info("shutdown complete");
    Ok(())
}

fn parse_args() -> Result<Parsed, String> {
    let mut cli = Cli::default();
    let mut arguments = std::env::args().skip(1);
    while let Some(argument) = arguments.next() {
        match argument.as_str() {
            "--help" | "-h" => return Ok(Parsed::Help),
            "--real" => cli.backend = device::Backend::Libusb,
            "--no-init" => cli.run_init = false,
            "--backend" => {
                let value = next_value(&mut arguments, "--backend")?;
                cli.backend = parse_backend(&value)?;
            }
            "--listen" => {
                let value = next_value(&mut arguments, "--listen")?;
                cli.listen = parse_listen(&value)?;
            }
            "--fake-buffers" => {
                let value = next_value(&mut arguments, "--fake-buffers")?;
                cli.fake_buffers = Some(parse_number(&value, "--fake-buffers")?);
            }
            "--fake-buffer-size" => {
                let value = next_value(&mut arguments, "--fake-buffer-size")?;
                let size: u32 = parse_number(&value, "--fake-buffer-size")?;
                if size == 0 || size > FAKE_BUFFER_SIZE_MAX {
                    let maximum = FAKE_BUFFER_SIZE_MAX;
                    return Err(format!("--fake-buffer-size must be 1..={maximum}"));
                }
                cli.fake_buffer_size = Some(size);
            }
            "--fake-bps" => {
                let value = next_value(&mut arguments, "--fake-bps")?;
                cli.fake_bps = Some(parse_number(&value, "--fake-bps")?);
            }
            "--fake-scan-ms" => {
                let value = next_value(&mut arguments, "--fake-scan-ms")?;
                let ms: u32 = parse_number(&value, "--fake-scan-ms")?;
                // The C ABI's fake `scanms=` bound; a larger value would make
                // one scan-channel job outlive its own timeout.
                if ms > FAKE_SCAN_MS_MAX {
                    return Err(format!("--fake-scan-ms must be 0..={FAKE_SCAN_MS_MAX}"));
                }
                cli.fake_scan_ms = Some(ms);
            }
            "--fake-scan-fail" => {
                let value = next_value(&mut arguments, "--fake-scan-fail")?;
                cli.fake_scan_fail = Some(parse_number(&value, "--fake-scan-fail")?);
            }
            "--fake-stop-fail" => {
                let value = next_value(&mut arguments, "--fake-stop-fail")?;
                cli.fake_stop_fail = Some(parse_number(&value, "--fake-stop-fail")?);
            }
            "--fake-psi" => cli.fake_psi = true,
            "--decoder" => {
                let value = next_value(&mut arguments, "--decoder")?;
                if value.trim().is_empty() {
                    return Err("--decoder needs a command".to_string());
                }
                cli.decoder = Some(value);
            }
            "--hls" => {
                let value = next_value(&mut arguments, "--hls")?;
                match value.as_str() {
                    "on" => cli.hls = true,
                    "off" => cli.hls = false,
                    _ => return Err(format!("--hls must be on or off (got {value})")),
                }
            }
            "--hls-cmd" => {
                let value = next_value(&mut arguments, "--hls-cmd")?;
                if value.trim().is_empty() {
                    return Err("--hls-cmd needs an encoder command".to_string());
                }
                cli.hls_cmd = Some(value);
            }
            "--hls-idle-secs" => {
                let value = next_value(&mut arguments, "--hls-idle-secs")?;
                let seconds: u64 = parse_number(&value, "--hls-idle-secs")?;
                if !(1..=3600).contains(&seconds) {
                    return Err("--hls-idle-secs must be 1..=3600".to_string());
                }
                cli.hls_idle_secs = seconds;
            }
            "--hls-window" => {
                let value = next_value(&mut arguments, "--hls-window")?;
                let window: usize = parse_number(&value, "--hls-window")?;
                if !(1..=64).contains(&window) {
                    return Err("--hls-window must be 1..=64".to_string());
                }
                cli.hls_window = window;
            }
            "--hls-segment-secs" => {
                let value = next_value(&mut arguments, "--hls-segment-secs")?;
                let seconds: u32 = parse_number(&value, "--hls-segment-secs")?;
                if !(1..=30).contains(&seconds) {
                    return Err("--hls-segment-secs must be 1..=30".to_string());
                }
                cli.hls_segment_secs = seconds;
            }
            "--hls-dir" => {
                cli.hls_dir = Some(next_value(&mut arguments, "--hls-dir")?);
            }
            "--fake-lock-pat" => {
                let value = next_value(&mut arguments, "--fake-lock-pat")?;
                // The C parser owns the grammar; the server only refuses a
                // value that would break the comma-separated fake path.
                if value.is_empty() || value.contains(',') {
                    return Err("--fake-lock-pat takes a dotted byte list such as 3.16".to_string());
                }
                cli.fake_lock_pat = Some(value);
            }
            "--scan-store" => {
                cli.scan_store = next_value(&mut arguments, "--scan-store")?;
            }
            "--settings-store" => {
                cli.settings_store = Some(next_value(&mut arguments, "--settings-store")?);
            }
            "--guide-store" => {
                cli.guide_store = next_value(&mut arguments, "--guide-store")?;
            }
            "--recordings-dir" => {
                cli.recordings_dir = next_value(&mut arguments, "--recordings-dir")?;
            }
            "--record-sink" => {
                cli.record_sink = next_value(&mut arguments, "--record-sink")?;
            }
            "--record-api" => {
                cli.record_api = Some(next_value(&mut arguments, "--record-api")?);
            }
            "--ingest-sweep" => {
                cli.ingest_sweep = true;
            }
            "--ingest-settle-secs" => {
                let value = next_value(&mut arguments, "--ingest-settle-secs")?;
                cli.ingest_settle_secs = parse_number(&value, "--ingest-settle-secs")?;
            }
            "--ingest-sweep-secs" => {
                let value = next_value(&mut arguments, "--ingest-sweep-secs")?;
                cli.ingest_sweep_secs = parse_number(&value, "--ingest-sweep-secs")?;
            }
            "--record-cmd" => {
                cli.record_cmd = next_value(&mut arguments, "--record-cmd")?;
            }
            "--guide-refresh-secs" => {
                let value = next_value(&mut arguments, "--guide-refresh-secs")?;
                cli.guide_refresh_secs = parse_number(&value, "--guide-refresh-secs")?;
            }
            "--guide-lead-secs" => {
                let value = next_value(&mut arguments, "--guide-lead-secs")?;
                cli.guide_lead_secs = parse_number(&value, "--guide-lead-secs")?;
            }
            "--guide-dwell-secs" => {
                let value = next_value(&mut arguments, "--guide-dwell-secs")?;
                cli.guide_dwell_secs = parse_number(&value, "--guide-dwell-secs")?;
            }
            "--guide-boot-grace-secs" => {
                let value = next_value(&mut arguments, "--guide-boot-grace-secs")?;
                cli.guide_boot_grace_secs = parse_number(&value, "--guide-boot-grace-secs")?;
            }
            "--cmdet-cmd" => {
                cli.cmdet_cmd = Some(next_value(&mut arguments, "--cmdet-cmd")?);
            }
            "--ring-bytes" => {
                let value = next_value(&mut arguments, "--ring-bytes")?;
                cli.ring_bytes = Some(parse_number(&value, "--ring-bytes")?);
            }
            "--log" => cli.log_path = Some(next_value(&mut arguments, "--log")?),
            "--log-level" => {
                let value = next_value(&mut arguments, "--log-level")?;
                cli.log_level = parse_log_level(&value)?;
            }
            other => return Err(format!("unknown option: {other}")),
        }
    }
    Ok(Parsed::Run(Box::new(cli)))
}

fn next_value(
    arguments: &mut impl Iterator<Item = String>,
    option: &str,
) -> Result<String, String> {
    arguments
        .next()
        .ok_or_else(|| format!("{option} needs a value"))
}

fn parse_number<T: std::str::FromStr>(value: &str, option: &str) -> Result<T, String> {
    match value.parse::<T>() {
        Ok(number) => Ok(number),
        Err(_) => Err(format!("{option} needs a decimal number (got {value})")),
    }
}

fn parse_backend(value: &str) -> Result<device::Backend, String> {
    match value {
        "fake" => Ok(device::Backend::Fake),
        "libusb" => Ok(device::Backend::Libusb),
        _ => Err(format!("--backend must be fake or libusb (got {value})")),
    }
}

fn parse_listen(value: &str) -> Result<SocketAddr, String> {
    match value.parse::<SocketAddr>() {
        Ok(address) => Ok(address),
        Err(_) => Err(format!(
            "--listen needs an address like 127.0.0.1:8077 (got {value})"
        )),
    }
}

fn parse_log_level(value: &str) -> Result<logging::Level, String> {
    match logging::Level::parse(value) {
        Some(level) => Ok(level),
        None => Err(format!(
            "--log-level must be error, info or debug (got {value})"
        )),
    }
}

/// The effective ring capacity: clamp to the FFI's bounds, then round down to
/// whole packets (`IMPLEMENTATION-NOTES-STEP2.md` section 13).
fn resolve_ring_bytes(cli_value: Option<u64>) -> u64 {
    let requested = match cli_value {
        Some(value) => value,
        None => match std::env::var("XIT_FFI_RING_BYTES") {
            Ok(text) => text.trim().parse().unwrap_or(DEFAULT_RING_BYTES),
            Err(_) => DEFAULT_RING_BYTES,
        },
    };
    requested.clamp(MIN_RING_BYTES, MAX_RING_BYTES) / PACKET_SIZE * PACKET_SIZE
}

/// The `xit_stream_start` transfer size.
///
/// The pin is the Step 1 default (`4 x 16,384`), and no new CLI flag is added in
/// M4. The one exception is forced by the frozen ABI: the fake backend rejects a
/// `path` whose `size=` differs from the start geometry, so when the operator
/// asked for `--fake-buffer-size N` on the fake backend, `N` *is* the geometry
/// (the S9/S11/S12 gate runs choose 16,544 that way).
fn stream_urb_size(backend: device::Backend, fake_buffer_size: Option<u32>) -> u32 {
    match (backend, fake_buffer_size) {
        (device::Backend::Fake, Some(size)) => size,
        (device::Backend::Fake, None) => device::STREAM_URB_SIZE,
        (device::Backend::Libusb, _) => device::STREAM_URB_SIZE_REAL,
    }
}

/// [FIX2C] The URB chain count. The captured real stream start submits six
/// 153,408-byte EP 0x84 reads; the fake keeps the Step 1 4-chain pin.
fn stream_urb_count(backend: device::Backend) -> u32 {
    match backend {
        device::Backend::Fake => device::STREAM_URB_COUNT,
        device::Backend::Libusb => device::STREAM_URB_COUNT_REAL,
    }
}

/// Builds the fake backend's `path` from the two geometry options and the
/// optional pacing rate.
///
/// The keys are emitted in the established order: `buffers=`, `size=`, `bps=`.
/// An absent rate is not emitted at all, so the FFI default (3,700,000 bps)
/// still applies; `bps=0` is emitted verbatim and disables pacing.
#[allow(clippy::too_many_arguments)]
fn fake_path(
    buffers: Option<u64>,
    size: Option<u32>,
    bps: Option<u64>,
    scan_ms: Option<u32>,
    scan_fail: Option<u32>,
    stop_fail: Option<u32>,
    psi: bool,
    lock_pat: Option<&str>,
) -> Option<String> {
    let mut parts: Vec<String> = Vec::new();
    if let Some(buffers) = buffers {
        parts.push(format!("buffers={buffers}"));
    }
    if let Some(size) = size {
        parts.push(format!("size={size}"));
    }
    if let Some(bps) = bps {
        parts.push(format!("bps={bps}"));
    }
    // [FIX4] The scan fixtures are emitted last, in a fixed order, so the
    // fake path stays a deterministic string for the log and the tests.
    if let Some(ms) = scan_ms {
        parts.push(format!("scanms={ms}"));
    }
    if let Some(fail_at) = scan_fail {
        parts.push(format!("scanfail={fail_at}"));
    }
    if let Some(failures) = stop_fail {
        parts.push(format!("stopfail={failures}"));
    }
    if psi {
        parts.push("psimux=1".to_string());
    }
    if let Some(pattern) = lock_pat {
        parts.push(format!("lockpat={pattern}"));
    }
    if parts.is_empty() {
        None
    } else {
        Some(parts.join(","))
    }
}

#[cfg(test)]
mod fake_path_tests {
    use super::fake_path;

    #[test]
    fn no_fake_options_yields_no_path() {
        assert_eq!(
            fake_path(None, None, None, None, None, None, false, None),
            None
        );
    }

    #[test]
    fn buffers_alone() {
        assert_eq!(
            fake_path(Some(8), None, None, None, None, None, false, None),
            Some("buffers=8".to_string())
        );
    }

    #[test]
    fn size_alone() {
        assert_eq!(
            fake_path(None, Some(16_544), None, None, None, None, false, None),
            Some("size=16544".to_string())
        );
    }

    #[test]
    fn bps_alone() {
        assert_eq!(
            fake_path(None, None, Some(3_700_000), None, None, None, false, None),
            Some("bps=3700000".to_string())
        );
    }

    #[test]
    fn zero_bps_is_emitted_verbatim() {
        assert_eq!(
            fake_path(None, None, Some(0), None, None, None, false, None),
            Some("bps=0".to_string())
        );
    }

    #[test]
    fn all_parameters_keep_the_established_order() {
        assert_eq!(
            fake_path(
                Some(8),
                Some(16_544),
                Some(3_700_000),
                None,
                None,
                None,
                false,
                None
            ),
            Some("buffers=8,size=16544,bps=3700000".to_string())
        );
    }

    /// [FIX5] The PSI fixture is appended last, after the scan fixtures.
    #[test]
    fn psi_fixture_is_appended_last() {
        assert_eq!(
            fake_path(None, None, None, Some(10), None, None, true, None),
            Some("scanms=10,psimux=1".to_string())
        );
    }

    /// [INVESTIGATE] The stop-failure fixture follows the scan fixtures and
    /// keeps the deterministic key order.
    #[test]
    fn stop_failure_fixture_is_emitted_after_the_scan_fixtures() {
        assert_eq!(
            fake_path(None, None, None, None, None, Some(250), false, None),
            Some("stopfail=250".to_string())
        );
        assert_eq!(
            fake_path(None, None, None, Some(10), Some(3), Some(2), false, None),
            Some("scanms=10,scanfail=3,stopfail=2".to_string())
        );
    }

    /// [FIX4] The scan fixtures are appended after the geometry, in their own
    /// fixed order, so the fake path stays deterministic.
    #[test]
    fn scan_fixtures_are_appended_last() {
        assert_eq!(
            fake_path(None, None, None, Some(100), Some(3), None, false, None),
            Some("scanms=100,scanfail=3".to_string())
        );
        assert_eq!(
            fake_path(
                Some(8),
                Some(16_544),
                Some(0),
                Some(0),
                None,
                None,
                false,
                None
            ),
            Some("buffers=8,size=16544,bps=0,scanms=0".to_string())
        );
        assert_eq!(
            fake_path(None, None, None, None, Some(1), None, false, None),
            Some("scanfail=1".to_string())
        );
    }
}

fn print_usage(writer: &mut dyn Write) {
    let _ = writeln!(writer, "xit-server control server (Step 2, M4)");
    let _ = writeln!(writer);
    let _ = writeln!(writer, "USAGE:");
    let _ = writeln!(writer, "    xit-server [OPTIONS]");
    let _ = writeln!(writer);
    let _ = writeln!(writer, "OPTIONS:");
    let _ = writeln!(
        writer,
        "    --backend <fake|libusb>  device backend (default: fake)"
    );
    let _ = writeln!(writer, "    --real  alias for --backend libusb");
    let _ = writeln!(
        writer,
        "    --listen <ADDR>  listen address (default: 127.0.0.1:8077)"
    );
    let _ = writeln!(
        writer,
        "    --fake-buffers <N>  fake transfer count (0 = unlimited)"
    );
    let _ = writeln!(
        writer,
        "    --fake-buffer-size <BYTES>  fake transfer size (default 16384)"
    );
    let _ = writeln!(
        writer,
        "    --fake-bps <N>  fake transfer rate in bytes/s (0 = unpaced, default 3700000)"
    );
    let _ = writeln!(
        writer,
        "    --fake-scan-ms <MS>  fake only: pause per scan channel (0..3000)"
    );
    let _ = writeln!(
        writer,
        "    --fake-scan-fail <N>  fake only: fail the Nth scan channel (1-based)"
    );
    let _ = writeln!(
        writer,
        "    --fake-stop-fail <N>  fake only: the next N stream stops time out (teardown test)"
    );
    let _ = writeln!(
        writer,
        "    --fake-psi  fake only: the capture stream emits a generated PSI multiplex"
    );
    let _ = writeln!(
        writer,
        "    --decoder <CMD>  pipe outgoing TS through external decoder command (shell)"
    );
    let _ = writeln!(
        writer,
        "    --hls <on|off>  run the HLS transcode stage (default: on)"
    );
    let _ = writeln!(
        writer,
        "    --hls-cmd <CMD>  encoder command prefix; enables the HLS stage (e.g. /opt/ffmpeg/ffmpeg)"
    );
    let _ = writeln!(
        writer,
        "    --hls-idle-secs <N>  stop the transcoder after N s without a request (default 30)"
    );
    let _ = writeln!(
        writer,
        "    --hls-window <N>  segments kept in the live window (default 6)"
    );
    let _ = writeln!(
        writer,
        "    --hls-segment-secs <N>  requested segment length (default 4)"
    );
    let _ = writeln!(
        writer,
        "    --hls-dir <PATH>  parent for per-run work directories (default the temp dir)"
    );
    let _ = writeln!(
        writer,
        "    --scan-store <PATH>  persisted scan results (default ./xit-scan-results.json)"
    );
    let _ = writeln!(
        writer,
        "    --settings-store <PATH>  persisted server settings (default beside the scan store)"
    );
    let _ = writeln!(
        writer,
        "    --guide-store <PATH>  persisted EIT schedule guide (default ./xit-guide.json)"
    );
    let _ = writeln!(
        writer,
        "    --guide-refresh-secs <N>  idle-only 8-day guide refresh cadence (default 21600, 0 disables)"
    );
    let _ = writeln!(
        writer,
        "    --guide-lead-secs <N>  skip cadence when a recording starts within N s (default 900)"
    );
    let _ = writeln!(
        writer,
        "    --guide-dwell-secs <N>  max dwell per mux during cadence refresh (default 12)"
    );
    let _ = writeln!(
        writer,
        "    --guide-boot-grace-secs <N>  boot grace before first cadence run (default 60)"
    );
    let _ = writeln!(
        writer,
        "    --recordings-dir <PATH>  timer-recording state/work dir (default ./xit-recordings)"
    );
    let _ = writeln!(
        writer,
        "    --record-sink <SPEC>  local (default) or tcp://HOST:PORT for the live TS"
    );
    let _ = writeln!(
        writer,
        "    --record-cmd <CMD>  MP4 conversion prefix, VAAPI ffmpeg by default"
    );
    let _ = writeln!(
        writer,
        "    --cmdet-cmd <CMD>  optional external CM detector (JSON on stdout)"
    );
    let _ = writeln!(
        writer,
        "    --fake-lock-pat <b.b...>  fake only: scripted scan lock-byte cycle"
    );
    let _ = writeln!(writer, "    --no-init  skip the captured init replay");
    let _ = writeln!(
        writer,
        "    --ring-bytes <BYTES>  ring capacity (XIT_FFI_RING_BYTES)"
    );
    let _ = writeln!(
        writer,
        "    --log-level <error|info|debug>  log verbosity (default: info)"
    );
    let _ = writeln!(
        writer,
        "    --log <PATH>  append log lines to PATH instead of stderr"
    );
    let _ = writeln!(writer, "    -h, --help  print this help and exit");
}

fn accept_loop(listener: &TcpListener, api: &Arc<api::Api>) {
    let mut workers: Vec<thread::JoinHandle<()>> = Vec::new();
    loop {
        if device::shutdown_requested() {
            break;
        }
        match listener.accept() {
            Ok((stream, peer)) => {
                workers.retain(|worker| !worker.is_finished());
                if workers.len() >= MAX_CLIENTS {
                    api.log.error(&format!("refusing connection from {peer}"));
                    http::respond_busy(stream);
                } else {
                    let worker_api = Arc::clone(api);
                    let builder = thread::Builder::new()
                        .name("xit-http".to_string())
                        .stack_size(HTTP_STACK_BYTES);
                    match builder.spawn(move || http::handle_connection(stream, &worker_api)) {
                        Ok(worker) => workers.push(worker),
                        Err(error) => {
                            api.log
                                .error(&format!("cannot start a connection thread: {error}"));
                        }
                    }
                }
            }
            Err(error) if error.kind() == io::ErrorKind::WouldBlock => {
                thread::sleep(ACCEPT_POLL);
            }
            Err(error) => {
                api.log.error(&format!("accept failed: {error}"));
                thread::sleep(ACCEPT_POLL);
            }
        }
    }
}

pub(crate) mod logging {
    //! The server's own log lines (`BRIEF-STEP2-M3.md` amendment A3.6), plus the
    //! timestamp and level addendum of `BRIEF-M3-LOG.md`.
    //!
    //! Lines go to stderr, or are appended to `--log <path>`, as
    //! `xit-server: <ts> <level>: <message>`, where `<ts>` is UTC with
    //! millisecond precision. The instant comes from `SystemTime` and a
    //! civil-from-days conversion: no date crate, no local-time lookup. The
    //! `--log-level` threshold filters `info` and `debug` lines; `error` lines
    //! always print. No line claims anything about the content of the stream
    //! (`PLAN-STEP2.md` section 5.5).

    use std::fs::{File, OpenOptions};
    use std::io::Write;
    use std::sync::{Arc, Mutex};
    use std::time::{SystemTime, UNIX_EPOCH};

    /// Seconds in one UTC day.
    const SECONDS_PER_DAY: u64 = 86_400;

    /// The verbosity threshold selected by `--log-level`.
    ///
    /// The derived order is the threshold order: `error` < `info` < `debug`.
    #[derive(Clone, Copy, Debug, Eq, Ord, PartialEq, PartialOrd)]
    pub(crate) enum Level {
        /// Errors only.
        Error,
        /// Errors and routine events; the default.
        Info,
        /// Everything, including the per-request and per-job lines.
        Debug,
    }

    impl Level {
        /// Parses one `--log-level` value; `None` means "usage error".
        pub(crate) fn parse(text: &str) -> Option<Self> {
            match text {
                "error" => Some(Level::Error),
                "info" => Some(Level::Info),
                "debug" => Some(Level::Debug),
                _ => None,
            }
        }

        /// The spelling the CLI and the startup `config` line use.
        pub(crate) fn as_str(self) -> &'static str {
            match self {
                Level::Error => "error",
                Level::Info => "info",
                Level::Debug => "debug",
            }
        }
    }

    /// A clonable, thread-safe log sink with its level threshold.
    #[derive(Clone)]
    pub(crate) struct Log {
        sink: Arc<Mutex<Sink>>,
        level: Level,
    }

    enum Sink {
        Stderr,
        File(File),
    }

    impl Log {
        /// Opens the sink: `Some(path)` appends to a file, `None` writes stderr.
        pub(crate) fn open(path: Option<&str>, level: Level) -> std::io::Result<Self> {
            let sink = match path {
                Some(path) => {
                    let file = OpenOptions::new().create(true).append(true).open(path)?;
                    Sink::File(file)
                }
                None => Sink::Stderr,
            };
            Ok(Self {
                sink: Arc::new(Mutex::new(sink)),
                level,
            })
        }

        /// A routine event (startup, shutdown); hidden at level `error`.
        pub(crate) fn info(&self, message: &str) {
            if self.level >= Level::Info {
                self.write(Level::Info, message);
            }
        }

        /// A failure: a device error, a timeout or a refused connection.
        pub(crate) fn error(&self, message: &str) {
            self.write(Level::Error, message);
        }

        /// A diagnostic line; emitted at level `debug` only.
        pub(crate) fn debug(&self, message: &str) {
            if self.level >= Level::Debug {
                self.write(Level::Debug, message);
            }
        }

        fn write(&self, level: Level, message: &str) {
            let mut sink = self
                .sink
                .lock()
                .unwrap_or_else(|poisoned| poisoned.into_inner());
            let timestamp = timestamp();
            let level = level.as_str();
            match &mut *sink {
                Sink::Stderr => {
                    // writeln! with the result discarded, not eprintln!:
                    // a closed stderr must never panic a log call (GLM
                    // review of M3, finding main2-2).
                    let _ = writeln!(
                        std::io::stderr(),
                        "xit-server: {timestamp} {level}: {message}"
                    );
                }
                Sink::File(file) => {
                    let _ = writeln!(file, "xit-server: {timestamp} {level}: {message}");
                }
            }
        }
    }

    /// The current UTC instant as `2026-11-04T11:41:23.456Z`.
    fn timestamp() -> String {
        let millis = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|elapsed| elapsed.as_millis() as u64)
            .unwrap_or(0);
        format_epoch_millis(millis)
    }

    /// Formats `millis` since the UNIX epoch as `1970-01-01T00:00:00.000Z`.
    fn format_epoch_millis(millis: u64) -> String {
        let seconds = millis / 1_000;
        let millis = millis % 1_000;
        let (year, month, day) = civil_from_days((seconds / SECONDS_PER_DAY) as i64);
        let second_of_day = seconds % SECONDS_PER_DAY;
        let hour = second_of_day / 3_600;
        let minute = second_of_day % 3_600 / 60;
        let second = second_of_day % 60;
        format!("{year:04}-{month:02}-{day:02}T{hour:02}:{minute:02}:{second:02}.{millis:03}Z")
    }

    /// The civil date for a day count relative to 1970-01-01 (Howard Hinnant's
    /// `civil_from_days`, in plain integer arithmetic).
    fn civil_from_days(days: i64) -> (i64, u32, u32) {
        let z = days + 719_468;
        let era = if z >= 0 {
            z / 146_097
        } else {
            (z - 146_096) / 146_097
        };
        let day_of_era = z - era * 146_097;
        let year_of_era =
            (day_of_era - day_of_era / 1_460 + day_of_era / 36_524 - day_of_era / 146_096) / 365;
        let year = year_of_era + era * 400;
        let day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
        let month_prime = (5 * day_of_year + 2) / 153;
        let day = day_of_year - (153 * month_prime + 2) / 5 + 1;
        let month = if month_prime < 10 {
            month_prime + 3
        } else {
            month_prime - 9
        };
        let year = if month <= 2 { year + 1 } else { year };
        (year, month as u32, day as u32)
    }

    #[cfg(test)]
    mod tests {
        use super::{civil_from_days, format_epoch_millis};

        #[test]
        fn epoch_zero_is_the_unix_epoch() {
            assert_eq!(format_epoch_millis(0), "1970-01-01T00:00:00.000Z");
        }

        #[test]
        fn leap_day_at_second_and_millisecond_precision() {
            assert_eq!(
                format_epoch_millis(951_782_400_000),
                "2000-02-29T00:00:00.000Z"
            );
            assert_eq!(
                format_epoch_millis(951_782_400_123),
                "2000-02-29T00:00:00.123Z"
            );
        }

        #[test]
        fn the_day_after_the_leap_day() {
            assert_eq!(
                format_epoch_millis(951_868_800_000),
                "2000-03-01T00:00:00.000Z"
            );
        }

        #[test]
        fn civil_from_days_covers_the_epoch_and_the_day_before() {
            assert_eq!(civil_from_days(0), (1970, 1, 1));
            assert_eq!(civil_from_days(-1), (1969, 12, 31));
        }
    }
}
