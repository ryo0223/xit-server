//! [ENRICH] The per-service thumbnail store and grabber.
//!
//! # Naming and ownership
//!
//! A still lives at `<scan store dir>/thumbs/<band>-<freq_hz>-<service_id>.jpg`
//! and is served at `/thumbs/<band>-<freq_hz>-<service_id>.jpg`. The name is
//! derived from the service key only; the store JSON never supplies it. The
//! route accepts exactly that grammar, so a request can never form a path
//! outside the directory.
//!
//! # Grabbing
//!
//! The refresh dwell produces a transport stream through the server's normal
//! stream path (`xit_stream_read`). The actor keeps a bounded excerpt of that
//! stream (see `device.rs`) and hands it here. For each service with a known
//! main
//! video PID, the excerpt is reduced to PAT + that service's PMT + the video
//! PID, and the configured ffmpeg (the `--hls-cmd` binary when given, else
//! `ffmpeg` on PATH) decodes exactly one frame and writes a ~320 px wide JPEG.
//! This is deliberately the *same* ffmpeg the HLS stage uses: no second
//! decoder dependency, and the pixel path is the one already proven on the
//! bench. A failed grab is silent (the previous still, if any, stays).
//!
//! The work is bounded: one child per service, an 8 s hard timeout, and the
//! caller only ever passes a few MiB of TS.

use std::fs;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};

use crate::scan::Service;

/// A still's width in pixels (the contract's "~320 px wide").
pub const THUMB_WIDTH: u32 = 320;
/// One ffmpeg child's wall-clock budget.
const CHILD_TIMEOUT: Duration = Duration::from_secs(8);
/// A still smaller than this is treated as a failed decode.
const MIN_JPEG_BYTES: usize = 256;

/// The directory beside the scan store.
pub fn dir_beside(store_path: &Path) -> PathBuf {
    store_path
        .parent()
        .filter(|parent| !parent.as_os_str().is_empty())
        .unwrap_or_else(|| Path::new("."))
        .join("thumbs")
}

/// The file name of one service's still.
pub fn name_for(band: &str, freq_hz: u64, service_id: u16) -> String {
    format!("{band}-{freq_hz}-{service_id}.jpg")
}

/// The URL path of one service's still.
pub fn url_for(band: &str, freq_hz: u64, service_id: u16) -> String {
    format!("/thumbs/{}", name_for(band, freq_hz, service_id))
}

/// The file of one service's still under `dir`.
pub fn file_for(dir: &Path, band: &str, freq_hz: u64, service_id: u16) -> PathBuf {
    dir.join(name_for(band, freq_hz, service_id))
}

/// True for exactly the names this module generates:
/// `isdb-t-<digits>-<digits>.jpg` or `isdb-s-<digits>-<digits>.jpg`.
pub fn is_valid_name(name: &str) -> bool {
    let stem = match name.strip_suffix(".jpg") {
        Some(stem) => stem,
        None => return false,
    };
    let mut parts = stem.rsplitn(3, '-');
    let service = parts.next().unwrap_or("");
    let freq = parts.next().unwrap_or("");
    let band = parts.next().unwrap_or("");
    matches!(band, "isdb-t" | "isdb-s")
        && !service.is_empty()
        && !freq.is_empty()
        && service.len() <= 5
        && freq.len() <= 12
        && service.bytes().all(|byte| byte.is_ascii_digit())
        && freq.bytes().all(|byte| byte.is_ascii_digit())
}

/// Reads one stored still, or `None` when the name is not one this module
/// generates or the file does not exist.
pub fn serve(dir: &Path, name: &str) -> Option<Vec<u8>> {
    if !is_valid_name(name) {
        return None;
    }
    fs::read(dir.join(name)).ok()
}

/// True when `bytes` starts with a JPEG SOI marker.
pub fn is_jpeg(bytes: &[u8]) -> bool {
    bytes.len() >= MIN_JPEG_BYTES && bytes.starts_with(&[0xFF, 0xD8, 0xFF])
}

