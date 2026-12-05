/*
 * WASM2 page controller.
 * LIVE mode  : fetch /stream.ts through the same-origin :8099 proxy and let
 *              the worker decode the tuner's shared transport
 *              stream.  Station/programme come from /api/live.
 * FILE mode  : the original WASM1 stored-capture demo (demo.ts).
 * Playback clock, WebGL YUV renderer, Web Audio and stats are shared.
 */
(function () {
  'use strict';

  var canvas = document.getElementById('video');
  var stage = document.getElementById('stage');
  var startBtn = document.getElementById('start');
  var muteBtn = document.getElementById('mute');
  var statusEl = document.getElementById('status');
  var metaEl = document.getElementById('meta');
  var errorEl = document.getElementById('error');
  var liveDetailEl = document.getElementById('live-detail');
  var stationEl = document.getElementById('now-station');
  var titleEl = document.getElementById('now-title');
  var timeEl = document.getElementById('now-time');
  var freqEl = document.getElementById('now-freq');
  var modeLiveBtn = document.getElementById('mode-live');
  var modeFileBtn = document.getElementById('mode-file');
  var modeNoteEl = document.getElementById('mode-note');
  var nowEl = document.getElementById('now');

  var stats = {
    decoded: 0, decodeMs: 0, dropped: 0, drawn: 0,
    drawTimes: [], audioFrames: 0, audioGaps: 0, lastPts: 0,
    avgDecodeMs: 0, lastDecodeMs: 0, frames: 0,
    liveDrops: 0, resyncs: 0
  };

  var S = {
    mode: 'live',
    started: false, playing: false, armed: false, eof: false, error: null,
    audioCtx: null, gain: null, muted: false,
    audioStarted: false, audioStartCtx: 0, firstAudioPts: 0, audioNext: 0,
    audioSources: [],
    videoStartMs: 0, firstVideoPts: 0,
    frames: [], pendingAudio: [], reqVideo: 0,
    lastVReq: 0, lastAReq: 0, audioScheduledSec: 0,
    video: null, audio: null, startedAt: 0,
    live: { state: 'idle', detail: '', queueBytes: 0, receivedBytes: 0,
            reconnects: 0, droppedBytes: 0, paused: false },
    lastLiveAt: 0, lastLiveBytes: 0, inputMbps: 0,
    streams: null, programNumber: -1, service: null, liveInfo: null, nameCache: {},
    lastFramePts: null, lastAudioAt: 0, resyncs: 0,
    pollTimer: 0, hidden: false, fileUrl: null
  };

  var worker = null;
  var gl = null, glProgram = null, texY = null, texU = null, texV = null;
  var texW = 0, texH = 0, texCw = 0, texCh = 0;
  var ctx2d = null, imgData = null;

  function fmt(n, d) { return Number(n).toFixed(d === undefined ? 1 : d); }
  function byId(id) { return document.getElementById(id); }
  function setText(id, txt) { var e = byId(id); if (e) e.textContent = txt; }

  function setStatus(s, cls) {
    statusEl.textContent = s;
    statusEl.className = 'status ' + (cls || '');
  }
  function showError(msg) {
    S.error = msg;
    errorEl.textContent = msg;
    errorEl.style.display = 'block';
  }
  function clearError() {
    S.error = null;
    errorEl.style.display = 'none';
    errorEl.textContent = '';
  }

  /* ------------------------------------------------------------ renderer */
  function initGL() {
    try {
      gl = canvas.getContext('webgl', { alpha: false, antialias: false, preserveDrawingBuffer: true, depth: false, stencil: false });
    } catch (e) { gl = null; }
    if (!gl) {
      ctx2d = canvas.getContext('2d');
      byId('renderer').textContent = 'Canvas2D YUV fallback';
      return;
    }
    byId('renderer').textContent = 'WebGL YUV shader';
    var vs = [
      'attribute vec2 aPos;',
      'varying vec2 vT;',
      'void main(){ vT = vec2((aPos.x + 1.0) * 0.5, (1.0 - aPos.y) * 0.5);',
      '  gl_Position = vec4(aPos, 0.0, 1.0); }'
    ].join('\n');
    var fs = [
      'precision mediump float;',
      'varying vec2 vT;',
      'uniform sampler2D uY, uU, uV;',
      'void main(){',
      '  float y = texture2D(uY, vT).r;',
      '  float u = texture2D(uU, vT).r - 0.5;',
      '  float v = texture2D(uV, vT).r - 0.5;',
      '  y = (y - 16.0 / 255.0) * 1.164383;',
      '  float r = y + 1.792741 * v;',
      '  float g = y - 0.213249 * u - 0.532909 * v;',
      '  float b = y + 2.112402 * u;',
      '  gl_FragColor = vec4(clamp(vec3(r, g, b), 0.0, 1.0), 1.0);',
      '}'
    ].join('\n');
    function sh(type, src) {
      var s = gl.createShader(type);
      gl.shaderSource(s, src); gl.compileShader(s);
      if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(s));
      return s;
    }
    glProgram = gl.createProgram();
    gl.attachShader(glProgram, sh(gl.VERTEX_SHADER, vs));
    gl.attachShader(glProgram, sh(gl.FRAGMENT_SHADER, fs));
    gl.linkProgram(glProgram);
    if (!gl.getProgramParameter(glProgram, gl.LINK_STATUS)) throw new Error(gl.getProgramInfoLog(glProgram));
    gl.useProgram(glProgram);
    var buf = gl.createBuffer();
    gl.bindBuffer(gl.ARRAY_BUFFER, buf);
    gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1, -1, 1, -1, -1, 1, 1, 1]), gl.STATIC_DRAW);
    var loc = gl.getAttribLocation(glProgram, 'aPos');
    gl.enableVertexAttribArray(loc);
    gl.vertexAttribPointer(loc, 2, gl.FLOAT, false, 0, 0);
    gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
    gl.uniform1i(gl.getUniformLocation(glProgram, 'uY'), 0);
    gl.uniform1i(gl.getUniformLocation(glProgram, 'uU'), 1);
    gl.uniform1i(gl.getUniformLocation(glProgram, 'uV'), 2);
  }

  function newTexture() {
    var t = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, t);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    return t;
  }

  function allocTextures(f) {
    if (texY) { gl.deleteTexture(texY); gl.deleteTexture(texU); gl.deleteTexture(texV); }
    texY = newTexture(); texU = newTexture(); texV = newTexture();
    texW = f.w; texH = f.h; texCw = f.cw; texCh = f.ch;
    gl.bindTexture(gl.TEXTURE_2D, texY);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.LUMINANCE, f.w, f.h, 0, gl.LUMINANCE, gl.UNSIGNED_BYTE, null);
    gl.bindTexture(gl.TEXTURE_2D, texU);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.LUMINANCE, f.cw, f.ch, 0, gl.LUMINANCE, gl.UNSIGNED_BYTE, null);
    gl.bindTexture(gl.TEXTURE_2D, texV);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.LUMINANCE, f.cw, f.ch, 0, gl.LUMINANCE, gl.UNSIGNED_BYTE, null);
  }

  function draw(f) {
    if (gl) {
      if (!texY || f.w !== texW || f.h !== texH) {
        canvas.width = f.w; canvas.height = f.h;
        gl.viewport(0, 0, f.w, f.h);
        allocTextures(f);
      }
      gl.activeTexture(gl.TEXTURE0); gl.bindTexture(gl.TEXTURE_2D, texY);
      gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, f.w, f.h, gl.LUMINANCE, gl.UNSIGNED_BYTE, new Uint8Array(f.y));
      gl.activeTexture(gl.TEXTURE1); gl.bindTexture(gl.TEXTURE_2D, texU);
      gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, f.cw, f.ch, gl.LUMINANCE, gl.UNSIGNED_BYTE, new Uint8Array(f.u));
      gl.activeTexture(gl.TEXTURE2); gl.bindTexture(gl.TEXTURE_2D, texV);
      gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, f.cw, f.ch, gl.LUMINANCE, gl.UNSIGNED_BYTE, new Uint8Array(f.v));
      gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4);
    } else {
      if (canvas.width !== f.w || canvas.height !== f.h) { canvas.width = f.w; canvas.height = f.h; imgData = null; }
      if (!imgData) imgData = ctx2d.createImageData(f.w, f.h);
      var y = new Uint8Array(f.y), u = new Uint8Array(f.u), v = new Uint8Array(f.v);
      var d = imgData.data, p = 0;
      for (var yy = 0; yy < f.h; yy++) {
        var cy = f.pixFmt === 0 || f.pixFmt === 12 ? (yy >> 1) : yy;
        for (var xx = 0; xx < f.w; xx++) {
          var cx = (f.pixFmt === 0 || f.pixFmt === 12 || f.pixFmt === 4 || f.pixFmt === 13) ? (xx >> 1) : xx;
          var Y = (y[yy * f.w + xx] - 16) * 1.164383;
          var U = u[cy * f.cw + cx] - 128, V = v[cy * f.cw + cx] - 128;
          var o = p * 4;
          d[o] = Math.max(0, Math.min(255, Y + 1.792741 * V)) | 0;
          d[o + 1] = Math.max(0, Math.min(255, Y - 0.213249 * U - 0.532909 * V)) | 0;
          d[o + 2] = Math.max(0, Math.min(255, Y + 2.112402 * U)) | 0;
          d[o + 3] = 255; p++;
        }
      }
      ctx2d.putImageData(imgData, 0, 0);
    }
    stats.drawn++;
    stats.drawTimes.push(performance.now());
  }

  function recycle(f) {
    if (!worker) return;
    worker.postMessage({ type: 'recycle', buffers: [f.y, f.u, f.v] }, [f.y, f.u, f.v]);
  }

  /* --------------------------------------------------------------- clock */
  function mediaClock() {
    if (S.eof && !S.frames.length) return S.lastPts || 0;
    if (S.audioStarted) return S.firstAudioPts + (S.audioCtx.currentTime - S.audioStartCtx);
    if (S.videoStartMs) return S.firstVideoPts + (performance.now() - S.videoStartMs) / 1000;
    return -1;
  }

  function stopAudioSources() {
    for (var i = 0; i < S.audioSources.length; i++) {
      try { S.audioSources[i].stop(0); } catch (e) { /* already stopped */ }
    }
    S.audioSources.length = 0;
  }

  function scheduleAudio(m) {
    var c = S.audioCtx;
    if (!c || !m.pcm) return;
    var n = m.samples, ch = m.channels, rate = m.rate;
    var buf = c.createBuffer(ch, n, rate);
    var f32 = new Float32Array(m.pcm);
    if (ch === 1) buf.copyToChannel(f32, 0);
    else for (var k = 0; k < ch; k++) { var dst = buf.getChannelData(k); for (var i = 0; i < n; i++) dst[i] = f32[i * ch + k]; }
    var src = c.createBufferSource();
    src.buffer = buf; src.connect(S.gain);
    var now = c.currentTime;
    var when;
    if (!S.audioStarted) {
      when = now + 0.20;
      S.audioStarted = true; S.audioStartCtx = when; S.firstAudioPts = m.pts / 90000; S.audioNext = when;
    } else {
      when = Math.max(S.audioNext, now + 0.05);
      if (S.mode === 'live' && when > now + 1.0) {
        // The audio queue has drifted more than a second ahead of realtime
        // (a stall, a tab wake-up, or an upstream restart): cut it and
        // re-anchor the master clock at the live edge.
        stopAudioSources();
        stats.audioGaps++;
        when = now + 0.10;
        S.audioStartCtx = when; S.firstAudioPts = m.pts / 90000; S.audioNext = when;
      } else if (when > S.audioNext + 0.06) {
        stats.audioGaps++;
      }
    }
    src.start(when);
    S.audioNext = when + n / rate;
    S.audioScheduledSec = S.audioNext - now;
    S.audioSources.push(src);
    src.onended = function () {
      var j = S.audioSources.indexOf(src);
      if (j >= 0) S.audioSources.splice(j, 1);
    };
    S.lastAudioAt = performance.now();
    stats.audioFrames++;
  }

  function arm() {
    if (S.armed) return;
    S.armed = true;
    startBtn.style.display = 'none';
    if (S.pendingAudio.length) {
      for (var i = 0; i < S.pendingAudio.length; i++) scheduleAudio(S.pendingAudio[i]);
      S.pendingAudio = [];
    } else if (S.frames.length) {
      S.firstVideoPts = S.frames[0].pts / 90000;
      S.videoStartMs = performance.now();
    }
    S.playing = true;
    S.startedAt = performance.now();
    if (S.mode === 'live') {
      setStatus(S.live.state === 'playing' ? 'PLAYING LIVE' : 'BUFFERING', S.live.state === 'playing' ? 'ok' : 'warn');
    } else {
      setStatus('PLAYING', 'ok');
    }
    byId('clockSrc').textContent = S.audioStarted ? 'audio (AAC) master' : 'video master';
  }

  function maybeDemand() {
    if (!worker || S.eof || S.error || !S.started) return;
    var now = performance.now();
    var target = S.mode === 'live' ? 4 : 5;
    if (S.frames.length + S.reqVideo < target && now - S.lastVReq > 80) {
      var n = target - S.frames.length - S.reqVideo;
      if (n > 0) { worker.postMessage({ type: 'demand', video: n, audio: 0 }); S.reqVideo += n; S.lastVReq = now; }
    }
    var ahead = S.audioStarted ? S.audioNext - S.audioCtx.currentTime : (S.pendingAudio.length ? 1 : 0);
    var audioTarget = S.mode === 'live' ? 0.55 : 0.7;
    if (ahead < audioTarget && now - S.lastAReq > 120) {
      worker.postMessage({ type: 'demand', video: 0, audio: S.mode === 'live' ? 0.5 : 0.8 });
      S.lastAReq = now;
    }
  }

  function tick() {
    requestAnimationFrame(tick);
    if (!S.playing) { maybeDemand(); return; }
    var now = mediaClock();
    if (now < 0) { maybeDemand(); return; }
    while (S.frames.length > 1 && S.frames[1].pts / 90000 <= now + 0.004) {
      var d = S.frames.shift();
      recycle(d); stats.dropped++;
    }
    var f = S.frames[0];
    if (f && f.pts / 90000 <= now + 0.020) {
      draw(f);
      recycle(f);
      S.frames.shift();
      S.lastPts = f.pts / 90000;
      S.lastDrawMs = performance.now();
    }
    maybeDemand();
    updateStats(now);
  }

  function updateStats(now) {
    if (performance.now() - (updateStats.last || 0) < 200) return;
    updateStats.last = performance.now();
    var cutoff = performance.now() - 1000;
    stats.drawTimes = stats.drawTimes.filter(function (t) { return t > cutoff; });
    var dps = stats.drawTimes.length;
    var decodeFps = stats.decodeMs > 0 ? stats.decoded / (stats.decodeMs / 1000) : 0;
    setText('s-decoded', stats.decoded);
    setText('s-decodefps', fmt(decodeFps) + ' fps');
    setText('s-ms', fmt(stats.decodeMs / Math.max(1, stats.decoded)) + ' ms');
    setText('s-drop', stats.dropped);
    setText('s-disp', dps + ' fps');
    var ended = S.eof && !S.frames.length;
    var drift = ((S.lastPts || 0) - now) * 1000;
    setText('s-drift', ended ? '—' : (drift >= 0 ? '+' : '') + fmt(drift, 0) + ' ms');
    setText('s-queue', S.frames.length);
    var ahead = S.audioStarted ? S.audioNext - S.audioCtx.currentTime : 0;
    setText('s-audio', fmt(Math.max(0, ahead), 2) + ' s');
    setText('s-clock', fmt(now, 2) + ' s');
    if (S.mode === 'live') {
      setText('s-inqueue', fmt(S.live.queueBytes / (1024 * 1024), 1) + ' MB');
      setText('s-input', fmt(S.inputMbps, 1) + ' Mbit/s');
      setText('s-resync', (S.live.reconnects || 0) + ' / ' + stats.resyncs);
    } else {
      setText('s-inqueue', '—');
      setText('s-input', '—');
      setText('s-resync', '—');
    }
    if (S.mode === 'file') {
      if (S.eof && !S.frames.length) setStatus('ENDED', '');
      else if (S.playing) setStatus('PLAYING', 'ok');
    }
  }

  /* --------------------------------------------------------- live status */
  function liveResync(reason) {
    if (S.mode !== 'live') return;
    stopAudioSources();
    S.audioStarted = false;
    S.audioStartCtx = 0;
    S.firstAudioPts = 0;
    S.audioNext = 0;
    S.pendingAudio.length = 0;
    while (S.frames.length) { recycle(S.frames.shift()); stats.liveDrops++; }
    S.reqVideo = 0;
    S.lastPts = 0;
    S.lastFramePts = null;
    S.videoStartMs = 0;
    S.firstVideoPts = 0;
    S.lastAudioAt = performance.now();
    stats.resyncs++;
    console.log('[live] resync: ' + reason);
  }

  function onLive(m) {
    var prev = S.live.state;
    S.live = m;
    if (m.state === 'reconnecting' && prev !== 'reconnecting') {
      liveResync('reconnecting: ' + (m.detail || 'stream ended'));
      setStatus('RECONNECTING', 'warn');
    } else if (m.state === 'playing') {
      setStatus(S.armed ? 'PLAYING LIVE' : 'BUFFERING', 'ok');
    } else if (m.state === 'buffering') {
      if (S.armed) setStatus('PLAYING LIVE', 'ok');
      else setStatus('BUFFERING', 'warn');
    } else if (m.state === 'connecting') {
      setStatus('CONNECTING', 'warn');
    } else if (m.state === 'idle') {
      setStatus('NO STREAM', 'bad');
    } else if (m.state === 'error') {
      setStatus('ERROR', 'bad');
    }
    if (liveDetailEl) {
      liveDetailEl.textContent = m.detail ? (m.state + ' · ' + m.detail) : ('state: ' + m.state);
    }
    var t = performance.now();
    if (S.lastLiveAt && m.receivedBytes >= S.lastLiveBytes) {
      var dt = (t - S.lastLiveAt) / 1000;
      if (dt > 0.2) {
        var mbps = (m.receivedBytes - S.lastLiveBytes) * 8 / dt / 1e6;
        S.inputMbps = S.inputMbps * 0.7 + mbps * 0.3;
      }
    }
    S.lastLiveAt = t;
    S.lastLiveBytes = m.receivedBytes;
  }

  /* ---------------------------------------------------- station/title poll */
  function fmtClock(unix) {
    if (typeof unix !== 'number' || !isFinite(unix) || unix <= 0) return '';
    try {
      return new Date(unix * 1000).toLocaleTimeString([], { hour: '2-digit', minute: '2-digit', hour12: false });
    } catch (e) { return ''; }
  }

  function pickService(data) {
    var list = (data && data.services) || [];
    if (!list.length) return null;
    if (S.streams && S.streams.programNumber >= 0) {
      for (var i = 0; i < list.length; i++) {
        if (list[i].service_id === S.streams.programNumber) return list[i];
      }
    }
    if (S.streams && S.streams.videoPid >= 0) {
      for (var j = 0; j < list.length; j++) {
        if (list[j].video_pid === S.streams.videoPid) return list[j];
      }
    }
    for (var k = 0; k < list.length; k++) if (list[k].now_title) return list[k];
    return list[0];
  }

  function renderProgram(svc, data) {
    if (!stationEl) return;
    if (!svc) {
      stationEl.textContent = '—';
      titleEl.textContent = 'no service information in /api/live';
      timeEl.textContent = '';
      freqEl.textContent = '';
      return;
    }
    if (svc.service_name) S.nameCache[svc.service_id] = svc.service_name;
    var name = svc.service_name || S.nameCache[svc.service_id] || ('service ' + svc.service_id);
    stationEl.textContent = name;
    titleEl.textContent = svc.now_title || '— no programme title in EPG —';
    var a = fmtClock(svc.now_start), b = fmtClock(svc.now_end);
    timeEl.textContent = (a || b) ? ((a || '--:--') + '–' + (b || '--:--')) : '';
    var bits = [];
    if (data && data.freq_hz) bits.push((data.freq_hz / 1e6).toFixed(3) + ' MHz');
    if (S.streams && S.streams.programNumber >= 0) bits.push('service ' + S.streams.programNumber);
    freqEl.textContent = bits.join(' · ');
    if (data && data.streaming === false) {
      titleEl.textContent = 'tuner stream is not running';
    }
  }

  function pollLiveInfo() {
    if (S.mode !== 'live') return;
    fetch('api/live', { cache: 'no-store' }).then(function (r) {
      if (!r.ok) throw new Error('api/live ' + r.status);
      return r.json();
    }).then(function (data) {
      S.liveInfo = data;
      S.service = pickService(data);
      renderProgram(S.service, data);
    }).catch(function (e) {
      if (stationEl) {
        stationEl.textContent = '—';
        titleEl.textContent = 'station information unavailable (' + e.message + ')';
        timeEl.textContent = '';
        freqEl.textContent = '';
      }
    });
  }

  function startPolling() {
    pollLiveInfo();
    if (S.pollTimer) clearInterval(S.pollTimer);
    S.pollTimer = setInterval(pollLiveInfo, 15000);
  }

  /* --------------------------------------------------------------- modes */
  function selectMode(m) {
    if (S.started) return;
    S.mode = m === 'file' ? 'file' : 'live';
    /* A manual mode choice leaves the recording path: File test is demo.ts. */
    S.fileUrl = null;
    if (modeLiveBtn) modeLiveBtn.className = 'mode' + (S.mode === 'live' ? ' on' : '');
    if (modeFileBtn) modeFileBtn.className = 'mode' + (S.mode === 'file' ? ' on' : '');
    startBtn.textContent = S.mode === 'live' ? '▶ Watch LIVE' : '▶ Play stored capture';
    if (nowEl) nowEl.style.display = S.mode === 'live' ? '' : 'none';
    if (modeNoteEl) {
      modeNoteEl.textContent = S.mode === 'live'
        ? 'viewer only · channel switching stays on the 8077 page'
        : 'WASM1 demo· 32.0 s · 800 frames · 49.9 MB';
    }
    if (S.mode === 'live') {
      startPolling();
      setStatus('IDLE', '');
      if (liveDetailEl) liveDetailEl.textContent = 'state: idle (press Watch LIVE)';
    } else {
      if (S.pollTimer) { clearInterval(S.pollTimer); S.pollTimer = 0; }
      stationEl.textContent = '—';
      titleEl.textContent = 'stored capture: no live station in this mode';
      timeEl.textContent = '';
      freqEl.textContent = '';
      if (liveDetailEl) liveDetailEl.textContent = 'state: stored capture';
      setStatus('IDLE', '');
    }
  }

  /* --------------------------------------------------------------- worker */
  function onWorkerMessage(ev) {
    var m = ev.data;
    if (m.type === 'frame') {
      m.ptsSec = m.pts / 90000;
      if (S.mode === 'live' && S.lastFramePts !== null &&
          Math.abs(m.pts - S.lastFramePts) > 90000 * 4) {
        liveResync('PTS discontinuity ' + ((m.pts - S.lastFramePts) / 90000).toFixed(2) + ' s');
      }
      S.lastFramePts = m.pts;
      stats.decoded++; stats.decodeMs += m.decodeMs || 0;
      stats.lastDecodeMs = m.decodeMs || 0;
      S.reqVideo = Math.max(0, S.reqVideo - 1);
      S.frames.push(m);
      var cap = S.mode === 'live' ? 12 : 40;
      if (S.frames.length > cap) {
        var over = S.frames.length - (S.mode === 'live' ? 7 : 30);
        for (var i = 0; i < over; i++) {
          var old = S.frames.shift();
          recycle(old); stats.dropped++; stats.liveDrops++;
        }
      }
      if (!S.armed) {
        var needFrames = S.mode === 'live' ? 4 : 5;
        var needAudio = S.mode === 'live' ? 1 : 2;
        if (S.frames.length >= needFrames &&
            (S.pendingAudio.length >= needAudio || performance.now() - S.startedAt > 2500)) arm();
      } else if (S.mode === 'live' && S.playing && !S.audioStarted && !S.videoStartMs &&
                 performance.now() - S.lastAudioAt > 1200) {
        // Audio has not re-anchored after a live-edge reset: fall back to the
        // video timeline so the picture does not freeze.
        S.firstVideoPts = m.pts / 90000;
        S.videoStartMs = performance.now();
        byId('clockSrc').textContent = 'video master (no audio)';
      }
    } else if (m.type === 'audio') {
      if (!S.armed) {
        S.pendingAudio.push(m);
        if (S.pendingAudio.length > 24) S.pendingAudio.shift();
      } else if (S.playing) {
        scheduleAudio(m);
      }
    } else if (m.type === 'live') {
      onLive(m);
    } else if (m.type === 'streams') {
      S.streams = m.streams;
      S.programNumber = m.streams.programNumber;
      if (S.liveInfo) { S.service = pickService(S.liveInfo); renderProgram(S.service, S.liveInfo); }
    } else if (m.type === 'video-meta') {
      S.video = m.video;
      canvas.width = m.video.width; canvas.height = m.video.height;
      gl && gl.viewport(0, 0, canvas.width, canvas.height);
      metaEl.textContent = m.video.width + '×' + m.video.height + ' · ' +
        fmt(m.video.fps, 2) + ' fps capture · MPEG-2' +
        (S.mode === 'live' ? ' · LIVE' : ' · stored');
    } else if (m.type === 'audio-meta') {
      S.audio = m.audio;
      setText('s-audiofmt', 'AAC ' + m.audio.rate + ' Hz · ' + m.audio.channels + ' ch');
    } else if (m.type === 'eof') {
      S.eof = true;
      setStatus(S.frames.length ? 'DRAINING' : 'ENDED', '');
    } else if (m.type === 'pts-reset') {
      liveResync('worker PTS rebase');
    } else if (m.type === 'error') {
      showError(m.message);
    } else if (m.type === 'warn') {
      console.warn(m.message);
    }
  }

  function makeWorker() {
    worker = new Worker('worker.js');
    worker.onerror = function (e) { showError('worker error: ' + (e.message || 'unknown')); };
    worker.onmessage = onWorkerMessage;
  }

  function startPlayback() {
    if (S.started) return;
    S.started = true;
    S.startedAt = performance.now();
    clearError();
    startBtn.disabled = true;
    startBtn.style.display = 'none';
    try {
      S.audioCtx = new (window.AudioContext || window.webkitAudioContext)();
      S.gain = S.audioCtx.createGain();
      S.gain.gain.value = 0.9;
      S.gain.connect(S.audioCtx.destination);
      S.audioCtx.resume();
    } catch (e) { S.audioCtx = null; }
    makeWorker();
    if (S.mode === 'live') {
      setStatus('CONNECTING', 'warn');
      worker.postMessage({ type: 'start', mode: 'live', url: 'stream.ts', video: 6, audio: 1.2 });
      startPolling();
    } else {
      setStatus('DECODING', 'warn');
      worker.postMessage({ type: 'start', mode: 'file', url: S.fileUrl || 'demo.ts', video: 10, audio: 1.6 });
    }
    requestAnimationFrame(tick);
  }

  startBtn.addEventListener('click', startPlayback);
  if (modeLiveBtn) modeLiveBtn.addEventListener('click', function () { selectMode('live'); });
  if (modeFileBtn) modeFileBtn.addEventListener('click', function () { selectMode('file'); });
  muteBtn.addEventListener('click', function () {
    if (!S.gain) return;
    S.muted = !S.muted;
    S.gain.gain.value = S.muted ? 0 : 0.9;
    muteBtn.textContent = S.muted ? 'UNMUTE' : 'MUTE';
  });
  document.addEventListener('visibilitychange', function () {
    S.hidden = document.hidden;
    if (S.audioCtx) {
      if (document.hidden) S.audioCtx.suspend();
      else S.audioCtx.resume();
    }
    if (S.mode === 'live' && worker && S.started) {
      if (document.hidden) {
        worker.postMessage({ type: 'live-pause' });
      } else {
        worker.postMessage({ type: 'live-resume' });
        liveResync('tab resumed');
      }
    }
  });

  initGL();
  canvas.width = 1440; canvas.height = 1080;
  if (gl) gl.viewport(0, 0, 1440, 1080);
  selectMode('live');

  /* [EPG] Play one saved recording through the page's own file mode. This is
   * the only restart path: the viewer pressed Play in the recordings list, so
   * replacing the current playback is the requested action, not a disturbance
   * of an idle guide view. */
  window.__xitPlayRecording = function (url) {
    if (!url) return false;
    if (worker) {
      try { worker.terminate(); } catch (_e) {}
      worker = null;
    }
    S.mode = 'file';
    S.fileUrl = url;
    S.started = false;
    S.playing = false;
    S.armed = false;
    S.eof = false;
    S.frames.length = 0;
    S.pendingAudio.length = 0;
    S.audioStarted = false;
    S.videoStartMs = 0;
    S.firstVideoPts = 0;
    S.firstAudioPts = 0;
    S.reqVideo = 0;
    S.audioNext = 0;
    clearError();
    startPlayback();
    return true;
  };

  window.__wasm2 = {
    state: S, stats: stats,
    clock: mediaClock,
    service: function () { return S.service; },
    snapshot: function () {
      var cutoff = performance.now() - 1000;
      var dps = stats.drawTimes.filter(function (t) { return t > cutoff; }).length;
      return {
        mode: S.mode, started: S.started, playing: S.playing, armed: S.armed,
        eof: S.eof, error: S.error,
        live: {
          state: S.live.state, detail: S.live.detail,
          queueBytes: S.live.queueBytes, receivedBytes: S.live.receivedBytes,
          reconnects: S.live.reconnects, droppedBytes: S.live.droppedBytes,
          inputMbps: S.inputMbps
        },
        service: S.service ? {
          id: S.service.service_id, name: S.service.service_name,
          title: S.service.now_title
        } : null,
        streams: S.streams,
        decoded: stats.decoded, dropped: stats.dropped, liveDrops: stats.liveDrops,
        drawn: stats.drawn, displayFps: dps,
        decodeFps: stats.decodeMs > 0 ? stats.decoded / (stats.decodeMs / 1000) : 0,
        avgDecodeMs: stats.decodeMs / Math.max(1, stats.decoded),
        queue: S.frames.length,
        audioFrames: stats.audioFrames, audioGaps: stats.audioGaps,
        audioAhead: S.audioStarted ? S.audioNext - S.audioCtx.currentTime : 0,
        clock: mediaClock(), resyncs: stats.resyncs,
        driftMs: ((S.lastPts || 0) - mediaClock()) * 1000,
        video: S.video, audio: S.audio,
        audioState: S.audioCtx ? S.audioCtx.state : 'none',
        canvas: { width: canvas.width, height: canvas.height }
      };
    }
  };
  window.__wasm1 = window.__wasm2;   // keep the WASM1 probe name working
})();
