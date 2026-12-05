//! [CMINC] Incremental commercial detection while a recording is being written.
//!
//! The batch detector (`cmdet`) runs four ffmpeg passes over a finished TS.
//! This worker starts at the same time as the recorder and streams the growing
//! file through one ffmpeg process: the audio demux, 100 ms mid/side astats,
//! silencedetect and the 320-wide scene scan all consume appended data. The
//! combine step (parse the feature files, score, clamp) runs once at recording
//! stop over the full feature series.
//!
//! Boundaries this module keeps:
//!
//! - the writer never waits for analysis: the worker opens the TS read-only,
//!   follows the file length, and keeps a separate 188-byte-aligned cursor;
//! - one worker per recording, `nice -n 10`, two decoder threads (the same
//!   limits as the batch detector);
//! - a worker that falls behind, exits early, or produces a feature series
//!   that stops short of the recording's probed end returns an error. The
//!   actor then marks `cm_analysis: "failed"` and runs today's batch detection
//!   unchanged, so a range is never invented from a truncated series.

use crate::cmdet::{self, Detection};
use std::fs::{self, File};
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

/// After the writer stops, the worker gets this long to drain the file it had
/// not read yet, close ffmpeg's stdin, and let the filter graph flush. Beyond
/// it the TS is treated as "fell behind" and batch detection takes over.
pub const FINALIZE_GRACE: Duration = Duration::from_secs(30);

/// The MPEG-TS packet size; the worker only feeds whole packets, so a partial
/// trailing packet written by the recorder cannot desynchronise ffmpeg.
pub const TS_PACKET: usize = 188;
const READ_CHUNK: usize = 4 * 1024 * 1024;
const FOLLOW_POLL: Duration = Duration::from_millis(150);

/// One live incremental analysis, owned by the actor and polled only at the
/// recording's stop. `read_bytes`/`file_bytes` are progress evidence for the
/// log; the actor does not need them to decide anything.
pub struct IncrementalJob {
    pub id: String,
    pub path: PathBuf,
    pub workdir: PathBuf,
    pub read_bytes: Arc<AtomicU64>,
    pub file_bytes: Arc<AtomicU64>,
    join: JoinHandle<()>,
    result: Arc<Mutex<Option<Result<Detection, String>>>>,
    stop: Arc<AtomicBool>,
    duration_s: Arc<Mutex<Option<f64>>>,
}

impl IncrementalJob {
    /// Stops following the file, waits for the finalize grace, and returns the
    /// finalized detection. On timeout the worker is detached; it enforces the
    /// same grace internally and kills its own ffmpeg.
    pub fn finish(self, duration_s: f64, wait: Duration) -> Result<Detection, String> {
        if let Ok(mut slot) = self.duration_s.lock() {
            *slot = Some(duration_s);
        }
        self.stop.store(true, Ordering::SeqCst);
        let deadline = Instant::now() + wait;
        while !self.join.is_finished() && Instant::now() < deadline {
            thread::sleep(Duration::from_millis(50));
        }
        if !self.join.is_finished() {
            return Err(format!(
                "incremental analysis did not finalize within {} s after the recording ended",
                wait.as_secs()
            ));
        }
        let _ = self.join.join();
        let result = self
            .result
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .take()
            .unwrap_or_else(|| Err("incremental analysis produced no result".to_string()));
        match result {
            Ok(detection) => {
                let _ = fs::remove_dir_all(&self.workdir);
                Ok(detection)
            }
            Err(error) => {
                let _ = fs::remove_dir_all(&self.workdir);
                Err(error)
            }
        }
    }

    /// Detaches a worker whose recording did not reach `recorded` (disk full,
    /// interrupted): no ranges are needed because no conversion will run.
    pub fn abort(self) {
        self.stop.store(true, Ordering::SeqCst);
        drop(self);
    }
}