/// The configured grabber: the `--hls-cmd` binary when given, else `ffmpeg`.
#[derive(Clone, Debug)]
pub struct Grabber {
    pub ffmpeg: String,
    pub dir: PathBuf,
    /// One grab at a time: the refresh dwell and the live watcher share it, so
    /// a long ffmpeg run can never stack up behind the tuner.
    busy: Arc<AtomicBool>,
}

impl Grabber {
    /// Builds the grabber. `hls_cmd` is the already-split encoder prefix; its
    /// first word is the binary (the rest are encoder options and are not
    /// reused for a still grab).
    pub fn new(hls_cmd: Option<&[String]>, dir: PathBuf) -> Self {
        let ffmpeg = hls_cmd
            .and_then(|words| words.first())
            .cloned()
            .filter(|word| !word.is_empty())
            .unwrap_or_else(|| "ffmpeg".to_string());
        Self {
            ffmpeg,
            dir,
            busy: Arc::new(AtomicBool::new(false)),
        }
    }

    /// Claims the one grab slot; false when a worker is already running.
    pub fn try_begin(&self) -> bool {
        self.busy
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
    }

    /// Releases the grab slot.
    pub fn end(&self) {
        self.busy.store(false, Ordering::Release);
    }

    /// Grabs one still per service that has a video PID. Returns the service
    /// ids whose still was written. A failure for one service never affects
    /// another, and never fails the caller.
    pub fn grab(&self, ts: &[u8], band: &str, freq_hz: u64, services: &[Service]) -> Vec<u16> {
        if ts.len() < 188 {
            return Vec::new();
        }
        if fs::create_dir_all(&self.dir).is_err() {
            return Vec::new();
        }
        let mut written = Vec::new();
        for service in services {
            let (Some(video_pid), Some(pmt_pid)) = (service.video_pid, service.pmt_pid) else {
                continue;
            };
            if video_pid == 0 || pmt_pid == 0 || video_pid == pmt_pid {
                continue;
            }
            let filtered = filter_ts(ts, &[0, pmt_pid, video_pid]);
            if filtered.len() < 188 {
                continue;
            }
            let name = name_for(band, freq_hz, service.service_id);
            let output = self.dir.join(&name);
            let partial = self.dir.join(format!(".{name}.part.jpg"));
            let input = self.dir.join(format!(".{name}.part.ts"));
            if fs::write(&input, &filtered).is_err() {
                continue;
            }
            let ok = self.run(&input, &partial);
            let _ = fs::remove_file(&input);
            if ok {
                match fs::read(&partial) {
                    Ok(bytes) if is_jpeg(&bytes) => {
                        if fs::rename(&partial, &output).is_ok() {
                            written.push(service.service_id);
                            continue;
                        }
                    }
                    _ => {}
                }
            }
            let _ = fs::remove_file(&partial);
        }
        written
    }

    /// Runs one bounded ffmpeg still extraction. True only for exit 0 and a
    /// non-trivial JPEG at `output`.
    fn run(&self, input: &Path, output: &Path) -> bool {
        let _ = fs::remove_file(output);
        let mut child = match Command::new(&self.ffmpeg)
            .args(["-hide_banner", "-loglevel", "error", "-nostdin", "-y", "-i"])
            .arg(input)
            .args([
                "-map",
                "0:v:0",
                "-frames:v",
                "1",
                "-an",
                "-sn",
                "-dn",
                "-vf",
                &format!("scale={THUMB_WIDTH}:-2"),
                "-q:v",
                "3",
                "-f",
                "image2",
            ])
            .arg(output)
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
        {
            Ok(child) => child,
            Err(_) => return false,
        };
        let deadline = Instant::now() + CHILD_TIMEOUT;
        loop {
            match child.try_wait() {
                Ok(Some(status)) => {
                    if !status.success() {
                        return false;
                    }
                    break;
                }
                Ok(None) => {
                    if Instant::now() >= deadline {
                        let _ = child.kill();
                        let _ = child.wait();
                        return false;
                    }
                    thread::sleep(Duration::from_millis(10));
                }
                Err(_) => {
                    let _ = child.kill();
                    let _ = child.wait();
                    return false;
                }
            }
        }
        match fs::metadata(output) {
            Ok(metadata) => metadata.len() >= MIN_JPEG_BYTES as u64,
            Err(_) => false,
        }
    }
}

