//! [CMCUT] Commercial detection over a finished recording's TS.
//!
//! This is the server-side equivalent of the CMDET1 detector's decision half
//! (`/workspace/cmdet/detect.py`, report `CMDET1-REPORT.md`): four cheap
//! ffmpeg passes yield silence gaps, scene cuts and 100 ms mid/side levels;
//! the scorer then builds a 15 s silence-gap chain and fuses it with cut
//! density and stereo-vs-dual-mono character. The parameters are the CMDET1
//! defaults, not a new tuning: the point is that a range this module accepts is
//! the range the validated detector accepts.
//!
//! CMDET1 measured the material this is aimed at: black frames and loudness
//! steps are dead signals on Japanese terrestrial TV, while the gap chain and
//! the audio character carry the decision. The scorer therefore keeps the four
//! weights (boundary, cuts, grid, audio) and the hard gates (15 s grid,
//! 15-180 s, at least two spots, score >= 0.60) even though only two of them
//! usually contribute.
//!
//! All work runs in a detached thread with `nice -n 10`, `-threads 2` and
//! `-filter_threads 1`; the actor polls it, so detection never blocks HTTP or
//! the live stream. A failed or empty detection is not an error for the
//! recording: the caller falls back to the full conversion and records
//! `cm_cut: "skipped"` with the reason.

use crate::json;
use crate::recordings::CmRange;
use std::fs;
use std::io::Read as _;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, ExitStatus, Stdio};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

/// One detection's hard budget. The detector is ~10x faster than real time on
/// CMDET1's material; a four-hour recording therefore needs well under an
/// hour, and a hung child is killed at this point.
pub const DETECTION_TIMEOUT_SECS: u64 = 1800;
/// Per ffmpeg pass deadline. Four passes share the total budget above.
const PASS_TIMEOUT_SECS: u64 = 600;

/// What detection produced. `ranges` are CM ranges relative to the TS start.
#[derive(Clone, Debug, PartialEq)]
pub struct Detection {
    pub duration_s: f64,
    pub ranges: Vec<CmRange>,
    /// Human-readable evidence for the log and the index reason.
    pub evidence: String,
}

/// One running detection, polled by the actor.
pub struct DetectionJob {
    pub id: String,
    pub join: JoinHandle<()>,
    pub result: Arc<Mutex<Option<Result<Detection, String>>>>,
    pub started: Instant,
}

impl DetectionJob {
    pub fn finished(&self) -> bool {
        self.join.is_finished()
    }

    pub fn take_result(&self) -> Option<Result<Detection, String>> {
        self.result
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .take()
    }
}

/// Runs `cmdet_cmd` (when configured) or the built-in ffmpeg detector in a
/// background thread. The thread never touches the actor's state.
pub fn spawn(
    id: String,
    ts: PathBuf,
    workdir: PathBuf,
    record_cmd: String,
    cmdet_cmd: Option<String>,
) -> DetectionJob {
    let result: Arc<Mutex<Option<Result<Detection, String>>>> = Arc::new(Mutex::new(None));
    let slot = Arc::clone(&result);
    let join = thread::Builder::new()
        .name("xit-cmdet".to_string())
        .spawn(move || {
            let outcome = match cmdet_cmd {
                Some(command) => run_external(&command, &ts),
                None => detect_with_ffmpeg(&record_cmd, &ts, &workdir),
            };
            let _ = slot.lock().map(|mut value| *value = Some(outcome));
        })
        .unwrap_or_else(|error| {
            let _ = result.lock().map(|mut value| {
                *value = Some(Err(format!("cannot start the CM detector: {error}")))
            });
            thread::spawn(|| {})
        });
    DetectionJob {
        id,
        join,
        result,
        started: Instant::now(),
    }
}

/// The external-detector seam: one command, the TS path as its last argument,
/// a JSON object `{"duration": s, "ranges": [[start_s, end_s], ...]}` on
/// stdout. It exists so the offline E2E can drive the cut/fallback paths
/// without a real broadcast fixture; the built-in detector is the default.
fn run_external(command: &str, ts: &Path) -> Result<Detection, String> {
    let words = crate::hls::split_command(command);
    if words.is_empty() {
        return Err("empty cmdet command".to_string());
    }
    let mut child = Command::new("nice");
    child.arg("-n").arg("10").arg(&words[0]);
    for word in &words[1..] {
        child.arg(word);
    }
    child.arg(ts);
    let output = child
        .stdin(Stdio::null())
        .output()
        .map_err(|error| format!("cannot run the CM detector: {error}"))?;
    if !output.status.success() {
        return Err(format!(
            "the CM detector exited {}: {}",
            output.status,
            String::from_utf8_lossy(&output.stderr).trim()
        ));
    }
    let text = String::from_utf8_lossy(&output.stdout);
    let value =
        json::parse_relaxed(text.trim()).map_err(|error| format!("CM detector output: {error}"))?;
    let duration = value
        .get("duration")
        .and_then(|value| match value {
            json::Value::String(text) => text.parse::<f64>().ok(),
            other => other.as_f64(),
        })
        .filter(|duration| *duration > 0.0)
        .ok_or_else(|| "CM detector output: no positive duration".to_string())?;
    let mut ranges = Vec::new();
    if let Some(items) = value.get("ranges").and_then(json::Value::as_array) {
        for item in items {
            let pair = item
                .as_array()
                .ok_or_else(|| "CM detector output: range is not a pair".to_string())?;
            if pair.len() != 2 {
                return Err("CM detector output: range is not a pair".to_string());
            }
            let start = pair[0]
                .as_f64()
                .ok_or_else(|| "CM detector output: bad range start".to_string())?;
            let end = pair[1]
                .as_f64()
                .ok_or_else(|| "CM detector output: bad range end".to_string())?;
            if !(start >= 0.0 && end > start) {
                return Err("CM detector output: range order".to_string());
            }
            ranges.push(CmRange {
                start_ms: (start * 1000.0).round() as u64,
                end_ms: ((end.min(duration)) * 1000.0).round() as u64,
            });
        }
    }
    let ranges = clamp_ranges(&ranges, duration);
    Ok(Detection {
        duration_s: duration,
        ranges,
        evidence: "external detector".to_string(),
    })
}

