/*
 * WASM2 decoder worker.
 * Demuxes the transport stream and runs the single-threaded FFmpeg/Wasm core.
 * The core is only ever touched from this one worker thread; no SharedArrayBuffer,
 * no pthreads, so the page needs no COOP/COEP headers.
 *
 * Two modes:
 *   file  - WASM1 behaviour: fetch demo.ts once, decode on page demand, EOF.
 *   live  - fetch /stream.ts continuously.  Ingest keeps reading the response
 *           so the page stays at the live edge; a bounded TS queue decouples
 *           ingest from the page's demand-driven decode.  If the queue grows
 *           past a few MB the worker aborts the response and reconnects, which
 *           drops the accumulated delay instead of playing further behind.
 */
'use strict';

importScripts('mpegts.js', 'vendor/mpeg2core.js');

let core = null;
let demux = null;
let reader = null;
let eof = false;
let pumping = false;
let started = false;
let mode = 'file';

let needVideo = 0;
let needAudio = 0;          // seconds of audio still wanted
let inPtr = 0;
let inCap = 0;

let videoInfo = null;
let audioInfo = null;
let audioInited = false;
let audioSendErrors = 0;
let decodedFrames = 0;
let decodedAudioFrames = 0;
let totalDecodeMs = 0;
let firstVideoPts = null;
let lastVideoPts = null;

/* ---- live ingest -------------------------------------------------------- */
const LIVE_MAX_QUEUE_BYTES = 5 * 1024 * 1024;   // ~1.3 s at this 30 Mbit/s TS
const LIVE_CONNECT_TIMEOUT_MS = 8000;
const LIVE_STALL_MS = 12000;                    // no bytes at all for 12 s
const LIVE_RETRY_MS = 400;                      // between live-edge reconnects
const LIVE_IDLE_RETRY_MS = 3000;                // 409 stream_not_started retry

let live = null;

/* The C facade stores PTS in a 32-bit int.  A live MPEG-TS PTS is a 33-bit
 * 90 kHz counter (already ~1.76e9 here), so passing it raw would wrap after
 * ~70 minutes.  Rebase to a small per-session offset on the way in and add
 * the base back on the way out; the page only ever compares PTS values. */
let ptsBase = null;
let ptsLastRaw = 0;
let ptsUnwrap = 0;
function normPts(raw) {
  raw = Number(raw) || 0;
  if (ptsLastRaw && raw > 0 && raw < ptsLastRaw - 0x20000000) {
    ptsUnwrap += 0x200000000;          // 2^33: the MPEG-TS PTS clock wrapped
  }
  if (raw > 0) ptsLastRaw = raw;
  const abs = raw + ptsUnwrap;
  if (ptsBase === null) ptsBase = abs;
  let v = abs - ptsBase;
  if (v > 0x7ff00000 || v < -0x7ff00000) {
    // More than ~6 hours from the base (channel change after a long run):
    // start a new offset and tell the page to rebase its clock.
    ptsBase = abs;
    v = 0;
    self.postMessage({ type: 'pts-reset' });
  }
  return v;
}
function denormPts(v) { return v + (ptsBase || 0); }

const pools = new Map();    // byteLength -> ArrayBuffer[]
function acquire(size) {
  const a = pools.get(size);
  if (a && a.length) return a.pop();
  return new ArrayBuffer(size);
}
function release(buf) {
  if (!buf || !(buf instanceof ArrayBuffer)) return;
  let a = pools.get(buf.byteLength);
  if (!a) { a = []; pools.set(buf.byteLength, a); }
  if (a.length < 16) a.push(buf);
}
function ensureInput(n) {
  if (n <= inCap) return;
  if (inPtr) core._free(inPtr);
  inCap = Math.max(n, 256 * 1024);
  inPtr = core._malloc(inCap);
  if (!inPtr) throw new Error('wasm malloc failed');
}
function copyPlane(ptr, stride, w, h) {
  const buf = acquire(w * h);
  const dst = new Uint8Array(buf);
  const src = core.HEAPU8;
  for (let y = 0; y < h; y++) {
    dst.set(src.subarray(ptr + y * stride, ptr + y * stride + w), y * w);
  }
  return buf;
}
function chromaDims(fmt, w, h) {
  // 0/12 = 420, 4/13 = 422, 5/14 = 444
  if (fmt === 0 || fmt === 12) return [(w + 1) >> 1, (h + 1) >> 1];
  if (fmt === 4 || fmt === 13) return [(w + 1) >> 1, h];
  return [w, h];
}

