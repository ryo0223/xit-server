/*
 * Minimal MPEG-TS demuxer for the WASM1 prototype.
 * Handles PAT/PMT, PES reassembly, MPEG-2 access-unit splitting and ADTS AAC.
 * No dependencies; usable as a classic script (self.MpegTS) or CommonJS module.
 */
(function (root, factory) {
  if (typeof module === 'object' && module.exports) module.exports = factory();
  else root.MpegTS = factory();
})(typeof self !== 'undefined' ? self : this, function () {
  'use strict';

  var ADTS_RATES = [96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
                    16000, 12000, 11025, 8000, 7350, 0, 0, 0];

  function concat(a, b) {
    if (!a.length) return b;
    if (!b.length) return a;
    var out = new Uint8Array(a.length + b.length);
    out.set(a, 0); out.set(b, a.length);
    return out;
  }

  function findStartCode(buf, code, from) {
    from = from || 0;
    for (var i = from; i + 3 < buf.length; i++) {
      if (buf[i] === 0 && buf[i + 1] === 0 && buf[i + 2] === 1 && buf[i + 3] === code) return i;
    }
    return -1;
  }

  function readPts(b, o) {
    return (((b[o] >> 1) & 7) << 30) | (b[o + 1] << 22) |
           ((b[o + 2] >> 1) << 15) | (b[o + 3] << 7) | (b[o + 4] >> 1);
  }

  /* ADTS header validation.  A live join starts in the middle of a PES, and
   * a bare 0xFFF search can lock onto random compressed bytes.  Requiring a
   * plausible header (sync, layer 00, a defined sample-rate index and a
   * channel configuration) plus, when available, a second valid header at
   * the computed frame boundary rejects those false locks. */
  function parseAdtsHeader(b, off) {
    if (off + 7 > b.length) return null;
    if (b[off] !== 0xff || (b[off + 1] & 0xf6) !== 0xf0) return null;
    var sfi = (b[off + 2] >> 2) & 0xf;
    if (sfi > 12) return null;
    var ch = ((b[off + 2] & 1) << 2) | (b[off + 3] >> 6);
    if (ch < 1 || ch > 7) return null;
    var protAbsent = b[off + 1] & 1;
    var hlen = protAbsent ? 7 : 9;
    var frameLen = ((b[off + 3] & 3) << 11) | (b[off + 4] << 3) | (b[off + 5] >> 5);
    if (frameLen < hlen || frameLen > 8191) return null;
    return {
      hlen: hlen, frameLen: frameLen, profile: (b[off + 2] >> 6) & 3,
      sfi: sfi, channels: ch, rate: ADTS_RATES[sfi]
    };
  }

  /* MPEG-2 sequence header, for reporting and frame-duration estimates. */
  function parseSeqHeader(es) {
    var i = findStartCode(es, 0xb3, 0);
    if (i < 0 || i + 8 > es.length) return null;
    var b = es, o = i + 4;
    var w = (b[o] << 4) | (b[o + 1] >> 4);
    var h = ((b[o + 1] & 15) << 8) | b[o + 2];
    var frc = b[o + 3] & 15;
    var fps = [0, 24000 / 1001, 24, 25, 30000 / 1001, 30, 50, 60000 / 1001, 60][frc] || 25;
    return { width: w, height: h, frameRateCode: frc, fps: fps };
  }

  function Demuxer(opts) {
    opts = opts || {};
    this.onVideoAU = opts.onVideoAU || function () {};
    this.onAudioFrame = opts.onAudioFrame || function () {};
    this.onStreams = opts.onStreams || function () {};
    this.onVideoInfo = opts.onVideoInfo || function () {};
    this.onError = opts.onError || function () {};

    this.pmtPid = -1;
    this.programNumber = -1;   // DVB/ISDB service id of the selected PMT
    this.videoPid = -1;
    this.audioPid = -1;
    this.videoType = -1;
    this.audioType = -1;
    this.videoInfo = null;

    this._sections = {};       // pid -> Uint8Array
    this._pes = {};            // pid -> {chunks, len, pts, dts, isVideo}
    this._vPending = new Uint8Array(0);
    this._vPendingPts = 0;
    this._vFrameDur = 3600;    // 90 kHz units, refined from sequence header
    this._aBuf = new Uint8Array(0);
    this._aNextPts = 0;
    this._aHavePts = false;

    this.bytesIn = 0;
    this.packets = 0;
    this.videoAUs = 0;
    this.audioFrames = 0;
    this.discontinuities = 0;
    this.lastCc = {};
  }

  Demuxer.prototype.push = function (chunk) {
    if (!chunk || !chunk.length) return;
    this.bytesIn += chunk.length;
    var data = this._rem && this._rem.length ? concat(this._rem, chunk) : chunk;
    var off = 0;
    while (off + 188 <= data.length) {
      if (data[off] !== 0x47) {
        // Resynchronise: find next plausible sync.
        var found = -1;
        for (var k = off + 1; k + 188 <= data.length; k++) {
          if (data[k] === 0x47 && (k + 376 >= data.length || data[k + 188] === 0x47)) { found = k; break; }
        }
        if (found < 0) { off = data.length; break; }
        off = found;
        continue;
      }
      this._packet(data, off);
      off += 188;
    }
    this._rem = data.subarray(off);
  };

  Demuxer.prototype._packet = function (b, o) {
    this.packets++;
    var pusi = (b[o + 1] & 0x40) !== 0;
    var pid = ((b[o + 1] & 0x1f) << 8) | b[o + 2];
    var afc = (b[o + 3] >> 4) & 3;
    var cc = b[o + 3] & 15;
    if (this.lastCc[pid] !== undefined && ((this.lastCc[pid] + 1) & 15) !== cc && afc & 1) {
      // Continuity errors are common in captures; count but keep going.
      this.discontinuities++;
    }
    this.lastCc[pid] = cc;
    var p = o + 4;
    var disc = false;
    if (afc & 2) {
      if (p >= o + 188) return;
      disc = (b[p + 1] & 0x80) !== 0;
      p = p + 1 + b[p];
    }
    if (!(afc & 1) || p >= o + 188) return;
    var payload = b.subarray(p, o + 188);
    if (pid === 0x1fff) return;

    if (pid === 0 || pid === this.pmtPid) {
      this._section(pid, payload, pusi);
      return;
    }
    if (pid === this.videoPid) this._pesPacket(pid, payload, pusi, true, disc);
    else if (pid === this.audioPid) this._pesPacket(pid, payload, pusi, false, disc);
  };

  Demuxer.prototype._section = function (pid, payload, pusi) {
    var buf = this._sections[pid] || new Uint8Array(0);
    if (pusi) {
      var ptr = payload[0];
      buf = payload.subarray(1 + ptr);
    } else {
      buf = concat(buf, payload);
    }
    while (buf.length >= 3) {
      var len = ((buf[1] & 0x0f) << 8) | buf[2];
      var total = 3 + len;
      if (buf.length < total) break;
      this._sectionComplete(pid, buf.subarray(0, total));
      buf = buf.subarray(total);
    }
    this._sections[pid] = buf;
  };

  Demuxer.prototype._sectionComplete = function (pid, s) {
    var tid = s[0];
    if (tid === 0) {
      for (var i = 8; i + 4 <= s.length - 4; i += 4) {
        var prog = (s[i] << 8) | s[i + 1];
        var ppid = ((s[i + 2] & 0x1f) << 8) | s[i + 3];
        if (prog !== 0 && this.pmtPid < 0) {
          this.pmtPid = ppid;
          this.programNumber = prog;
        }
      }
    } else if (tid === 2) {
      var pcr = ((s[8] & 0x1f) << 8) | s[9];
      var pil = ((s[10] & 0x0f) << 8) | s[11];
      var k = 12 + pil;
      var v = -1, a = -1, vt = -1, at = -1;
      while (k + 5 <= s.length - 4) {
        var st = s[k];
        var ep = ((s[k + 1] & 0x1f) << 8) | s[k + 2];
        var el = ((s[k + 3] & 0x0f) << 8) | s[k + 4];
        k += 5;
        if (st === 0x02) { v = ep; vt = st; }
        else if (st === 0x0f || st === 0x11 || st === 0x03 || st === 0x04) { if (a < 0) { a = ep; at = st; } }
        k += el;
      }
      if ((v >= 0 || a >= 0) && (v !== this.videoPid || a !== this.audioPid)) {
        this.videoPid = v; this.audioPid = a;
        this.videoType = vt; this.audioType = at;
        this.onStreams({ videoPid: v, audioPid: a, videoType: vt, audioType: at, pcrPid: pcr,
                         programNumber: this.programNumber });
      }
    }
  };

  Demuxer.prototype._pesPacket = function (pid, payload, pusi, isVideo, disc) {
    if (pusi) {
      this._flushPes(pid);
      if (disc && !isVideo) { this._aBuf = new Uint8Array(0); this._aHavePts = false; }
      var e = { chunks: [], len: 0, pts: 0, dts: 0, isVideo: isVideo, started: true };
      // Parse PES header now.
      if (payload.length >= 9 && payload[0] === 0 && payload[1] === 0 && payload[2] === 1) {
        var flags = payload[7];
        var hl = payload[8];
        var dataStart = 9 + hl;
        if (flags & 0x80 && payload.length >= 14) e.pts = readPts(payload, 9);
        if (flags & 0x40 && payload.length >= 19) e.dts = readPts(payload, 14);
        else e.dts = e.pts;
        if (dataStart < payload.length) {
          e.chunks.push(payload.subarray(dataStart));
          e.len += payload.length - dataStart;
        }
      } else {
        e.chunks.push(payload); e.len += payload.length;
      }
      this._pes[pid] = e;
    } else {
      var cur = this._pes[pid];
      if (!cur) return;
      cur.chunks.push(payload); cur.len += payload.length;
    }
  };

  Demuxer.prototype._flushPes = function (pid) {
    var e = this._pes[pid];
    if (!e || !e.len) { delete this._pes[pid]; return; }
    var out = new Uint8Array(e.len), p = 0;
    for (var i = 0; i < e.chunks.length; i++) { out.set(e.chunks[i], p); p += e.chunks[i].length; }
    delete this._pes[pid];
    if (e.isVideo) this._videoPes(out, e.pts, e.dts);
    else this._audioPes(out, e.pts);
  };

  Demuxer.prototype._videoPes = function (es, pts, dts) {
    if (!this.videoInfo) {
      var info = parseSeqHeader(es);
      if (info) {
        this.videoInfo = info;
        if (info.fps) this._vFrameDur = 90000 / info.fps;
        this.onVideoInfo(info);
      }
    }
    var firstPic = findStartCode(es, 0x00, 0);
    if (this._vPending.length) {
      if (firstPic >= 0) {
        // Split any tail of the previous picture from the next picture's prefix.
        var split = firstPic;
        var seq = findStartCode(es, 0xb3, 0);
        var gop = findStartCode(es, 0xb8, 0);
        if (seq >= 0 && seq < split) split = seq;
        if (gop >= 0 && gop < split) split = gop;
        this._emitVideo(concat(this._vPending, es.subarray(0, split)), this._vPendingPts, dts);
        this._vPending = es.subarray(split);
        this._vPendingPts = pts;
      } else {
        this._vPending = concat(this._vPending, es);
      }
    } else {
      this._vPending = es;
      this._vPendingPts = pts;
    }
    // Split multiple pictures carried in one PES (not the case in the demo, but safe).
    for (;;) {
      var p1 = findStartCode(this._vPending, 0x00, 0);
      if (p1 < 0) break;
      var p2 = findStartCode(this._vPending, 0x00, p1 + 4);
      if (p2 < 0) break;
      this._emitVideo(this._vPending.subarray(0, p2), this._vPendingPts, this._vPendingPts);
      this._vPending = this._vPending.subarray(p2);
      this._vPendingPts += this._vFrameDur;
    }
  };

  Demuxer.prototype._emitVideo = function (au, pts, dts) {
    this.videoAUs++;
    this.onVideoAU(au, pts, dts);
  };

  Demuxer.prototype._audioPes = function (es, pts) {
    if (!this._aHavePts) { this._aNextPts = pts; this._aHavePts = true; }
    this._aBuf = concat(this._aBuf, es);
    var b = this._aBuf;
    var off = 0;
    while (off + 7 <= b.length) {
      var h = parseAdtsHeader(b, off);
      if (!h) { off++; continue; }
      if (off + h.frameLen > b.length) break;
      var next = off + h.frameLen;
      // Two-frame lookahead: a real stream has another valid header at the
      // computed boundary.  A false sync inside payload almost never does.
      if (next + 7 <= b.length && !parseAdtsHeader(b, next)) { off++; continue; }
      var raw = b.subarray(off + h.hlen, next);
      this.audioFrames++;
      this.onAudioFrame(raw, {
        pts: Math.round(this._aNextPts), rate: h.rate, channels: h.channels,
        profile: h.profile, sfi: h.sfi, frameLen: h.frameLen
      });
      this._aNextPts += 1024 * 90000 / h.rate;
      off = next;
    }
    this._aBuf = b.subarray(off);
  };

  Demuxer.prototype.flush = function () {
    for (var pid in this._pes) this._flushPes(pid | 0);
    if (this._vPending.length) {
      this._emitVideo(this._vPending, this._vPendingPts, this._vPendingPts);
      this._vPending = new Uint8Array(0);
    }
  };

  return { Demuxer: Demuxer, findStartCode: findStartCode, parseSeqHeader: parseSeqHeader };
});