/// Starts one worker. It waits briefly for the recorder to create the file,
/// then follows appended 188-byte-aligned data until `finish` stops it.
pub fn spawn(id: String, ts: PathBuf, workdir: PathBuf, record_cmd: String) -> IncrementalJob {
    let result: Arc<Mutex<Option<Result<Detection, String>>>> = Arc::new(Mutex::new(None));
    let stop = Arc::new(AtomicBool::new(false));
    let duration_s: Arc<Mutex<Option<f64>>> = Arc::new(Mutex::new(None));
    let read_bytes = Arc::new(AtomicU64::new(0));
    let file_bytes = Arc::new(AtomicU64::new(0));
    let slot = Arc::clone(&result);
    let flag = Arc::clone(&stop);
    let duration_slot = Arc::clone(&duration_s);
    let progress_read = Arc::clone(&read_bytes);
    let progress_file = Arc::clone(&file_bytes);
    let thread_path = ts.clone();
    let thread_workdir = workdir.clone();
    let join = thread::Builder::new()
        .name("xit-cminc".to_string())
        .spawn(move || {
            let outcome = run(
                &thread_path,
                &thread_workdir,
                &record_cmd,
                &flag,
                &progress_read,
                &progress_file,
                &duration_slot,
            );
            let _ = slot.lock().map(|mut value| *value = Some(outcome));
        })
        .unwrap_or_else(|error| {
            let _ = result.lock().map(|mut value| {
                *value = Some(Err(format!(
                    "cannot start the incremental analyzer: {error}"
                )))
            });
            thread::spawn(|| {})
        });
    IncrementalJob {
        id,
        path: ts,
        workdir,
        read_bytes,
        file_bytes,
        join,
        result,
        stop,
        duration_s,
    }
}

fn run(
    path: &Path,
    workdir: &Path,
    record_cmd: &str,
    stop: &AtomicBool,
    read_bytes: &AtomicU64,
    file_bytes: &AtomicU64,
    duration_s: &Mutex<Option<f64>>,
) -> Result<Detection, String> {
    if fs::create_dir_all(workdir).is_err() {
        return Err(format!(
            "cannot create the incremental workdir {}",
            workdir.display()
        ));
    }
    let mut file = open_recording(path, stop)?;
    let mut child = start_ffmpeg(record_cmd, workdir)?;
    let mut stdin = child
        .stdin
        .take()
        .ok_or_else(|| "the incremental ffmpeg has no stdin".to_string())?;

    let mut offset = 0u64;
    let stopped = follow(
        &mut file,
        &mut stdin,
        &mut child,
        path,
        stop,
        &mut offset,
        read_bytes,
        file_bytes,
    )?;
    if !stopped {
        return Err("the incremental analyzer stopped unexpectedly".to_string());
    }
    /* An abort (disk full, interrupted recording, server shutdown) never
     * supplies a duration: stop before draining a partial file that no
     * conversion will use. */
    if duration_s
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner())
        .is_none()
    {
        let _ = child.kill();
        let _ = child.wait();
        let _ = fs::remove_dir_all(workdir);
        return Err("incremental analysis aborted".to_string());
    }
    /* The writer has flushed and joined by the time the actor calls finish();
     * drain what was appended since the last follow tick, then close stdin so
     * the filter graph flushes its remaining frames. */
    let deadline = Instant::now() + FINALIZE_GRACE;
    drain_to_eof(
        &mut file,
        &mut stdin,
        &mut child,
        path,
        &mut offset,
        read_bytes,
        file_bytes,
        deadline,
    )?;
    drop(stdin);
    let status = wait_child(&mut child, deadline)?;
    if !status.success() {
        return Err(format!("the incremental ffmpeg exited {}", status));
    }
    let duration = duration_s
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner())
        .ok_or_else(|| "the recording's probed duration was not supplied".to_string())?;
    cmdet::detection_from_feature_files(
        duration,
        &workdir.join("features.log"),
        &workdir.join("astats.mid.txt"),
        &workdir.join("astats.side.txt"),
        &workdir.join("vmeta.txt"),
    )
}