function decodeVideo(au, pts, dts) {
  ensureInput(au.length + 64);
  core.HEAPU8.set(au, inPtr);
  const npts = normPts(pts);
  const ndts = npts + ((dts || pts) - pts);
  const t0 = performance.now();
  let r = core._w_send_video(inPtr, au.length, npts, ndts);
  if (r < 0 && r !== -11) {
    // Mid-stream joins and live-edge splices can lose references; FFmpeg
    // conceals those frames.  Only a persistent error is worth surfacing.
    self.postMessage({ type: 'warn', message: 'video send ' + r + ' at pts ' + pts });
  }
  while ((r = core._w_receive_video()) === 1) {
    const w = core._w_video_width();
    const h = core._w_video_height();
    const fmt = core._w_video_format();
    const [cw, ch] = chromaDims(fmt, w, h);
    const y = copyPlane(core._w_video_plane(0), core._w_video_stride(0), w, h);
    const u = copyPlane(core._w_video_plane(1), core._w_video_stride(1), cw, ch);
    const v = copyPlane(core._w_video_plane(2), core._w_video_stride(2), cw, ch);
    const dt = performance.now() - t0;
    decodedFrames++;
    totalDecodeMs += dt;
    const fpts = denormPts(core._w_video_pts());
    if (firstVideoPts === null) firstVideoPts = fpts;
    lastVideoPts = fpts;
    self.postMessage({
      type: 'frame',
      y, u, v, w, h, cw, ch, pixFmt: fmt, pts: fpts,
      interlaced: !!core._w_video_interlaced(),
      decodeMs: dt
    }, [y, u, v]);
    needVideo--;
  }
  if (mode === 'live' && live) markProgress();
  if (mode === 'live' && live && live.state !== 'playing') {
    live.state = 'playing';
    live.detail = '';
    postLive(true);
  }
}

function decodeAudio(raw, info) {
  if (!audioInited) {
    const r = core._w_init_audio(info.profile, info.rate, info.channels);
    if (r !== 0) {
      self.postMessage({ type: 'error', message: 'audio init failed ' + r });
      return;
    }
    audioInited = true;
    audioInfo = { rate: info.rate, channels: info.channels, profile: info.profile };
    self.postMessage({ type: 'audio-meta', audio: audioInfo });
  }
  ensureInput(raw.length + 64);
  core.HEAPU8.set(raw, inPtr);
  const napts = normPts(info.pts);
  let r = core._w_send_audio(inPtr, raw.length, napts);
  if (r < 0 && r !== -11) {
    // Corrupt AAC at a live join, or a stream whose audio profile changed.
    // This is not fatal to the picture; do not put the page into ERROR.
    audioSendErrors++;
    if (audioSendErrors === 1 || audioSendErrors % 200 === 0) {
      self.postMessage({ type: 'warn', message: 'audio send ' + r + ' (' + audioSendErrors + ' so far)' });
    }
  }
  let got = 0;
  while ((r = core._w_receive_audio()) === 1) {
    const n = core._w_audio_samples();
    const ch = core._w_audio_channels();
    const rate = core._w_audio_rate();
    const src = new Float32Array(core.HEAPF32.buffer, core._w_audio_data(), n * ch);
    const pcm = new Float32Array(n * ch);
    pcm.set(src);
    decodedAudioFrames++;
    got++;
    if (mode === 'live') markProgress();
    needAudio -= n / rate;
    self.postMessage({
      type: 'audio', pcm: pcm.buffer, samples: n, channels: ch, rate,
      pts: denormPts(core._w_audio_pts())
    }, [pcm.buffer]);
  }
  // If a frame produced no output at all, still advance the audio demand so
  // one corrupt frame cannot starve the ingest loop forever.
  if (!got) needAudio -= 1024 / (info.rate || 48000);
}

function makeDemux() {
  return new MpegTS.Demuxer({
    onStreams(s) { markProgress(); self.postMessage({ type: 'streams', streams: s }); },
    onVideoInfo(info) {
      videoInfo = info;
      markProgress();
      self.postMessage({ type: 'video-meta', video: info });
    },
    onVideoAU(au, pts, dts) {
      // After a live (re)connect the first PES is usually mid-GOP.  Wait for
      // a sequence header so the decoder starts on a clean sequence.
      if (mode === 'live' && live && live.needSeq) {
        if (MpegTS.findStartCode(au, 0xb3, 0) < 0) return;
        live.needSeq = false;
      }
      decodeVideo(au, pts, dts);
    },
    onAudioFrame(raw, info) { decodeAudio(raw, info); },
    onError(e) { self.postMessage({ type: 'warn', message: e }); }
  });
}