/// The built-in ffmpeg detector. It mirrors `cmdet_lib.analyze` + `detect`.
pub fn detect_with_ffmpeg(
    record_cmd: &str,
    ts: &Path,
    workdir: &Path,
) -> Result<Detection, String> {
    let words = crate::hls::split_command(record_cmd);
    if words.is_empty() {
        return Err("no conversion command to derive ffmpeg from".to_string());
    }
    let ffprobe = crate::recordings::ffprobe_for(record_cmd);
    let duration = probe_duration(ts, &ffprobe)?;
    if let Err(error) = fs::create_dir_all(workdir) {
        return Err(format!("cannot create the detector workdir: {error}"));
    }
    let outcome = detect_features(&words, ts, workdir, duration);
    let _ = fs::remove_dir_all(workdir);
    outcome
}

/// [CMINC] Builds a detection from feature files a streaming worker produced
/// while the recording was being written. The feature text formats are the
/// batch detector's own (`silencedetect` stderr, `astats` mid/side, 320-wide
/// scene metadata), so the combine step is the same code path as batch: only
/// how the bytes reached ffmpeg differs.
///
/// The consistency check is the incremental gate: a feature series that stops
/// far from the recording's probed end means the worker fell behind or ffmpeg
/// dropped a stream, and the caller must fall back to batch detection rather
/// than trust a truncated series.
pub fn detection_from_feature_files(
    duration: f64,
    silence_log: &Path,
    mid: &Path,
    side: &Path,
    vmeta: &Path,
) -> Result<Detection, String> {
    let gaps = parse_silence(&read_text(silence_log));
    let audio = parse_audio_frames(mid, side)?;
    let cuts = parse_cuts(vmeta, CUT_THRESH);
    if cuts.is_empty() {
        return Err("incremental video scan produced no scene scores".to_string());
    }
    let audio_end = audio
        .last()
        .map(|frame| frame.0)
        .ok_or_else(|| "incremental astats produced no frames".to_string())?;
    let video_end = last_frame_time(vmeta)
        .ok_or_else(|| "incremental video scan produced no frames".to_string())?;
    if duration > 5.0 {
        let audio_gap = duration - audio_end;
        let video_gap = duration - video_end;
        if audio_gap > INCREMENTAL_END_TOLERANCE_S || video_gap > INCREMENTAL_END_TOLERANCE_S {
            return Err(format!(
                "feature series ends before the recording: duration {duration:.3} s, \
                 audio {audio_end:.3} s, video {video_end:.3} s"
            ));
        }
    }
    let scored = detect(duration, &gaps, &cuts, &audio);
    Ok(detection_from_scored(
        duration,
        &scored,
        &format!(
            "cmdet1 streaming: {} silence gap(s), {} cut(s), {} candidate(s), {} accepted",
            gaps.len(),
            cuts.len(),
            scored.len(),
            scored.iter().filter(|item| item.accepted).count()
        ),
    ))
}

/// How far the last feature may lag the probed recording end before the
/// streaming series is treated as truncated. One GOP plus audio priming is
/// well under this; a worker that stopped early is far beyond it.
const INCREMENTAL_END_TOLERANCE_S: f64 = 5.0;

/// The last `pts_time` in an ffmpeg metadata-print file.
fn last_frame_time(path: &Path) -> Option<f64> {
    let text = read_text(path);
    let mut last = None;
    for line in text.lines() {
        if let Some(rest) = line.strip_prefix("frame:") {
            if let Some(value) = rest
                .split_whitespace()
                .find_map(|word| word.strip_prefix("pts_time:"))
                .and_then(|value| value.parse::<f64>().ok())
            {
                last = Some(value);
            }
        }
    }
    last
}