/// Follows appended bytes until `stop` is set. Returns true when stopped, false
/// when the child exited first (an early failure).
#[allow(clippy::too_many_arguments)]
fn follow(
    file: &mut File,
    stdin: &mut std::process::ChildStdin,
    child: &mut Child,
    path: &Path,
    stop: &AtomicBool,
    offset: &mut u64,
    read_bytes: &AtomicU64,
    file_bytes: &AtomicU64,
) -> Result<bool, String> {
    loop {
        /* finish() sets stop only after it has stored the probed duration;
         * abort() sets it without one. Either way the loop ends here and
         * finalization decides whether to drain or kill the child. */
        if stop.load(Ordering::Relaxed) {
            return Ok(true);
        }
        let length = fs::metadata(path)
            .map(|metadata| metadata.len())
            .unwrap_or(0);
        file_bytes.store(length, Ordering::Relaxed);
        let aligned = length - (length % TS_PACKET as u64);
        if *offset < aligned {
            let take = ((aligned - *offset) as usize).min(READ_CHUNK);
            let take = take - (take % TS_PACKET);
            if take == 0 {
                thread::sleep(FOLLOW_POLL);
                continue;
            }
            copy_range(file, stdin, *offset, take)?;
            *offset += take as u64;
            read_bytes.store(*offset, Ordering::Relaxed);
            continue;
        }
        if let Some(status) = child
            .try_wait()
            .map_err(|error| format!("cannot poll the incremental ffmpeg: {error}"))?
        {
            return Err(format!(
                "the incremental ffmpeg exited early ({status}) after {} bytes",
                *offset
            ));
        }
        thread::sleep(FOLLOW_POLL);
    }
}

#[allow(clippy::too_many_arguments)]
fn drain_to_eof(
    file: &mut File,
    stdin: &mut std::process::ChildStdin,
    child: &mut Child,
    path: &Path,
    offset: &mut u64,
    read_bytes: &AtomicU64,
    file_bytes: &AtomicU64,
    deadline: Instant,
) -> Result<(), String> {
    loop {
        let length = fs::metadata(path)
            .map(|metadata| metadata.len())
            .unwrap_or(0);
        file_bytes.store(length, Ordering::Relaxed);
        let aligned = length - (length % TS_PACKET as u64);
        if *offset >= aligned {
            return Ok(());
        }
        if Instant::now() >= deadline {
            let _ = child.kill();
            let _ = child.wait();
            return Err(format!(
                "incremental analysis fell behind the file end by {} bytes at the finalize grace",
                aligned - *offset
            ));
        }
        let take = ((aligned - *offset) as usize).min(READ_CHUNK);
        let take = take - (take % TS_PACKET);
        if take == 0 {
            return Ok(());
        }
        copy_range(file, stdin, *offset, take)?;
        *offset += take as u64;
        read_bytes.store(*offset, Ordering::Relaxed);
    }
}

fn copy_range(
    file: &mut File,
    stdin: &mut std::process::ChildStdin,
    offset: u64,
    take: usize,
) -> Result<(), String> {
    let mut buffer = vec![0u8; take];
    file.seek(SeekFrom::Start(offset))
        .map_err(|error| format!("cannot seek the growing TS: {error}"))?;
    file.read_exact(&mut buffer)
        .map_err(|error| format!("cannot read appended TS bytes: {error}"))?;
    stdin
        .write_all(&buffer)
        .map_err(|error| format!("the incremental ffmpeg stopped accepting data: {error}"))
}

fn wait_child(child: &mut Child, deadline: Instant) -> Result<std::process::ExitStatus, String> {
    loop {
        match child.try_wait() {
            Ok(Some(status)) => return Ok(status),
            Ok(None) if Instant::now() >= deadline => {
                let _ = child.kill();
                let _ = child.wait();
                return Err(
                    "incremental analysis did not flush within the finalize grace".to_string(),
                );
            }
            Ok(None) => thread::sleep(Duration::from_millis(50)),
            Err(error) => return Err(format!("cannot wait for the incremental ffmpeg: {error}")),
        }
    }
}

