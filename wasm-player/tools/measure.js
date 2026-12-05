#!/usr/bin/env node
/*
 * Headless decode measurement: same mpegts.js demuxer + same Wasm core as the page.
 * Usage: node tools/measure.js [demo.ts] [--png out.png] [--frame N]
 */
'use strict';
const fs = require('fs');
const path = require('path');
const zlib = require('zlib');
const MpegTS = require('../mpegts.js');

const ROOT = path.resolve(__dirname, '..');
const args = process.argv.slice(2);
const file = args[0] && !args[0].startsWith('--') ? args[0] : path.join(ROOT, 'demo.ts');
let pngOut = path.join(ROOT, 'decoded-frame.png');
let pngFrame = 100;
for (let i = 0; i < args.length; i++) {
  if (args[i] === '--png') pngOut = args[++i];
  if (args[i] === '--frame') pngFrame = parseInt(args[++i], 10);
  if (args[i] === '--no-png') pngFrame = -1;
}

function crc32(buf) {
  let c, table = crc32.table;
  if (!table) {
    table = crc32.table = new Int32Array(256);
    for (let n = 0; n < 256; n++) {
      c = n;
      for (let k = 0; k < 8; k++) c = (c & 1) ? (0xedb88320 ^ (c >>> 1)) : (c >>> 1);
      table[n] = c;
    }
  }
  c = -1;
  for (let i = 0; i < buf.length; i++) c = table[(c ^ buf[i]) & 0xff] ^ (c >>> 8);
  return (c ^ -1) >>> 0;
}
function pngChunk(type, data) {
  const len = Buffer.alloc(4); len.writeUInt32BE(data.length);
  const td = Buffer.concat([Buffer.from(type, 'ascii'), data]);
  const crc = Buffer.alloc(4); crc.writeUInt32BE(crc32(td));
  return Buffer.concat([len, td, crc]);
}
function writePNG(file, w, h, rgb) {
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(w, 0); ihdr.writeUInt32BE(h, 4);
  ihdr[8] = 8; ihdr[9] = 2; // 8-bit RGB
  const raw = Buffer.alloc((w * 3 + 1) * h);
  for (let y = 0; y < h; y++) {
    raw[y * (w * 3 + 1)] = 0;
    rgb.copy ? rgb.copy(raw, y * (w * 3 + 1) + 1, y * w * 3, (y + 1) * w * 3)
             : raw.set(rgb.subarray(y * w * 3, (y + 1) * w * 3), y * (w * 3 + 1) + 1);
  }
  const out = Buffer.concat([
    Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]),
    pngChunk('IHDR', ihdr),
    pngChunk('IDAT', zlib.deflateSync(raw, { level: 6 })),
    pngChunk('IEND', Buffer.alloc(0))
  ]);
  fs.writeFileSync(file, out);
  return out.length;
}

function yuvToRgb(y, u, v, w, h, chromaW, chromaH, pixFmt) {
  const out = Buffer.alloc(w * h * 3);
  const cw = chromaW, ch = chromaH;
  for (let yy = 0; yy < h; yy++) {
    const cy = pixFmt === 420 ? (yy >> 1) : yy;
    for (let xx = 0; xx < w; xx++) {
      const cx = pixFmt === 420 || pixFmt === 422 ? (xx >> 1) : xx;
      const Y = y[yy * w + xx];
      const U = u[cy * cw + cx] - 128;
      const V = v[cy * cw + cx] - 128;
      const yf = (Y - 16) * 1.164;
      let r = yf + 1.7927 * V;
      let g = yf - 0.2132 * U - 0.5329 * V;
      let b = yf + 2.1124 * U;
      const o = (yy * w + xx) * 3;
      out[o] = r < 0 ? 0 : r > 255 ? 255 : r | 0;
      out[o + 1] = g < 0 ? 0 : g > 255 ? 255 : g | 0;
      out[o + 2] = b < 0 ? 0 : b > 255 ? 255 : b | 0;
    }
  }
  return out;
}