fn detection_from_scored(duration: f64, scored: &[Scored], evidence: &str) -> Detection {
    let mut ranges: Vec<CmRange> = Vec::new();
    let mut accepted = 0usize;
    for item in scored {
        if !item.accepted {
            continue;
        }
        accepted += 1;
        ranges.push(CmRange {
            start_ms: (item.start * 1000.0).round() as u64,
            end_ms: ((item.end.min(duration)) * 1000.0).round() as u64,
        });
    }
    let ranges = clamp_ranges(&ranges, duration);
    Detection {
        duration_s: duration,
        ranges,
        evidence: format!("{evidence}, {accepted} CM range(s)"),
    }
}

fn detect_features(
    ffmpeg_prefix: &[String],
    ts: &Path,
    workdir: &Path,
    duration: f64,
) -> Result<Detection, String> {
    let wav = workdir.join("audio.wav");
    let mid = workdir.join("astats.mid.txt");
    let side = workdir.join("astats.side.txt");
    let video_meta = workdir.join("vmeta.txt");

    // 1. Demux the audio once. A recording without audio cannot carry CMDET1's
    //    decisive signals; its caller falls back to the full conversion.
    let mut demux = ffmpeg_command(ffmpeg_prefix);
    demux
        .arg("-y")
        .arg("-threads")
        .arg("2")
        .arg("-i")
        .arg(ts)
        .arg("-map")
        .arg("0:a:0")
        .arg("-vn")
        .arg("-acodec")
        .arg("pcm_s16le")
        .arg("-ar")
        .arg("48000")
        .arg("-ac")
        .arg("2")
        .arg(&wav);
    let (status, _out, err) = run_command(
        demux,
        Duration::from_secs(PASS_TIMEOUT_SECS),
        workdir,
        "demux",
    )?;
    if !status.success() || !wav.is_file() {
        return Err(format!("audio demux failed: {}", trim_text(&err)));
    }

    // 2. Silence gaps (-50 dBFS, >= 0.30 s).
    let mut silence = ffmpeg_command(ffmpeg_prefix);
    silence
        .arg("-nostdin")
        .arg("-v")
        .arg("info")
        .arg("-i")
        .arg(&wav)
        .arg("-af")
        .arg("silencedetect=noise=-50dB:d=0.30")
        .arg("-f")
        .arg("null")
        .arg("-");
    let (status, _out, err) = run_command(
        silence,
        Duration::from_secs(PASS_TIMEOUT_SECS),
        workdir,
        "silence",
    )?;
    if !status.success() {
        return Err(format!("silencedetect failed: {}", trim_text(&err)));
    }
    let gaps = parse_silence(&err);

    // 3. 100 ms mid/side RMS levels.
    let mid_name = filter_path(&mid);
    let side_name = filter_path(&side);
    let filter = format!(
        "[0:a]asplit=2[m][s];\
         [m]asetnsamples=n=4800,astats=metadata=1:reset=1:\
         measure_perchannel=RMS_level,ametadata=print:file={mid_name}[m2];\
         [s]pan=mono|c0=0.5*c0-0.5*c1,asetnsamples=n=4800,\
         astats=metadata=1:reset=1:measure_perchannel=RMS_level,\
         ametadata=print:file={side_name}[s2]"
    );
    let mut astats = ffmpeg_command(ffmpeg_prefix);
    astats
        .arg("-nostdin")
        .arg("-v")
        .arg("error")
        .arg("-y")
        .arg("-filter_threads")
        .arg("1")
        .arg("-threads")
        .arg("2")
        .arg("-i")
        .arg(&wav)
        .arg("-filter_complex")
        .arg(filter)
        .arg("-map")
        .arg("[m2]")
        .arg("-f")
        .arg("null")
        .arg("-")
        .arg("-map")
        .arg("[s2]")
        .arg("-f")
        .arg("null")
        .arg("-");
    let (status, _out, err) = run_command(
        astats,
        Duration::from_secs(PASS_TIMEOUT_SECS),
        workdir,
        "astats",
    )?;
    if !status.success() {
        return Err(format!("astats failed: {}", trim_text(&err)));
    }
    let audio = parse_audio_frames(&mid, &side)?;

    // 4. One 320-wide decode: scene score per frame.
    let video_name = filter_path(&video_meta);
    let filter =
        format!("scale=320:-2,signalstats,select='gte(scene,0)',metadata=print:file={video_name}");
    let mut video = ffmpeg_command(ffmpeg_prefix);
    video
        .arg("-nostdin")
        .arg("-v")
        .arg("info")
        .arg("-y")
        .arg("-filter_threads")
        .arg("1")
        .arg("-threads")
        .arg("2")
        .arg("-i")
        .arg(ts)
        .arg("-map")
        .arg("0:v:0")
        .arg("-an")
        .arg("-sn")
        .arg("-vf")
        .arg(filter)
        .arg("-fps_mode")
        .arg("passthrough")
        .arg("-f")
        .arg("null")
        .arg("-");
    let (status, _out, err) = run_command(
        video,
        Duration::from_secs(PASS_TIMEOUT_SECS),
        workdir,
        "video",
    )?;
    if !status.success() {
        return Err(format!("video scan failed: {}", trim_text(&err)));
    }
    let cuts = parse_cuts(&video_meta, 0.30);
    if cuts.is_empty() {
        return Err("video scan produced no scene scores".to_string());
    }

    let scored = detect(duration, &gaps, &cuts, &audio);
    let mut ranges: Vec<CmRange> = Vec::new();
    let mut accepted = 0usize;
    for item in &scored {
        if !item.accepted {
            continue;
        }
        accepted += 1;
        ranges.push(CmRange {
            start_ms: (item.start * 1000.0).round() as u64,
            end_ms: ((item.end.min(duration)) * 1000.0).round() as u64,
        });
    }
    let ranges = clamp_ranges(&ranges, duration);
    let evidence = format!(
        "cmdet1: {} silence gap(s), {} cut(s), {} candidate(s), {} accepted, {} CM range(s)",
        gaps.len(),
        cuts.len(),
        scored.len(),
        accepted,
        ranges.len()
    );
    Ok(Detection {
        duration_s: duration,
        ranges,
        evidence,
    })
}