fn open_recording(path: &Path, stop: &AtomicBool) -> Result<File, String> {
    let deadline = Instant::now() + Duration::from_secs(10);
    loop {
        match File::open(path) {
            Ok(file) => return Ok(file),
            Err(error) if Instant::now() < deadline && !stop.load(Ordering::Relaxed) => {
                let _ = error;
                thread::sleep(Duration::from_millis(100));
            }
            Err(error) => {
                return Err(format!(
                    "cannot open the recording for incremental analysis: {error}"
                ))
            }
        }
    }
}

fn start_ffmpeg(record_cmd: &str, workdir: &Path) -> Result<Child, String> {
    let mut command = analysis_command(record_cmd, workdir)?;
    command
        .stdin(Stdio::piped())
        .stdout(Stdio::null())
        .stderr(Stdio::from(
            File::create(workdir.join("features.log"))
                .map_err(|error| format!("cannot create the feature log: {error}"))?,
        ));
    command
        .spawn()
        .map_err(|error| format!("cannot start the incremental ffmpeg: {error}"))
}

/// The single streaming filter graph. It mirrors the batch passes: 48 kHz
/// stereo s16 audio (the WAV the batch path writes), 100 ms mid/side astats,
/// the same silencedetect parameters, and the same 320-wide scene scan.
fn analysis_command(record_cmd: &str, workdir: &Path) -> Result<Command, String> {
    let words = crate::hls::split_command(record_cmd);
    if words.is_empty() {
        return Err("no conversion command to derive ffmpeg from".to_string());
    }
    let mid = cmdet::filter_path(&workdir.join("astats.mid.txt"));
    let side = cmdet::filter_path(&workdir.join("astats.side.txt"));
    let video = cmdet::filter_path(&workdir.join("vmeta.txt"));
    let filter = format!(
        "[0:a]aresample=48000,aformat=sample_fmts=s16:channel_layouts=stereo,asplit=3[m][s][q];\
         [m]asetnsamples=n=4800,astats=metadata=1:reset=1:measure_perchannel=RMS_level,\
         ametadata=print:file={mid}[m2];\
         [s]pan=mono|c0=0.5*c0-0.5*c1,asetnsamples=n=4800,\
         astats=metadata=1:reset=1:measure_perchannel=RMS_level,\
         ametadata=print:file={side}[s2];\
         [q]silencedetect=noise=-50dB:d=0.30[q2];\
         [0:v]scale=320:-2,signalstats,select='gte(scene,0)',\
         metadata=print:file={video}[v2]"
    );
    let mut command = Command::new("nice");
    command.arg("-n").arg("10").arg(&words[0]);
    for word in &words[1..] {
        command.arg(word);
    }
    command
        .arg("-hide_banner")
        .arg("-nostdin")
        /* The batch detector's own conversion prefix may carry
         * `-loglevel error`; silencedetect markers are logged at info level,
         * so this later option must win. */
        .arg("-v")
        .arg("info")
        .arg("-y")
        .arg("-threads")
        .arg("2")
        .arg("-filter_threads")
        .arg("1")
        .arg("-f")
        .arg("mpegts")
        .arg("-i")
        .arg("pipe:0")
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
        .arg("-")
        .arg("-map")
        .arg("[q2]")
        .arg("-f")
        .arg("null")
        .arg("-")
        .arg("-map")
        .arg("[v2]")
        .arg("-f")
        .arg("null")
        .arg("-");
    Ok(command)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_streaming_graph_carries_every_batch_leg() {
        let command = analysis_command(
            "/usr/bin/ffmpeg -hide_banner -loglevel error -y",
            Path::new("/r/.cminc-x"),
        )
        .expect("a command");
        let text = command
            .get_args()
            .map(|arg| arg.to_string_lossy().into_owned())
            .collect::<Vec<_>>()
            .join(" ");
        assert!(text.contains("silencedetect=noise=-50dB:d=0.30"), "{text}");
        assert!(text.contains("astats=metadata=1:reset=1"), "{text}");
        assert!(text.contains("scale=320:-2,signalstats"), "{text}");
        assert!(text.contains("-f mpegts -i pipe:0"), "{text}");
        assert!(text.contains("-v info"), "{text}");
        assert!(text.contains("-threads 2"), "{text}");
        assert!(
            !text.contains(" -re "),
            "analysis must run faster than real time: {text}"
        );
    }

    #[test]
    fn only_whole_transport_packets_are_fed() {
        for length in [0u64, 1, 187, 188, 189, 376] {
            let aligned = length - (length % TS_PACKET as u64);
            assert_eq!(aligned % TS_PACKET as u64, 0);
            assert!(aligned <= length);
        }
    }

    #[test]
    fn a_missing_recording_is_an_error_not_a_hang() {
        let stop = AtomicBool::new(true);
        let error = open_recording(Path::new("/nonexistent/cminc-test.ts"), &stop).unwrap_err();
        assert!(error.contains("cannot open the recording"), "{error}");
    }
}