/// Returns only the 188-byte TS packets whose PID is in `pids`. The first
/// packet grid is resolved from four consecutive sync bytes; a buffer that is
/// not a TS grid yields an empty result. `0x47` is the repaired sync the core
/// stream hands the server, so no wire-format handling is needed here.
pub fn filter_ts(ts: &[u8], pids: &[u16]) -> Vec<u8> {
    let Some(start) = grid_start(ts) else {
        return Vec::new();
    };
    let mut out = Vec::with_capacity(ts.len());
    let mut offset = start;
    while offset + 188 <= ts.len() {
        let packet = &ts[offset..offset + 188];
        if packet[0] == 0x47 {
            let pid = (((packet[1] & 0x1F) as u16) << 8) | packet[2] as u16;
            if pids.contains(&pid) {
                out.extend_from_slice(packet);
            }
        }
        offset += 188;
    }
    out
}

/// The first offset of four consecutive 188-byte sync bytes.
fn grid_start(ts: &[u8]) -> Option<usize> {
    let limit = ts.len().saturating_sub(3 * 188);
    (0..limit.min(188))
        .find(|&offset| (0..4).all(|index| ts.get(offset + index * 188).copied() == Some(0x47)))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn names_round_trip_and_traversal_is_refused() {
        let name = name_for("isdb-t", 473_142_000, 0x429);
        assert_eq!(name, "isdb-t-473142000-1065.jpg");
        assert!(is_valid_name(&name));
        assert_eq!(
            url_for("isdb-t", 473_142_000, 0x429),
            format!("/thumbs/{name}")
        );
        for bad in [
            "../etc/passwd",
            "isdb-t-473142000-1065.jpg/../../x",
            "isdb-t-x-1065.jpg",
            "isdb-t-473142000-.jpg",
            "other-473142000-1065.jpg",
            "isdb-t-473142000-1065.png",
            "/isdb-t-473142000-1065.jpg",
            "isdb-t-473142000-1065.jpg\0",
        ] {
            assert!(!is_valid_name(bad), "{bad:?}");
        }
    }

    #[test]
    fn the_ts_filter_keeps_only_the_named_pids() {
        let mut ts = vec![0u8; 188 * 6];
        for (index, pid) in [0u16, 0x428, 0x111, 0x112, 0x1fff, 0x100]
            .into_iter()
            .enumerate()
        {
            let packet = &mut ts[index * 188..(index + 1) * 188];
            packet[0] = 0x47;
            packet[1] = (pid >> 8) as u8;
            packet[2] = pid as u8;
        }
        let filtered = filter_ts(&ts, &[0, 0x428, 0x111]);
        assert_eq!(filtered.len(), 188 * 3);
        assert_eq!(filtered[0], 0x47);
        assert_eq!(filtered[188 * 2 + 2], 0x11);
    }

    /// Reads the width from a JPEG SOF0/1/2 segment.
    fn jpeg_width(bytes: &[u8]) -> Option<u32> {
        let mut pos = 2usize;
        while pos + 9 < bytes.len() {
            if bytes[pos] != 0xFF {
                pos += 1;
                continue;
            }
            let marker = bytes[pos + 1];
            if marker == 0xD8 || marker == 0xD9 || (0xD0..=0xD7).contains(&marker) {
                pos += 2;
                continue;
            }
            let length = ((bytes[pos + 2] as usize) << 8) | bytes[pos + 3] as usize;
            if matches!(marker, 0xC0 | 0xC1 | 0xC2) {
                let width = ((bytes[pos + 7] as u32) << 8) | bytes[pos + 8] as u32;
                return Some(width);
            }
            pos += 2 + length;
        }
        None
    }

    #[test]
    fn a_jpeg_marker_is_checked() {
        let mut bytes = vec![0u8; MIN_JPEG_BYTES];
        bytes[0] = 0xFF;
        bytes[1] = 0xD8;
        bytes[2] = 0xFF;
        assert!(is_jpeg(&bytes));
        bytes[2] = 0x00;
        assert!(!is_jpeg(&bytes));
    }
}