fn ffmpeg_command(prefix: &[String]) -> Command {
    let mut command = Command::new("nice");
    command.arg("-n").arg("10").arg(&prefix[0]);
    for word in &prefix[1..] {
        command.arg(word);
    }
    command
}

/// Escapes a path for an ffmpeg filter option value.
pub(crate) fn filter_path(path: &Path) -> String {
    let mut out = String::new();
    for character in path.to_string_lossy().chars() {
        match character {
            '\\' | ':' | '\'' | ',' => {
                out.push('\\');
                out.push(character);
            }
            other => out.push(other),
        }
    }
    out
}

fn trim_text(text: &str) -> String {
    let text = text.trim();
    if text.len() > 400 {
        format!("{}...", &text[..400])
    } else {
        text.to_string()
    }
}

/// Runs one child with stdout/stderr on files and a wall-clock deadline. The
/// files avoid the pipe-full deadlock `wait_with_output` cannot time out.
fn run_command(
    mut command: Command,
    timeout: Duration,
    workdir: &Path,
    tag: &str,
) -> Result<(ExitStatus, String, String), String> {
    let stdout_path = workdir.join(format!("{tag}.out"));
    let stderr_path = workdir.join(format!("{tag}.err"));
    let stdout = fs::File::create(&stdout_path)
        .map_err(|error| format!("cannot create {tag} stdout: {error}"))?;
    let stderr = fs::File::create(&stderr_path)
        .map_err(|error| format!("cannot create {tag} stderr: {error}"))?;
    command
        .stdin(Stdio::null())
        .stdout(Stdio::from(stdout))
        .stderr(Stdio::from(stderr));
    let mut child = command
        .spawn()
        .map_err(|error| format!("cannot start {tag}: {error}"))?;
    let started = Instant::now();
    let status = loop {
        match child.try_wait() {
            Ok(Some(status)) => break status,
            Ok(None) if started.elapsed() >= timeout => {
                let _ = child.kill();
                let _ = child.wait();
                return Err(format!("{tag} timed out after {} s", timeout.as_secs()));
            }
            Ok(None) => thread::sleep(Duration::from_millis(100)),
            Err(error) => {
                let _ = child.kill();
                let _ = child.wait();
                return Err(format!("{tag} wait failed: {error}"));
            }
        }
    };
    let out = read_text(&stdout_path);
    let err = read_text(&stderr_path);
    Ok((status, out, err))
}

fn read_text(path: &Path) -> String {
    /* ffmpeg's stderr can carry the multiplex's non-UTF-8 service_name bytes
     * (the 8-day EPG strings), and `read_to_string` would then fail and yield
     * an empty log -- exactly the silence list this function exists to read.
     * Lossy decoding keeps every ASCII marker and only mangles the label. */
    match fs::read(path) {
        Ok(bytes) => String::from_utf8_lossy(&bytes).into_owned(),
        Err(_) => String::new(),
    }
}

fn probe_duration(ts: &Path, ffprobe: &str) -> Result<f64, String> {
    let output = Command::new(ffprobe)
        .args([
            "-v",
            "error",
            "-show_entries",
            "format=duration,start_time",
            "-of",
            "json",
        ])
        .arg(ts)
        .stdin(Stdio::null())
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
    let text = value
        .get("format")
        .and_then(|format| format.get("duration"))
        .and_then(json::Value::as_str)
        .ok_or_else(|| "ffprobe: no format duration".to_string())?;
    let duration = text
        .parse::<f64>()
        .map_err(|_| "ffprobe: bad format duration".to_string())?;
    if duration <= 0.0 {
        return Err("ffprobe: non-positive duration".to_string());
    }
    Ok(duration)
}

// --------------------------------------------------------------------- parse

fn parse_silence(text: &str) -> Vec<(f64, f64)> {
    let mut gaps = Vec::new();
    let mut start: Option<f64> = None;
    for line in text.lines() {
        if let Some(index) = line.find("silence_start:") {
            start = number_after(&line[index + "silence_start:".len()..]);
            continue;
        }
        if let Some(index) = line.find("silence_end:") {
            if let (Some(begin), Some(end)) = (
                start.take(),
                number_after(&line[index + "silence_end:".len()..]),
            ) {
                if end > begin {
                    gaps.push((begin, end));
                }
            }
        }
    }
    gaps
}