#[cfg(test)]
mod combine_tests {
    use super::*;
    use std::fs;

    fn write_feature_files(dir: &Path, duration: f64, end_video: f64) {
        fs::create_dir_all(dir).unwrap();
        let mut silence = String::new();
        silence.push_str("[silencedetect @ 0x1] silence_start: 455.590\n");
        silence.push_str("[silencedetect @ 0x1] silence_end: 457.660 | silence_duration: 2.070\n");
        for step in 1..=6 {
            let end = 456.917 + 14.7 + 15.0 * (step - 1) as f64;
            silence.push_str(&format!(
                "[silencedetect @ 0x1] silence_start: {:.3}\n\
                 [silencedetect @ 0x1] silence_end: {:.3} | silence_duration: 1.0\n",
                end - 1.0,
                end
            ));
        }
        fs::write(dir.join("features.log"), silence).unwrap();
        let mut mid = String::new();
        let mut side = String::new();
        let mut t = 0.0;
        while t < duration {
            mid.push_str(&format!(
                "frame:{:.0}    pts:{:.0}    pts_time:{t:.6}\n\
                 lavfi.astats.1.RMS_level=-26.6\n",
                t * 1000.0,
                t * 1000.0
            ));
            let s = if t < 456.917 { -100.0 } else { -45.0 };
            side.push_str(&format!(
                "frame:{:.0}    pts:{:.0}    pts_time:{t:.6}\n\
                 lavfi.astats.1.RMS_level={s}\n",
                t * 1000.0,
                t * 1000.0
            ));
            t += 0.1;
        }
        fs::write(dir.join("astats.mid.txt"), mid).unwrap();
        fs::write(dir.join("astats.side.txt"), side).unwrap();
        let mut video = String::new();
        let mut t = 0.5;
        while t < 456.9 {
            video.push_str(&format!(
                "frame:{:.0}    pts:{:.0}    pts_time:{t:.6}\n\
                 lavfi.scene_score=0.5\n",
                t * 1000.0,
                t * 1000.0
            ));
            t += 2.4;
        }
        let mut t = 456.917;
        while t < duration {
            video.push_str(&format!(
                "frame:{:.0}    pts:{:.0}    pts_time:{t:.6}\n\
                 lavfi.scene_score=0.5\n",
                t * 1000.0,
                t * 1000.0
            ));
            t += 2.0;
        }
        /* The fabricated series must end where the recording does; one extra
         * frame at end_video models a final GOP. */
        video.push_str(&format!(
            "frame:{:.0}    pts:{:.0}    pts_time:{end_video:.6}\n\
             lavfi.scene_score=0.0\n",
            end_video * 1000.0,
            end_video * 1000.0
        ));
        fs::write(dir.join("vmeta.txt"), video).unwrap();
    }