/* ---- file mode (unchanged WASM1 demand pump) ---------------------------- */
async function pump() {
  if (pumping || eof || !started || !reader) return;
  pumping = true;
  try {
    while (!eof && (needVideo > 0 || needAudio > 0)) {
      const { done, value } = await reader.read();
      if (done) {
        demux.flush();
        core._w_drain_video();
        let r;
        while ((r = core._w_receive_video()) === 1) {
          const w = core._w_video_width(), h = core._w_video_height(), fmt = core._w_video_format();
          const [cw, ch] = chromaDims(fmt, w, h);
          const y = copyPlane(core._w_video_plane(0), core._w_video_stride(0), w, h);
          const u = copyPlane(core._w_video_plane(1), core._w_video_stride(1), cw, ch);
          const v = copyPlane(core._w_video_plane(2), core._w_video_stride(2), cw, ch);
          decodedFrames++;
          self.postMessage({
            type: 'frame', y, u, v, w, h, cw, ch, pixFmt: fmt,
            pts: denormPts(core._w_video_pts()), interlaced: !!core._w_video_interlaced(), decodeMs: 0
          }, [y, u, v]);
        }
        core._w_drain_audio();
        while (core._w_receive_audio() === 1) {
          const n = core._w_audio_samples(), ch = core._w_audio_channels(), rate = core._w_audio_rate();
          const src = new Float32Array(core.HEAPF32.buffer, core._w_audio_data(), n * ch);
          const pcm = new Float32Array(n * ch); pcm.set(src);
          self.postMessage({ type: 'audio', pcm: pcm.buffer, samples: n, channels: ch, rate, pts: denormPts(core._w_audio_pts()) }, [pcm.buffer]);
        }
        eof = true;
        self.postMessage({
          type: 'eof', decodedFrames, decodedAudioFrames,
          firstVideoPts, lastVideoPts,
          avgDecodeMs: decodedFrames ? totalDecodeMs / decodedFrames : 0
        });
        break;
      }
      demux.push(value);
    }
  } catch (e) {
    self.postMessage({ type: 'error', message: String(e && e.stack || e) });
  } finally {
    pumping = false;
  }
}

/* ---- live mode ---------------------------------------------------------- */
function postLive(force) {
  if (!live) return;
  const now = performance.now();
  if (!force && now - live.lastPost < 250) return;
  live.lastPost = now;
  self.postMessage({
    type: 'live',
    state: live.state,
    detail: live.detail,
    queueBytes: live.qbytes,
    queueChunks: live.queue.length,
    receivedBytes: live.total,
    reconnects: live.reconnects,
    droppedBytes: live.dropped,
    paused: live.paused,
    uptimeMs: Math.round(now - live.t0),
    demuxPackets: demux ? demux.packets : 0,
    demuxBytes: demux ? demux.bytesIn : 0,
    pmtPid: demux ? demux.pmtPid : -1,
    videoPid: demux ? demux.videoPid : -1,
    videoAUs: demux ? demux.videoAUs : 0,
    demuxAudio: demux ? demux.audioFrames : 0
  });
}

function markProgress() {
  if (live) live.lastProgress = performance.now();
}

function describeHttp(status, body) {
  let code = '';
  try {
    const j = JSON.parse(body);
    code = j.error || j.code || '';
  } catch (e) { /* not JSON */ }
  if (status === 409) return code ? 'stream_not_started (' + code + ')' : 'stream not started';
  if (status === 404) return 'stream endpoint not found';
  if (status >= 500) return 'watch server error ' + status + (code ? ' (' + code + ')' : '');
  return 'stream.ts ' + status + (code ? ' (' + code + ')' : '');
}

function sleep(ms) {
  return new Promise((r) => setTimeout(r, ms));
}

/* Abort the current response and mark the next loop pass as a reconnect. */
function dropConnection(reason) {
  if (!live) return;
  live.detail = reason;
  live.state = 'reconnecting';
  live.dropped += live.qbytes;
  live.qbytes = 0;
  live.queue.length = 0;
  try { if (live.ac) live.ac.abort(); } catch (e) { /* ignore */ }
  postLive(true);
}

function drainLive() {
  if (!live || live.paused) return;
  while (live.queue.length && (needVideo > 0 || needAudio > 0)) {
    const chunk = live.queue.shift();
    live.qbytes -= chunk.length;
    demux.push(chunk);
  }
  postLive(false);
}

async function liveRead() {
  for (;;) {
    if (!live || live.stopped) return;
    let timer = 0;
    const stall = new Promise((_, reject) => {
      timer = setTimeout(() => reject(new Error('no data for 12 s')), LIVE_STALL_MS);
    });
    let res;
    try {
      res = await Promise.race([live.reader.read(), stall]);
    } finally {
      clearTimeout(timer);
    }
    const { done, value } = res;
    if (done) { dropConnection('upstream closed the stream'); return; }
    if (!value || !value.length) continue;
    live.lastData = performance.now();
    if (live.paused) {
      // Keep draining the socket while hidden so we do not accumulate a
      // multi-second backlog; the demuxer is reset on resume.
      live.dropped += value.length;
      continue;
    }
    live.total += value.length;
    live.queue.push(value);
    live.qbytes += value.length;
    if (live.qbytes > LIVE_MAX_QUEUE_BYTES) {
      dropConnection('live edge: input queue ' +
        (live.qbytes / (1024 * 1024)).toFixed(1) + ' MB, decoder behind');
      return;
    }
    drainLive();
    if (!live.paused && performance.now() - live.lastProgress > 8000) {
      dropConnection('no decodable data for 8 s (stream may be scrambled or between services)');
      return;
    }
  }
}