fn number_after(text: &str) -> Option<f64> {
    let text = text.trim_start();
    let end = text
        .find(|character: char| {
            !(character.is_ascii_digit()
                || character == '.'
                || character == '-'
                || character == '+'
                || character == 'e'
                || character == 'E')
        })
        .unwrap_or(text.len());
    text[..end].parse::<f64>().ok()
}

/// The first `.RMS_level=` value in each `frame:` block. Both the mid branch
/// (two equal channels) and the mono side branch put it on the first channel.
fn parse_audio_frames(mid_path: &Path, side_path: &Path) -> Result<Vec<(f64, f64, f64)>, String> {
    let mid =
        fs::read_to_string(mid_path).map_err(|error| format!("cannot read astats mid: {error}"))?;
    let side = fs::read_to_string(side_path)
        .map_err(|error| format!("cannot read astats side: {error}"))?;
    let mid_rows = parse_astats(&mid);
    let side_rows = parse_astats(&side);
    let count = mid_rows.len().min(side_rows.len());
    let mut frames = Vec::with_capacity(count);
    for index in 0..count {
        let (time, mid_level) = mid_rows[index];
        let (_, side_level) = side_rows[index];
        if let Some(time) = time {
            frames.push((time, mid_level, side_level));
        }
    }
    if frames.is_empty() {
        return Err("astats produced no frames".to_string());
    }
    Ok(frames)
}

fn parse_astats(text: &str) -> Vec<(Option<f64>, f64)> {
    let mut rows: Vec<(Option<f64>, f64)> = Vec::new();
    let mut current: Option<f64>;
    for line in text.lines() {
        if let Some(rest) = line.strip_prefix("frame:") {
            current = rest
                .split_whitespace()
                .find_map(|word| word.strip_prefix("pts_time:"))
                .and_then(|value| value.parse::<f64>().ok());
            rows.push((current, -120.0));
            continue;
        }
        if let Some(rest) = line.split_once(".RMS_level=") {
            if let Some(row) = rows.last_mut() {
                if row.1 == -120.0 {
                    row.1 = rest.1.trim().parse::<f64>().unwrap_or(-120.0).max(-110.0);
                }
            }
        }
    }
    rows
}

fn parse_cuts(meta_path: &Path, threshold: f64) -> Vec<f64> {
    let text = fs::read_to_string(meta_path).unwrap_or_default();
    let mut cuts = Vec::new();
    let mut time: Option<f64> = None;
    let mut scene = 0.0f64;
    let mut has_scene = false;
    let flush = |time: Option<f64>, scene: f64, has_scene: bool, cuts: &mut Vec<f64>| {
        if let (Some(time), true) = (time, has_scene) {
            if scene >= threshold {
                cuts.push(time);
            }
        }
    };
    for line in text.lines() {
        if let Some(rest) = line.strip_prefix("frame:") {
            flush(time, scene, has_scene, &mut cuts);
            time = rest
                .split_whitespace()
                .find_map(|word| word.strip_prefix("pts_time:"))
                .and_then(|value| value.parse::<f64>().ok());
            scene = 0.0;
            has_scene = false;
        } else if let Some(value) = line.strip_prefix("lavfi.scene_score=") {
            scene = value.trim().parse::<f64>().unwrap_or(0.0);
            has_scene = true;
        }
    }
    flush(time, scene, has_scene, &mut cuts);
    cuts.sort_by(|a, b| a.partial_cmp(b).unwrap_or(std::cmp::Ordering::Equal));
    cuts
}

// -------------------------------------------------------------------- scorer

#[derive(Clone, Copy, Debug)]
struct Candidate {
    start: f64,
    gap: f64,
}

#[derive(Clone, Debug)]
struct Scored {
    start: f64,
    end: f64,
    score: f64,
    accepted: bool,
}

const SILENCE_MIN: f64 = 0.30;
const SILENCE_MAX: f64 = 8.0;
const CUT_NEAR_BEFORE: f64 = 2.2;
const CUT_NEAR_AFTER: f64 = 1.6;
const CUT_THRESH: f64 = 0.30;
const CUT_GAP_END: f64 = 8.0;
const BLOCK_MAX: f64 = 180.0;
const GRID_PERIOD: f64 = 15.0;
const GRID_TOL_LEN: f64 = 2.5;
const GRID_TOL_GAP: f64 = 2.5;
const W_BOUNDARY: f64 = 0.30;
const W_CUTS: f64 = 0.25;
const W_GRID: f64 = 0.30;
const W_AUDIO: f64 = 0.15;
const THRESHOLD: f64 = 0.60;
const MIN_SPOTS: usize = 2;

fn clamp01(value: f64) -> f64 {
    value.clamp(0.0, 1.0)
}