(async () => {
  const createCore = require(path.join(ROOT, 'vendor/mpeg2core.js'));
  const core = await createCore({ locateFile: f => path.join(ROOT, 'vendor', f) });
  if (core._w_init_video(2) !== 0) throw new Error('video decoder init failed');
  let audioInited = false;
  let frames = 0, framesInterlaced = 0, audioFrames = 0, audioSamples = 0, audioSent = 0;
  let videoDecodeMs = 0, audioDecodeMs = 0, sendCalls = 0;
  let width = 0, height = 0, pixFmt = -1;
  let firstPts = null, lastPts = null, firstAudioPts = null, lastAudioPts = null;
  let pngWritten = null;
  const inPtr = core._malloc(2 * 1024 * 1024);
  if (!inPtr) throw new Error('malloc failed');
  const wall0 = process.hrtime.bigint();

  function copyIn(u8) {
    const p = core.HEAPU8;
    p.set(u8, inPtr);
  }

  const demux = new MpegTS.Demuxer({
    onVideoInfo(info) { if (!width) console.log(`[demux] video ${info.width}x${info.height} @ ${info.fps}fps (code ${info.frameRateCode})`); },
    onStreams(s) { if (frames === 0) console.log(`[demux] video pid ${s.videoPid}, audio pid ${s.audioPid} (types ${s.videoType}/${s.audioType})`); },
    onVideoAU(au, pts) {
      copyIn(au);
      const t0 = process.hrtime.bigint();
      let r = core._w_send_video(inPtr, au.length, pts, pts);
      sendCalls++;
      if (r < 0 && r !== -11) console.log('send video error', r, 'au', au.length, 'pts', pts);
      while ((r = core._w_receive_video()) === 1) {
        const w = core._w_video_width(), h = core._w_video_height();
        const fmt = core._w_video_format();
        const il = core._w_video_interlaced();
        width = w; height = h; pixFmt = fmt;
        if (il) framesInterlaced++;
        if (firstPts === null) firstPts = core._w_video_pts();
        lastPts = core._w_video_pts();
        frames++;
        const chromaW = (fmt === 420 || fmt === 422) ? (w + 1) >> 1 : w;
        const chromaH = fmt === 420 ? (h + 1) >> 1 : h;
        if (pngFrame > 0 && frames === pngFrame) {
          const planes = [];
          for (let pi = 0; pi < 3; pi++) {
            const ptr = core._w_video_plane(pi), stride = core._w_video_stride(pi);
            const pw = pi === 0 ? w : chromaW, ph = pi === 0 ? h : chromaH;
            const dst = Buffer.alloc(pw * ph);
            for (let yy = 0; yy < ph; yy++) {
              Buffer.from(core.HEAPU8.buffer, ptr + yy * stride, pw).copy(dst, yy * pw);
            }
            planes.push(dst);
          }
          const rgb = yuvToRgb(planes[0], planes[1], planes[2], w, h, chromaW, chromaH, fmt);
          const bytes = writePNG(pngOut, w, h, rgb);
          pngWritten = { file: pngOut, frame: frames, bytes, pts: core._w_video_pts() };
        }
      }
      videoDecodeMs += Number(process.hrtime.bigint() - t0) / 1e6;
    },
    onAudioFrame(raw, info) {
      if (!audioInited) {
        const r = core._w_init_audio(info.profile, info.rate, info.channels);
        if (r !== 0) throw new Error('audio decoder init failed: ' + r);
        audioInited = true;
        console.log(`[demux] audio AAC profile ${info.profile}, ${info.rate} Hz, ${info.channels} ch`);
      }
      copyIn(raw);
      const t0 = process.hrtime.bigint();
      let r = core._w_send_audio(inPtr, raw.length, info.pts);
      audioSent++;
      if (r < 0 && r !== -11) console.log('send audio error', r, 'frame', audioSent, 'pts', info.pts, 'len', raw.length);
      while ((r = core._w_receive_audio()) === 1) {
        const n = core._w_audio_samples(), ch = core._w_audio_channels();
        audioFrames++; audioSamples += n;
        if (firstAudioPts === null) firstAudioPts = core._w_audio_pts();
        lastAudioPts = core._w_audio_pts();
      }
      audioDecodeMs += Number(process.hrtime.bigint() - t0) / 1e6;
    }
  });

  const buf = fs.readFileSync(file);
  const CHUNK = 188 * 1024;
  const tRead0 = process.hrtime.bigint();
  for (let i = 0; i < buf.length; i += CHUNK) demux.push(buf.subarray(i, Math.min(i + CHUNK, buf.length)));
  demux.flush();
  // Drain delayed frames.
  if (core._w_drain_video() >= 0) {
    while (core._w_receive_video() === 1) {
      const w = core._w_video_width(), h = core._w_video_height(), fmt = core._w_video_format();
      width = w; height = h; pixFmt = fmt;
      frames++; lastPts = core._w_video_pts();
    }
  }
  const wallMs = Number(process.hrtime.bigint() - wall0) / 1e6;
  core._free(inPtr);
  core._w_close();

  const pixNames = { 0: 'yuv420p', 4: 'yuv422p', 5: 'yuv444p', 12: 'yuvj420p', 13: 'yuvj422p', 14: 'yuvj444p' };
  const videoDur = (lastPts - firstPts) / 90000;
  const audioDur = audioSamples / 48000;
  const res = {
    file: path.relative(ROOT, file), bytes: buf.length,
    video: {
      width, height, pixFmt, pixFmtName: pixNames[pixFmt] || String(pixFmt),
      frames, framesInterlaced, firstPts, lastPts,
      streamDurationSec: +(videoDur).toFixed(3),
      avgDecodeMs: +(videoDecodeMs / frames).toFixed(3),
      decodeFps: +(frames / (videoDecodeMs / 1000)).toFixed(2),
      wallFps: +(frames / (wallMs / 1000)).toFixed(2),
      realtimeFactorAt25: +((frames / (videoDecodeMs / 1000)) / 25).toFixed(2),
      totalDecodeMs: +videoDecodeMs.toFixed(1)
    },
    audio: {
      frames: audioFrames, samples: audioSamples, durationSec: +audioDur.toFixed(3),
      firstPts, lastPts: lastAudioPts,
      avgDecodeMsPerFrame: +(audioDecodeMs / Math.max(1, audioFrames)).toFixed(3),
      totalDecodeMs: +audioDecodeMs.toFixed(1)
    },
    wallMs: +wallMs.toFixed(1),
    demuxMs: +(wallMs - videoDecodeMs - audioDecodeMs).toFixed(1),
    png: pngWritten
  };
  console.log(JSON.stringify(res, null, 2));
  fs.writeFileSync(path.join(ROOT, 'measure-last.json'), JSON.stringify(res, null, 2) + '\n');
})().catch(e => { console.error(e); process.exit(1); });