async function liveStart(url) {
  live = {
    url, stopped: false, ac: null, reader: null,
    queue: [], qbytes: 0, total: 0,
    reconnects: 0, dropped: 0,
    state: 'connecting', detail: 'opening /stream.ts',
    needSeq: true, paused: false,
    t0: performance.now(), lastPost: 0, lastData: 0,
    lastProgress: performance.now()
  };
  postLive(true);

  while (!live.stopped) {
    let httpOk = false;
    try {
      live.ac = new AbortController();
      const ac = live.ac;
      let timer = 0;
      const to = new Promise((_, reject) => {
        timer = setTimeout(() => reject(new Error('connect timeout')), LIVE_CONNECT_TIMEOUT_MS);
      });
      let resp;
      try {
        resp = await Promise.race([
          fetch(live.url, { cache: 'no-store', signal: ac.signal }),
          to
        ]);
      } finally {
        clearTimeout(timer);
      }

      if (!resp.ok) {
        const body = await resp.text().catch(() => '');
        live.state = resp.status === 409 ? 'idle' : 'error';
        live.detail = describeHttp(resp.status, body);
        postLive(true);
        await sleep(resp.status === 409 ? LIVE_IDLE_RETRY_MS : 2000);
        continue;
      }

      httpOk = true;
      live.reader = resp.body.getReader();
      live.queue.length = 0;
      live.qbytes = 0;
      live.needSeq = true;
      live.lastProgress = performance.now();
      live.state = 'buffering';
      live.detail = 'stream open, waiting for a sequence header';
      postLive(true);
      await liveRead();
    } catch (e) {
      if (!live || live.stopped) break;
      live.detail = String((e && e.message) || e);
    } finally {
      try { if (live.ac) live.ac.abort(); } catch (e) { /* ignore */ }
    }

    if (!live || live.stopped) break;
    if (httpOk || !live.detail) {
      live.reconnects++;
      live.state = 'reconnecting';
      if (!live.detail) live.detail = 'stream ended';
      postLive(true);
      await sleep(LIVE_RETRY_MS);
    } else {
      // Connection-level failure (proxy down, upstream unreachable).
      live.reconnects++;
      live.state = 'reconnecting';
      postLive(true);
      await sleep(1000);
    }
    if (live) live.detail = '';
  }
}

/* ---- start / messages --------------------------------------------------- */
async function start(msg) {
  if (started) return;
  started = true;
  mode = msg.mode === 'live' ? 'live' : 'file';
  core = await createMpeg2Core({ locateFile: f => 'vendor/' + f });
  if (core._w_init_video(2) !== 0) throw new Error('video decoder init failed');
  inPtr = core._malloc(256 * 1024);
  inCap = 256 * 1024;

  needVideo = msg.video || 8;
  needAudio = msg.audio || 1.6;

  demux = makeDemux();

  if (mode === 'live') {
    liveStart(msg.url || 'stream.ts').catch((e) => {
      self.postMessage({ type: 'error', message: 'live start: ' + String(e && e.stack || e) });
    });
    return;
  }

  const resp = await fetch(msg.url, { cache: 'no-store' });
  if (!resp.ok) throw new Error('fetch ' + resp.status + ' for ' + msg.url);
  reader = resp.body.getReader();
  pump();
}

self.onmessage = async (e) => {
  const m = e.data;
  try {
    if (m.type === 'start') await start(m);
    else if (m.type === 'demand') {
      needVideo = Math.max(-24, Math.min(12, needVideo + (m.video || 0)));
      needAudio = Math.min(1.8, needAudio + (m.audio || 0));
      if (mode === 'live') drainLive();
      else pump();
    } else if (m.type === 'recycle') {
      for (const b of m.buffers || []) release(b);
    } else if (m.type === 'live-pause') {
      if (live) {
        live.paused = true;
        live.queue.length = 0;
        live.qbytes = 0;
        postLive(true);
      }
    } else if (m.type === 'live-resume') {
      if (live) {
        live.paused = false;
        demux = makeDemux();
        live.needSeq = true;
        postLive(true);
      }
    }
  } catch (err) {
    self.postMessage({ type: 'error', message: String(err && err.stack || err) });
  }
};