fn candidate_breaks(silence: &[(f64, f64)], cuts: &[f64]) -> Vec<Candidate> {
    let mut candidates = Vec::new();
    for (gap_start, gap_end) in silence {
        let duration = gap_end - gap_start;
        if !(SILENCE_MIN..=SILENCE_MAX).contains(&duration) {
            continue;
        }
        let near: Vec<f64> = cuts
            .iter()
            .copied()
            .filter(|cut| *cut >= gap_end - CUT_NEAR_BEFORE && *cut <= gap_end + CUT_NEAR_AFTER)
            .collect();
        let Some(best) = near.iter().copied().min_by(|a, b| {
            (a - gap_end)
                .abs()
                .partial_cmp(&(b - gap_end).abs())
                .unwrap_or(std::cmp::Ordering::Equal)
        }) else {
            continue;
        };
        candidates.push(Candidate {
            start: best,
            gap: duration,
        });
    }
    candidates.sort_by(|a, b| {
        a.start
            .partial_cmp(&b.start)
            .unwrap_or(std::cmp::Ordering::Equal)
    });
    let mut deduped: Vec<Candidate> = Vec::new();
    for candidate in candidates {
        if let Some(previous) = deduped.last_mut() {
            if (candidate.start - previous.start).abs() < 0.6 {
                if candidate.gap > previous.gap {
                    *previous = candidate;
                }
                continue;
            }
        }
        deduped.push(candidate);
    }
    deduped
}

fn grid_chain(silence: &[(f64, f64)], start: f64) -> Vec<(f64, f64)> {
    let low = GRID_PERIOD * 0.85;
    let high = GRID_PERIOD * 1.18;
    let mut chain: Vec<(f64, f64)> = Vec::new();
    for (gap_start, gap_end) in silence {
        if *gap_end <= start + 4.0 {
            continue;
        }
        if *gap_end > start + BLOCK_MAX + 5.0 {
            break;
        }
        if chain.is_empty() {
            if low <= *gap_end - start && *gap_end - start <= high {
                chain.push((*gap_start, *gap_end));
            }
        } else {
            let delta = *gap_end - chain.last().map(|item| item.1).unwrap_or(*gap_end);
            if low <= delta && delta <= high {
                chain.push((*gap_start, *gap_end));
            } else if delta > high {
                break;
            }
        }
    }
    chain
}

fn audio_character(audio: &[(f64, f64, f64)], start: f64, end: f64) -> (f64, f64) {
    let frames: Vec<&(f64, f64, f64)> = audio
        .iter()
        .filter(|frame| frame.0 >= start && frame.0 < end)
        .collect();
    if frames.is_empty() {
        return (0.0, 0.0);
    }
    let stereo = frames
        .iter()
        .filter(|frame| frame.1 - frame.2 < 40.0)
        .count() as f64
        / frames.len() as f64;
    let activity =
        frames.iter().filter(|frame| frame.1 > -45.0).count() as f64 / frames.len() as f64;
    (stereo, activity)
}

fn score_break(
    duration: f64,
    silence: &[(f64, f64)],
    cuts: &[f64],
    audio: &[(f64, f64, f64)],
    candidate: &Candidate,
) -> Option<Scored> {
    let start = candidate.start;
    let ahead: Vec<f64> = cuts
        .iter()
        .copied()
        .filter(|cut| *cut >= start - 0.05 && *cut <= start + BLOCK_MAX.min(duration))
        .collect();
    let first = *ahead.first()?;
    let mut last = first;
    for cut in &ahead[1..] {
        if *cut - last > CUT_GAP_END {
            break;
        }
        last = *cut;
    }
    let raw_length = (last - start).max(0.5);
    let k_cut = ((raw_length / GRID_PERIOD).round() as usize).max(1);

    let chain = grid_chain(silence, start);
    let (mut spots, length, snapped) = if !chain.is_empty() {
        let mut spots = chain.len();
        while spots > 1 {
            let (stereo, _) = audio_character(
                audio,
                start + GRID_PERIOD * (spots - 1) as f64,
                start + GRID_PERIOD * spots as f64,
            );
            if stereo >= 0.30 {
                break;
            }
            spots -= 1;
        }
        (spots, GRID_PERIOD * spots as f64, true)
    } else {
        let snapped_length = k_cut as f64 * GRID_PERIOD;
        let snapped = (raw_length - snapped_length).abs() <= GRID_TOL_LEN;
        let length = if snapped {
            snapped_length
        } else {
            raw_length + 2.0
        };
        (k_cut, length, snapped)
    };
    let mut length = length.min(duration - start);
    if length < 1.0 {
        return None;
    }
    let mut end = start + length;

    if !chain.is_empty()
        && duration - end > 0.0
        && duration - end < GRID_PERIOD
        && end + 4.0 <= duration
    {
        let (stereo, _) = audio_character(audio, end, duration);
        let tail_cuts = cuts
            .iter()
            .filter(|cut| **cut >= end && **cut < duration)
            .count();
        if stereo >= 0.50 && tail_cuts >= 2 {
            spots += 1;
            end = duration;
            length = end - start;
        }
    }
    let intervals = spots.saturating_sub(1);
    let grid = if intervals > 0 {
        let relative: Vec<f64> = silence
            .iter()
            .filter(|(gap_start, _)| *gap_start >= start + 3.0 && *gap_start <= end + 2.0)
            .map(|(gap_start, _)| gap_start - start)
            .collect();
        let matched = (1..spots)
            .filter(|index| {
                let target = *index as f64 * GRID_PERIOD;
                relative
                    .iter()
                    .any(|gap| (gap - target).abs() <= GRID_TOL_GAP)
            })
            .count();
        let mut value = matched as f64 / intervals as f64;
        if value < 0.5 {
            value *= 0.5;
        }
        value
    } else if !chain.is_empty() {
        0.30
    } else {
        0.0
    };

    let boundary = clamp01((candidate.gap - 0.30) / 1.20);
    let cuts_in_block = cuts
        .iter()
        .filter(|cut| **cut >= start && **cut < end)
        .count();
    let density = cuts_in_block as f64 / (end - start).max(0.1) * 10.0;
    let cut_score = clamp01((density - 1.0) / 2.0);
    let (stereo, _) = audio_character(audio, start, end);
    let audio_score = clamp01((stereo - 0.20) / 0.50);
    let duration_ok = (14.5..=180.5).contains(&(end - start));
    let score = W_BOUNDARY * boundary + W_CUTS * cut_score + W_GRID * grid + W_AUDIO * audio_score;
    let accepted = snapped && duration_ok && spots >= MIN_SPOTS && score >= THRESHOLD;

    Some(Scored {
        start,
        end: end.min(duration),
        score,
        accepted,
    })
}