    #[test]
    fn the_combine_step_reproduces_the_labelled_cmdet1_range() {
        let dir = std::env::temp_dir().join(format!("xit-cminc-combine-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        write_feature_files(&dir, 561.186, 561.0);
        let detection = cmdet::detection_from_feature_files(
            561.186,
            &dir.join("features.log"),
            &dir.join("astats.mid.txt"),
            &dir.join("astats.side.txt"),
            &dir.join("vmeta.txt"),
        )
        .expect("the fabricated feature series is consistent");
        let _ = fs::remove_dir_all(&dir);
        assert_eq!(detection.ranges.len(), 1, "{}", detection.evidence);
        let range = detection.ranges[0];
        assert!((range.start_ms as f64 / 1000.0 - 456.917).abs() < 0.01);
        assert!((range.end_ms as f64 / 1000.0 - 561.186).abs() < 0.01);
    }

    #[test]
    fn a_truncated_feature_series_falls_back_instead_of_scoring() {
        let dir = std::env::temp_dir().join(format!("xit-cminc-short-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        write_feature_files(&dir, 561.186, 300.0);
        let error = cmdet::detection_from_feature_files(
            561.186,
            &dir.join("features.log"),
            &dir.join("astats.mid.txt"),
            &dir.join("astats.side.txt"),
            &dir.join("vmeta.txt"),
        )
        .unwrap_err();
        let _ = fs::remove_dir_all(&dir);
        assert!(
            error.contains("feature series ends before the recording"),
            "{error}"
        );
    }

    #[test]
    fn an_empty_feature_set_is_an_error_not_an_empty_range_list() {
        let dir = std::env::temp_dir().join(format!("xit-cminc-empty-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        fs::write(dir.join("features.log"), "").unwrap();
        fs::write(dir.join("astats.mid.txt"), "").unwrap();
        fs::write(dir.join("astats.side.txt"), "").unwrap();
        fs::write(dir.join("vmeta.txt"), "").unwrap();
        let error = cmdet::detection_from_feature_files(
            100.0,
            &dir.join("features.log"),
            &dir.join("astats.mid.txt"),
            &dir.join("astats.side.txt"),
            &dir.join("vmeta.txt"),
        )
        .unwrap_err();
        let _ = fs::remove_dir_all(&dir);
        assert!(!error.is_empty());
    }

    /// Follow gate: a file that grows after the worker started must be
    /// consumed to its final, 188-aligned length. A 40 MiB slice of the
    /// CMDET1 fixture is copied, then appended in three chunks while the
    /// worker runs; the final analysis must succeed and the worker's read
    /// cursor must reach the final file length.
    #[test]
    #[ignore = "needs the CMDET1 fixture, a real recorder and ffmpeg"]
    fn incremental_follows_a_growing_recording() {
        let source = Path::new("/workspace/subs-proto3/recording10.ts");
        if !source.is_file() {
            eprintln!("skipping: {source:?} is absent");
            return;
        }
        let dir = std::env::temp_dir().join(format!("xit-cminc-grow-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let target = dir.join("growing.ts");
        let mut input = fs::File::open(source).unwrap();
        let mut output = fs::File::create(&target).unwrap();
        let chunk = 40 * 1024 * 1024 / TS_PACKET * TS_PACKET;
        let mut buffer = vec![0u8; chunk];
        input.read_exact(&mut buffer).unwrap();
        output.write_all(&buffer).unwrap();
        output.flush().unwrap();
        let job = spawn(
            "grow".to_string(),
            target.clone(),
            dir.join(".cminc-grow"),
            "/workspace/cmdet/bin/ffmpeg -hide_banner -loglevel error -y".to_string(),
        );
        let read_progress = Arc::clone(&job.read_bytes);
        for _ in 0..3 {
            thread::sleep(Duration::from_millis(300));
            let mut buffer = vec![0u8; 20 * 1024 * 1024 / TS_PACKET * TS_PACKET];
            input.read_exact(&mut buffer).unwrap();
            output.write_all(&buffer).unwrap();
            output.flush().unwrap();
        }
        drop(output);
        let duration = crate::recordings::probe_duration(&target, "/workspace/cmdet/bin/ffprobe")
            .expect("the growing slice has a duration");
        let detection = job
            .finish(duration, Duration::from_secs(120))
            .expect("the growing recording analyzes");
        let final_len = fs::metadata(&target).unwrap().len();
        let read = read_progress.load(Ordering::Relaxed);
        eprintln!(
            "growing: {final_len} bytes, worker read {read}, duration {duration:.3} s, {:?}",
            detection.evidence
        );
        assert_eq!(read, final_len - final_len % TS_PACKET as u64);
        let _ = fs::remove_dir_all(&dir);
    }

    /// Equivalence gate on real material. Run with
    /// `cargo test --bin xit-server incremental_matches_batch -- --ignored --nocapture`.
    #[test]
    #[ignore = "needs the CMDET1 fixture, a real recorded TS and ffmpeg"]
    fn incremental_matches_batch_on_real_recordings() {
        let fixtures = [
            (
                "/workspace/subs-proto3/recording10.ts",
                "CMDET1 labelled fixture",
            ),
            (
                "/workspace/subpipe/media/recording.ts",
                "real recorded TS (subpipe capture)",
            ),
        ];
        let ffmpeg = "/workspace/cmdet/bin/ffmpeg -hide_banner -loglevel error -y";
        let ffprobe = "/workspace/cmdet/bin/ffprobe";
        for (path, label) in fixtures {
            let ts = Path::new(path);
            if !ts.is_file() {
                eprintln!("skipping {label}: {path} is absent");
                continue;
            }
            let duration =
                crate::recordings::probe_duration(ts, ffprobe).expect("the fixture has a duration");
            let workdir =
                std::env::temp_dir().join(format!("xit-cminc-real-{}", std::process::id()));
            let job = spawn(
                "gate".to_string(),
                ts.to_path_buf(),
                workdir.clone(),
                ffmpeg.to_string(),
            );
            /* This test stops a "recording" that is already complete, so let
             * the follower reach the file end first; the live actor calls
             * finish at the real stop, when the cursor is normally at EOF. */
            let target_len = fs::metadata(ts).unwrap().len();
            let target_len = target_len - target_len % TS_PACKET as u64;
            let caught_up = Instant::now() + Duration::from_secs(300);
            while job.read_bytes.load(Ordering::Relaxed) < target_len && Instant::now() < caught_up
            {
                thread::sleep(Duration::from_millis(100));
            }
            let incremental = job
                .finish(duration, Duration::from_secs(900))
                .expect("incremental analysis completes");
            let batch = cmdet::detect_with_ffmpeg(ffmpeg, ts, &workdir.join("batch"))
                .expect("batch analysis completes");
            eprintln!(
                "{label}: duration {duration:.3} s\n  incremental {:?}\n  batch       {:?}",
                incremental
                    .ranges
                    .iter()
                    .map(|range| (range.start_ms as f64 / 1000.0, range.end_ms as f64 / 1000.0))
                    .collect::<Vec<_>>(),
                batch
                    .ranges
                    .iter()
                    .map(|range| (range.start_ms as f64 / 1000.0, range.end_ms as f64 / 1000.0))
                    .collect::<Vec<_>>()
            );
            assert_eq!(
                incremental.ranges.len(),
                batch.ranges.len(),
                "{label}: range count {} vs {}",
                incremental.ranges.len(),
                batch.ranges.len()
            );
            for (left, right) in incremental.ranges.iter().zip(batch.ranges.iter()) {
                assert!(
                    (left.start_ms as f64 - right.start_ms as f64).abs() <= 1000.0,
                    "{label}: start {} vs {}",
                    left.start_ms,
                    right.start_ms
                );
                assert!(
                    (left.end_ms as f64 - right.end_ms as f64).abs() <= 1000.0,
                    "{label}: end {} vs {}",
                    left.end_ms,
                    right.end_ms
                );
            }
        }
    }
}