/// Scores every candidate and resolves overlaps exactly like CMDET1: keep the
/// highest score, then the longest, and drop a candidate that overlaps an
/// already accepted one by more than 0.25 s.
pub fn detect(
    duration: f64,
    silence: &[(f64, f64)],
    cuts: &[f64],
    audio: &[(f64, f64, f64)],
) -> Vec<Scored> {
    let mut silence = silence.to_vec();
    silence.sort_by(|a, b| a.1.partial_cmp(&b.1).unwrap_or(std::cmp::Ordering::Equal));
    let mut cuts = cuts.to_vec();
    cuts.sort_by(|a, b| a.partial_cmp(b).unwrap_or(std::cmp::Ordering::Equal));
    let candidates = candidate_breaks(&silence, &cuts);
    let mut scored: Vec<Scored> = candidates
        .iter()
        .filter_map(|candidate| score_break(duration, &silence, &cuts, audio, candidate))
        .collect();
    scored.sort_by(|a, b| {
        b.score
            .partial_cmp(&a.score)
            .unwrap_or(std::cmp::Ordering::Equal)
            .then_with(|| {
                (b.end - b.start)
                    .partial_cmp(&(a.end - a.start))
                    .unwrap_or(std::cmp::Ordering::Equal)
            })
    });
    let mut accepted: Vec<Scored> = Vec::new();
    for mut item in scored {
        if !item.accepted {
            continue;
        }
        let overlaps = accepted
            .iter()
            .any(|other| !(item.end <= other.start + 0.25 || item.start >= other.end - 0.25));
        if overlaps {
            item.accepted = false;
            continue;
        }
        accepted.push(item);
    }
    accepted.sort_by(|a, b| {
        a.start
            .partial_cmp(&b.start)
            .unwrap_or(std::cmp::Ordering::Equal)
    });
    accepted
}

/// Clamps detected ranges to the container and drops empty/inverted ones.
fn clamp_ranges(ranges: &[CmRange], duration: f64) -> Vec<CmRange> {
    let limit = (duration * 1000.0).round() as u64;
    let mut out = Vec::new();
    for range in ranges {
        let start = range.start_ms.min(limit);
        let end = range.end_ms.min(limit);
        if end > start {
            out.push(CmRange {
                start_ms: start,
                end_ms: end,
            });
        }
    }
    out.sort_by_key(|range| range.start_ms);
    out
}

/// The programme segments left after removing `ranges` from [0, duration].
pub fn programme_segments(duration_s: f64, ranges: &[CmRange]) -> Vec<(f64, f64)> {
    let duration = duration_s.max(0.0);
    let mut segments = Vec::new();
    let mut cursor = 0.0f64;
    for range in ranges {
        let start = (range.start_ms as f64 / 1000.0).clamp(0.0, duration);
        let end = (range.end_ms as f64 / 1000.0).clamp(0.0, duration);
        if start - cursor > 0.05 {
            segments.push((cursor, start));
        }
        cursor = cursor.max(end);
    }
    if duration - cursor > 0.05 {
        segments.push((cursor, duration));
    }
    segments
}

#[cfg(test)]
mod tests {
    use super::*;

    /// CMDET1's labelled material in feature form: one break starts at
    /// 456.917 s after a 2.07 s silence gap, seven 15 s spots follow with a gap
    /// on each boundary, the programme audio is dual mono and the CM block is
    /// stereo. The detector must reproduce `recording10.cut.json`'s range.
    fn cmdet1_features() -> (f64, Vec<(f64, f64)>, Vec<f64>, Vec<(f64, f64, f64)>) {
        let duration = 561.186;
        let mut silence = vec![(455.590, 457.660)];
        for step in 1..=6 {
            let end = 456.917 + 14.7 + 15.0 * (step - 1) as f64;
            silence.push((end - 1.0, end));
        }
        let mut cuts = Vec::new();
        let mut t = 0.5;
        while t < 456.9 {
            cuts.push(t);
            t += 2.4;
        }
        let mut t = 456.917;
        while t < duration {
            cuts.push(t);
            t += 2.0;
        }
        let mut audio = Vec::new();
        let mut t = 0.0;
        while t < duration {
            let side = if t < 456.917 { -100.0 } else { -45.0 };
            audio.push((t, -27.0, side));
            t += 0.1;
        }
        (duration, silence, cuts, audio)
    }

    #[test]
    fn the_cmdet1_break_is_detected_at_the_labelled_boundary() {
        let (duration, silence, cuts, audio) = cmdet1_features();
        let scored = detect(duration, &silence, &cuts, &audio);
        assert_eq!(scored.len(), 1, "one accepted break: {scored:?}");
        let range = &scored[0];
        assert!(range.accepted);
        assert!(
            (range.start - 456.917).abs() < 0.001,
            "start {}",
            range.start
        );
        assert!((range.end - 561.186).abs() < 0.001, "end {}", range.end);
        assert!(range.score >= 0.99, "score {}", range.score);
    }

    #[test]
    fn a_programme_only_clip_yields_no_ranges() {
        let duration = 311.06;
        let mut silence = Vec::new();
        let mut t = 10.0;
        while t < duration - 5.0 {
            silence.push((t, t + 0.61));
            t += 18.0;
        }
        let mut cuts = Vec::new();
        let mut t = 0.5;
        while t < duration {
            cuts.push(t);
            t += 2.4;
        }
        let mut audio = Vec::new();
        let mut t = 0.0;
        while t < duration {
            audio.push((t, -27.0, -100.0));
            t += 0.1;
        }
        let scored = detect(duration, &silence, &cuts, &audio);
        assert!(scored.is_empty(), "negative control: {scored:?}");
    }

    /// Manual gate on the real CMDET1 material. Run with
    /// `cargo test --bin xit-server real_cmdet1 -- --ignored --nocapture`.
    #[test]
    #[ignore = "needs /workspace/subs-proto3/recording10.ts and its ffmpeg"]
    fn real_cmdet1_recording_is_reproduced() {
        let ts = Path::new("/workspace/subs-proto3/recording10.ts");
        if !ts.is_file() {
            eprintln!("skipping: {ts:?} is absent");
            return;
        }
        let workdir = std::env::temp_dir().join(format!("xit-cmdet-real-{}", std::process::id()));
        let detection = detect_with_ffmpeg(
            "/workspace/cmdet/bin/ffmpeg -hide_banner -loglevel error -y",
            ts,
            &workdir,
        )
        .expect("the built-in detector runs on the fixture");
        eprintln!(
            "real CMDET1: duration {:.3} s, ranges {:?}, {}",
            detection.duration_s,
            detection
                .ranges
                .iter()
                .map(|range| (range.start_s(), range.end_s()))
                .collect::<Vec<_>>(),
            detection.evidence
        );
        assert!(
            (detection.duration_s - 561.186).abs() < 0.5,
            "{}",
            detection.evidence
        );
        assert_eq!(detection.ranges.len(), 1, "{}", detection.evidence);
        assert!(
            (detection.ranges[0].start_s() - 456.917).abs() < 0.2,
            "{}",
            detection.evidence
        );
        assert!(
            (detection.ranges[0].end_s() - 561.186).abs() < 0.2,
            "{}",
            detection.evidence
        );
    }

    #[test]
    fn programme_segments_remove_exactly_the_ranges() {
        let ranges = [
            CmRange {
                start_ms: 456_917,
                end_ms: 520_000,
            },
            CmRange {
                start_ms: 530_000,
                end_ms: 540_000,
            },
        ];
        let segments = programme_segments(561.186, &ranges);
        assert_eq!(segments.len(), 3);
        assert!((segments[0].1 - 456.917).abs() < 0.001);
        assert!((segments[1].0 - 520.0).abs() < 0.001);
        assert!((segments[2].0 - 540.0).abs() < 0.001);
        assert!((segments[2].1 - 561.186).abs() < 0.001);
    }

    #[test]
    fn the_ffmpeg_text_formats_are_parsed() {
        let silence = parse_silence(
            "[silencedetect @ 0x1] silence_start: 455.59\n\
             [silencedetect @ 0x1] silence_end: 457.66 | silence_duration: 2.07\n",
        );
        assert_eq!(silence, vec![(455.59, 457.66)]);
        let cuts = parse_cuts(Path::new("/nonexistent"), 0.30);
        assert!(cuts.is_empty(), "a missing metadata file has no cuts");
    }
}
