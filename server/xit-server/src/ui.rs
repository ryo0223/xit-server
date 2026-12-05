//! The browser client page, served at `GET /`.
//!
//! [WATCHUI] The home page is the *viewing screen*: a player for the live HLS
//! stream at `/hls/live.m3u8` and the current service name. Clicking a service
//! tunes its parent frequency (`POST /api/tune`), starts the stream
//! (`POST /api/stream?action=start`) and plays `/hls/live.m3u8`. `/stream.ts`
//! stays available as the "open in external player" link for players that want
//! the raw transport stream (and for browsers without HLS support).
//!
//! [WATCHUI3] The service list is no longer a page section below the player: a
//! "Channel list" button opens a semi-transparent overlay panel *on* the video
//! (the button and the overlay are hidden in fullscreen, where the native
//! controls take over). The panel holds the 地上波 / BS / CS segmented toggle
//! and one tappable row per service, filled from the persisted scan store
//! through `GET /api/scan`; tapping a row runs the same stop -> tune -> start ->
//! play flow as before and closes the overlay. The × button and Escape also
//! close it.
//!
//! [WATCHUI4] The player chrome moved to the UPPER right: the channel-list
//! button and a gear button that opens the Settings overlay are grouped there.
//! While either overlay is open the chrome is hidden and the panel's own × /
//! Escape / row-tap close affordances carry the job. Nothing but the now-
//! watching header and the player is in the page flow on first paint: the
//! whole former Settings section (status/lock/frequency/descramble keys, init,
//! scan, scan-all, listings refresh, stream start/stop, manual tune, the
//! encoder selector, store path and timestamps, log) now lives in the settings
//! overlay panel.
//!
//! The panel's encoder control is a Software / Hardware segmented toggle backed
//! by `GET`/`POST /api/settings`; `GET /api/status`'s `hls` object drives the
//! "running" line and the hardware-fallback note on the existing 2 s status
//! poll (no extra polling).
//!
//! [WATCHUI5] The channel list is text only again: one row per service shows
//! the station name and, when the store/live data has one, the current
//! programme title (`now_title`). The row thumbnail, description line, time
//! range and frequency/provider meta are gone. The old Settings section's
//! position (the main page area directly below the player) now holds the
//! now-playing detail panel: station, title, still, short description and an
//! optional long-description expander for the selected service. It is fed by
//! the same 2 s `/api/status` tick, which also reads `GET /api/live` (the
//! merged EIT view) — still one timer, no new polling loop.
//!
//! A channel switch restarts the transcoder, so the first playlist can be
//! legitimately empty. The hls.js path treats an empty level / network error
//! before the first segment as a STARTING state and retries the manifest for up
//! to 20 s; only then does it show the failure banner.
//!
//! Everything that is not watching lives in the settings overlay: status
//! (including the lock state, the current frequency and the descramble
//! state/keys), init, scan, scan-all, listings refresh, stream start/stop, the
//! manual tune form, and the store path with the per-target `scanned_at` /
//! `listings_refreshed_at` timestamps. The service list carries no dates or
//! timestamps (FIX5 Amendment 5).
//!
//! Playback prefers MSE through the vendored hls.js whenever
//! `Hls.isSupported()` is true — a positive
//! `canPlayType("application/vnd.apple.mpegurl")` is not proof that the browser
//! can load an HLS playlist (Android Chrome is a known false positive). Native
//! HLS is only the fallback for browsers without MSE (Safari/iOS); if that
//! fallback still fails to load, the page retries through hls.js when it is
//! supported. hls.js is vendored as one static file served from this server at
//! `/assets/hls.min.js`; the page makes no external request and there is no CDN
//! reference. When no path can play, the page says so and points at the
//! external-player link instead of failing silently.
//!
//! The FIX5 access rules are unchanged and live on the server: the page load
//! still calls `POST /api/refresh?target=auto` once (the access trigger), the
//! server applies the 30-minute freshness window, and a refresh waits rather
//! than stealing a tuner from an actively consumed stream.

/// [HLSOPT] The `/` notice when the server runs with `--hls off`.
///
/// The HLS player would be dead on such a server (every `/hls/*` route is a
/// 404), so the root page names the real viewing path instead: the primary
/// 8100 Wasm player, which consumes `/stream.ts` directly. The link is
/// rewritten to the requesting host so a phone on the LAN reaches the same
/// bench machine rather than its own loopback.
pub(crate) const HLS_DISABLED_PAGE: &str = r##"<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>XIT-SQR100 — HLS disabled</title>
<style>
:root { color-scheme: dark; }
body { font-family: system-ui, sans-serif; margin: 0; background: #14171c; color: #eef1f5; }
main { max-width: 40rem; margin: 0 auto; padding: 2rem 1.25rem; }
h1 { font-size: 1.15rem; letter-spacing: 0.02em; }
a { color: #7fc1ff; }
p { line-height: 1.5; color: #c6ced9; }
</style>
</head>
<body>
<main>
<h1>HLS is disabled on this server</h1>
<p>This deployment runs without the HLS transcode stage, so the 8077
player is not available. Watch on the 8100 Wasm player instead:
<a id="player8100" href="http://localhost:8100/">port 8100</a>.</p>
</main>
<script>
document.getElementById("player8100").href =
  location.protocol + "//" + location.hostname + ":8100/";
</script>
</body>
</html>
"##;

/// The whole page, one embedded constant: no external asset files, no CDN.
pub(crate) const PAGE: &str = r##"<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>XIT-SQR100 — Watch</title>
<style>
:root { color-scheme: dark; }
body { font-family: system-ui, sans-serif; margin: 0; background: #14171c; color: #eef1f5; }
main { max-width: 64rem; margin: 0 auto; padding: 1rem 1.25rem 2.5rem 1.25rem; }
h1 { font-size: 1.15rem; margin: 0.4rem 0 0.2rem 0; letter-spacing: 0.02em; }
h2 { font-size: 1.05rem; margin: 0 0 0.6rem 0; }
h3 { font-size: 0.9rem; margin: 1rem 0 0.4rem 0; color: #aeb7c4; text-transform: uppercase; letter-spacing: 0.06em; }
a { color: #7fc1ff; }
section { background: #1b1f26; border: 1px solid #2b323c; border-radius: 8px; padding: 0.9rem 1rem; margin: 0.9rem 0; }
#player-section { border-color: #35506f; }
.now { display: flex; flex-wrap: wrap; align-items: baseline; gap: 0.5rem 0.9rem; margin-bottom: 0.7rem; }
.eyebrow { font-size: 0.75rem; text-transform: uppercase; letter-spacing: 0.08em; color: #8fa2b9; }
#now-service { font-size: 1.55rem; font-weight: 700; line-height: 1.15; }
#now-meta { color: #aeb7c4; font-size: 0.9rem; }
#player-frame { position: relative; background: #000; border-radius: 6px; overflow: hidden; aspect-ratio: 16 / 9; display: flex; align-items: center; justify-content: center; }
#player { width: 100%; height: 100%; background: #000; display: block; }
#player-state { margin: 0.6rem 0 0.2rem 0; color: #c9d3df; font-size: 0.9rem; }
#player-fallback { margin: 0.5rem 0; padding: 0.55rem 0.75rem; border-radius: 6px; background: #3a2a12; border: 1px solid #7a5a1f; color: #ffe1a3; }
/* [WATCHUI5] The now-playing detail panel sits where the old Settings section
 * was, directly below the player. A still at the left and the text column at
 * the right; on a narrow page the text wraps under the still. Every optional
 * element is hidden by its own `hidden` attribute, never rendered empty. */
#now-detail { display: flex; flex-wrap: wrap; gap: 0.9rem 1.1rem; align-items: flex-start; }
#now-detail-thumb { flex: none; width: 14rem; max-width: 100%; aspect-ratio: 16 / 9; object-fit: cover; border-radius: 6px; background: #0b0e12; border: 1px solid #2b323c; }
#now-detail-thumb[hidden] { display: none; }
#now-detail-text { flex: 1 1 16rem; min-width: 0; }
#now-detail-station { margin: 0.1rem 0 0.35rem 0; font-size: 1.25rem; overflow-wrap: anywhere; }
#now-detail-title { margin: 0 0 0.45rem 0; font-size: 1rem; font-weight: 600; }
#now-detail-desc { margin: 0.2rem 0 0.5rem 0; color: #c9d3df; font-size: 0.92rem; line-height: 1.45; white-space: pre-line; }
#now-detail-long-wrap { margin: 0.35rem 0 0 0; color: #aeb7c4; font-size: 0.88rem; }
#now-detail-long-wrap summary { cursor: pointer; color: #9fc6e8; }
#now-detail-long { margin: 0.35rem 0 0 0; line-height: 1.45; white-space: pre-line; }
#now-detail-hint { margin: 0.2rem 0 0 0; }
/* [WATCHUI4] The player chrome is grouped at the UPPER right: the channel-list
 * pill and, to its right, the gear that opens the settings overlay. The
 * channel pill keeps an explicit top/right offset and no bottom offset; its
 * right margin leaves room for the fixed-width gear so both stay grouped.
 * The chrome is hidden in fullscreen (native controls take over) and while
 * either overlay is open (the panel's × / Escape / row tap close it). */
#channel-list-button { position: absolute; top: 0.6rem; right: 0.6rem; margin-right: 2.45rem; z-index: 4; background: rgba(10, 14, 18, 0.78); color: #eef1f5; border: 1px solid rgba(255, 255, 255, 0.35); border-radius: 999px; padding: 0.4rem 0.85rem; cursor: pointer; -webkit-backdrop-filter: blur(4px); backdrop-filter: blur(4px); }
#channel-list-button:hover { background: rgba(38, 48, 59, 0.92); }
#settings-button { position: absolute; top: 0.6rem; right: 0.6rem; z-index: 4; box-sizing: border-box; width: 2.1rem; height: 2.1rem; line-height: 1; background: rgba(10, 14, 18, 0.78); color: #eef1f5; border: 1px solid rgba(255, 255, 255, 0.35); border-radius: 999px; font-size: 1.1rem; cursor: pointer; -webkit-backdrop-filter: blur(4px); backdrop-filter: blur(4px); }
#settings-button:hover { background: rgba(38, 48, 59, 0.92); }
#player-frame:fullscreen { aspect-ratio: auto; }
#player-frame:-webkit-full-screen { aspect-ratio: auto; }
#player-frame:fullscreen #channel-list-button { display: none; }
#player-frame:-webkit-full-screen #channel-list-button { display: none; }
#player-frame:fullscreen #settings-button { display: none; }
#player-frame:-webkit-full-screen #settings-button { display: none; }
#player-frame.panel-open #channel-list-button { display: none; }
#player-frame.panel-open #settings-button { display: none; }
#player-frame:fullscreen #channel-overlay { display: none; }
#player-frame:-webkit-full-screen #channel-overlay { display: none; }
#player-frame:fullscreen #settings-overlay { display: none; }
#player-frame:-webkit-full-screen #settings-overlay { display: none; }
#channel-overlay { position: absolute; inset: 0; z-index: 3; display: flex; align-items: stretch; justify-content: flex-end; padding: 0.5rem; background: rgba(4, 7, 10, 0.35); }
#channel-overlay[hidden] { display: none; }
#channel-panel { display: flex; flex-direction: column; width: min(22rem, 100%); max-height: 100%; background: rgba(13, 17, 23, 0.85); border: 1px solid rgba(255, 255, 255, 0.18); border-radius: 8px; box-shadow: 0 8px 24px rgba(0, 0, 0, 0.45); -webkit-backdrop-filter: blur(6px); backdrop-filter: blur(6px); color: #eef1f5; overflow: hidden; }
#channel-head { display: flex; align-items: center; gap: 0.5rem; padding: 0.6rem 0.6rem 0.4rem 0.6rem; }
p.tabs { display: flex; flex: 1 1 auto; gap: 0.3rem; margin: 0; }
p.tabs button { flex: 1 1 0; background: rgba(35, 42, 51, 0.78); color: #dfe6ee; border: 1px solid #35404d; border-radius: 6px; padding: 0.35rem 0.6rem; cursor: pointer; }
p.tabs button.active { background: #2f6fb2; border-color: #4b8fd6; color: #ffffff; font-weight: 700; }
#channel-close { flex: none; width: 2rem; height: 2rem; line-height: 1; background: transparent; color: #eef1f5; border: 1px solid rgba(255, 255, 255, 0.25); border-radius: 6px; font-size: 1.15rem; cursor: pointer; }
#channel-close:hover { background: rgba(255, 255, 255, 0.12); }
#channel-scroll { min-height: 0; overflow-y: auto; padding: 0 0.35rem 0.45rem 0.35rem; -webkit-overflow-scrolling: touch; }
#channel-rows { list-style: none; margin: 0; padding: 0; }
.channel-row { display: flex; align-items: center; gap: 0.5rem; box-sizing: border-box; width: 100%; text-align: left; background: transparent; color: #eef1f5; border: 0; border-bottom: 1px solid rgba(255, 255, 255, 0.08); padding: 0.5rem 0.55rem; cursor: pointer; }
.channel-row:hover { background: rgba(255, 255, 255, 0.08); }
.channel-row.current { background: rgba(47, 111, 178, 0.4); }
.channel-row.stale { color: #9aa4b1; }
.channel-row.unavailable { display: block; cursor: default; color: #9aa4b1; }
/* [WATCHUI5] The row is text only: station name and, when there is one, the
 * current programme title. The still and description moved to the detail
 * panel under the player. */
.channel-text { display: flex; flex-direction: column; flex: 1 1 auto; min-width: 0; }
.channel-name { display: block; font-weight: 600; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
.channel-prog { display: block; font-size: 0.8rem; color: #c9d3df; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
.channel-meta { display: block; font-size: 0.78rem; color: #aeb7c4; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
button { font: inherit; }
button.action { background: #26303b; color: #e7edf4; border: 1px solid #3a4654; border-radius: 6px; padding: 0.3rem 0.75rem; cursor: pointer; margin: 0 0.4rem 0.4rem 0; }
button.action:hover { background: #31404f; }
button.action:disabled { opacity: 0.5; cursor: default; }
#stale-note { background: #33290f; border: 1px solid #6d5719; color: #ffe1a3; border-radius: 6px; padding: 0.35rem 0.55rem; margin: 0 0.6rem 0.4rem 0.6rem; font-size: 0.82rem; }
#settings-table { border-collapse: collapse; width: 100%; font-variant-numeric: tabular-nums; }
#settings-table th, #settings-table td { text-align: left; padding: 0.35rem 0.5rem; border-bottom: 1px solid #2b323c; }
dl.status { display: grid; grid-template-columns: max-content 1fr; gap: 0.25rem 1rem; margin: 0; }
dl.status dt { color: #aeb7c4; }
dl.status dd { margin: 0; }
#job-line { color: #c9d3df; }
#log { background: #101318; border: 1px solid #2b323c; border-radius: 6px; padding: 0.6rem; min-height: 4rem; max-height: 14rem; overflow: auto; white-space: pre-wrap; font-size: 0.82rem; }
.note { color: #aeb7c4; font-size: 0.85rem; }
/* [WATCHUI4] The settings overlay uses the channel overlay's visual language:
 * a translucent dark panel anchored to the right of the player, with a header
 * row (title + ×) and one scrolling body. */
#settings-overlay { position: absolute; inset: 0; z-index: 3; display: flex; align-items: stretch; justify-content: flex-end; padding: 0.5rem; background: rgba(4, 7, 10, 0.35); }
#settings-overlay[hidden] { display: none; }
#settings { display: flex; flex-direction: column; width: min(26rem, 100%); max-height: 100%; background: rgba(13, 17, 23, 0.85); border: 1px solid rgba(255, 255, 255, 0.18); border-radius: 8px; box-shadow: 0 8px 24px rgba(0, 0, 0, 0.45); -webkit-backdrop-filter: blur(6px); backdrop-filter: blur(6px); color: #eef1f5; overflow: hidden; padding: 0; margin: 0; }
#settings-head { display: flex; align-items: center; gap: 0.5rem; padding: 0.6rem 0.6rem 0.4rem 0.9rem; }
#settings-head h2 { flex: 1 1 auto; margin: 0; }
#settings-close { flex: none; width: 2rem; height: 2rem; line-height: 1; background: transparent; color: #eef1f5; border: 1px solid rgba(255, 255, 255, 0.25); border-radius: 6px; font-size: 1.15rem; cursor: pointer; }
#settings-close:hover { background: rgba(255, 255, 255, 0.12); }
#settings-scroll { min-height: 0; overflow-y: auto; padding: 0 0.9rem 0.9rem 0.9rem; -webkit-overflow-scrolling: touch; }
#encoder-control { display: flex; gap: 0.3rem; margin: 0 0 0.5rem 0; }
#encoder-control button { flex: 1 1 0; background: rgba(35, 42, 51, 0.78); color: #dfe6ee; border: 1px solid #35404d; border-radius: 6px; padding: 0.35rem 0.6rem; cursor: pointer; }
#encoder-control button.active { background: #2f6fb2; border-color: #4b8fd6; color: #ffffff; font-weight: 700; }
#encoder-control button:disabled { opacity: 0.55; cursor: default; }
#encoder-fallback { padding: 0.35rem 0.55rem; border-radius: 6px; background: #3a2a12; border: 1px solid #7a5a1f; color: #ffe1a3; font-size: 0.82rem; }
#encoder-error { color: #ffb3ad; font-size: 0.82rem; }
</style>
</head>
<body>
<main>
<h1>XIT-SQR100</h1>

<section id="player-section">
<div class="now">
<span class="eyebrow">Now watching</span>
<span id="now-service">No service selected</span>
<span id="now-meta">Choose a service below to tune and play it.</span>
</div>
<div id="player-frame">
<video id="player" controls playsinline autoplay muted></video>
<button id="channel-list-button" type="button" aria-label="Open channel list" aria-controls="channel-overlay" aria-expanded="false">Channel list</button>
<button id="settings-button" type="button" aria-label="Open settings" aria-controls="settings-overlay" aria-expanded="false" title="Settings">⚙</button>
<div id="channel-overlay" hidden>
<div id="channel-panel" role="dialog" aria-label="Channel list">
<div id="channel-head">
<p class="tabs" id="channel-tabs">
<button id="tab-terrestrial" type="button" class="active" aria-pressed="true">地上波</button>
<button id="tab-bs" type="button" aria-pressed="false">BS</button>
<button id="tab-cs" type="button" aria-pressed="false">CS</button>
</p>
<button id="channel-close" type="button" aria-label="Close channel list">×</button>
</div>
<p id="stale-note" hidden>These listings may be stale. Use Refresh listings in Settings to update them.</p>
<div id="channel-scroll">
<ul id="channel-rows"></ul>
<p id="service-empty" class="note" hidden>No services are stored for this target yet.</p>
</div>
</div>
</div>
<div id="settings-overlay" hidden>
<div id="settings" role="dialog" aria-label="Settings">
<div id="settings-head">
<h2>Settings</h2>
<button id="settings-close" type="button" aria-label="Close settings">×</button>
</div>
<div id="settings-scroll">

<h3>Encoder</h3>
<p class="tabs" id="encoder-control" role="group" aria-label="HLS encoder">
<button id="encoder-software" type="button" class="active" aria-pressed="true">Software</button>
<button id="encoder-hardware" type="button" aria-pressed="false">Hardware</button>
</p>
<p id="encoder-status" class="note">Running: no encoder started yet · saved: software</p>
<p id="encoder-fallback" hidden>Hardware encoder was unavailable — software is in use.</p>
<p id="encoder-error" hidden></p>

<h3>Status</h3>
<dl class="status">
<dt>Current frequency</dt><dd id="status-current">-</dd>
<dt>Band</dt><dd id="status-band">-</dd>
<dt>Lock</dt><dd id="status-lock">-</dd>
<dt>Device</dt><dd id="status-init">-</dd>
<dt>Stream</dt><dd id="status-stream">-</dd>
<dt>Delivery</dt><dd id="status-delivery">-</dd>
<dt>Descramble state</dt><dd id="descramble-state">-</dd>
<dt>Descramble keys</dt><dd id="descramble-keys">-</dd>
<dt>HLS</dt><dd id="status-hls">-</dd>
</dl>
<p>
<button id="lock-button" class="action" type="button">Poll lock</button>
<button id="init-button" class="action" type="button">Init device</button>
<button id="start-button" class="action" type="button">Start stream</button>
<button id="stop-button" class="action" type="button">Stop stream</button>
</p>

<h3>Scan and listings</h3>
<p>
<button id="scan-target" class="action" type="button">Scan this target</button>
<button id="refresh-target" class="action" type="button">Refresh listings</button>
<button id="scan-all" class="action" type="button">Scan all</button>
<button id="refresh-all" class="action" type="button">Refresh all listings</button>
</p>
<p id="job-line">idle</p>

<h3>Manual tune</h3>
<form id="tune-form">
<label>Band
<select id="band-select">
<option value="isdb-t">ISDB-T (terrestrial)</option>
<option value="isdb-s">ISDB-S (satellite)</option>
</select>
</label>
<label>Frequency (Hz)
<input id="freq-input" type="number" min="1" value="473142000">
</label>
<button type="submit" class="action">Tune</button>
</form>

<h3>Store</h3>
<p class="note">Store: <span id="store-path">-</span></p>
<table id="settings-table">
<thead><tr><th>Target</th><th>Channels scanned</th><th>Listings refreshed</th></tr></thead>
<tbody id="settings-rows"></tbody>
</table>

<h3>Log</h3>
<pre id="log"></pre>
</div>
</div>
</div>
</div>
<p id="player-state">Idle — no stream started.</p>
<p id="player-fallback" hidden></p>
<p class="note"><a id="external-link" href="/stream.ts" target="_blank" rel="noopener">Open in external player (/stream.ts)</a>
— raw MPEG-TS for VLC, mpv or another player.</p>
</section>

<section id="now-detail" aria-label="Now playing">
<img id="now-detail-thumb" alt="" hidden>
<div id="now-detail-text">
<p class="eyebrow">Now playing</p>
<h2 id="now-detail-station">No service selected</h2>
<p id="now-detail-title" hidden></p>
<p id="now-detail-desc" hidden></p>
<details id="now-detail-long-wrap" hidden>
<summary>More about this programme</summary>
<p id="now-detail-long"></p>
</details>
<p id="now-detail-hint" class="note">Choose a service from the channel list to tune and play it.</p>
</div>
</section>
</main>
<script src="/assets/hls.min.js"></script>
<script>
"use strict";
const TARGETS = ["terrestrial", "bs", "cs"];
const TARGET_LABEL = {terrestrial: "地上波", bs: "BS", cs: "CS"};
const TARGET_BAND = {terrestrial: "isdb-t", bs: "isdb-s", cs: "isdb-s"};
const BAND_LABEL = {"isdb-t": "ISDB-T", "isdb-s": "ISDB-S"};
const HLS_URL = "/hls/live.m3u8";
const EXTERNAL_URL = "/stream.ts";
let activeTarget = "terrestrial";
let scanData = null;
let statusData = null;
/* [WATCHUI5] The merged live EIT view from `GET /api/live`, refreshed on the
 * existing 2 s status tick. The detail panel reads it for the playing service;
 * the stored row stays the fallback and owns the thumb URL. */
let liveData = null;
let selectedKey = null;
let playerToken = 0;
let hlsInstance = null;
let scanPolling = false;
let refreshPolling = false;
let refreshDone = {};
let lastViewKey = "";
/* [WATCHUI4] Encoder selector state. `encoderSetting` mirrors the saved
 * `hls_encoder`; `encoderSaving` disables the control while a POST is in
 * flight; `encoderError` is shown as text under the control. */
let encoderSetting = "software";
let encoderSaving = false;
/* [WATCHUI4] Start-phase retry timers for the hls.js path. */
let hlsStartTimer = null;
let hlsRetryTimer = null;
const START_GRACE_MS = 20000;
const START_RETRY_MS = 1000;
/* [INVESTIGATE] A 503 hls_waiting is a "not yet", not a dead end. Keep the
 * playlist probe alive while the gate fills, so the player can start as soon
 * as the server's gate watcher leaves the waiting state. */
const HLS_WAIT_BUDGET_MS = 30000;
const HLS_WAIT_RETRY_MS = 500;
const byId = function (id) { return document.getElementById(id); };
const sleep = function (ms) { return new Promise(function (resolve) { setTimeout(resolve, ms); }); };
const note = function (message) {
  const line = new Date().toISOString() + " " + message;
  const box = byId("log");
  box.textContent = line + "\n" + box.textContent;
};
const request = async function (path, options) {
  try {
    const response = await fetch(path, Object.assign({cache: "no-store"}, options));
    const text = await response.text();
    return {ok: response.ok, status: response.status, text: text};
  } catch (error) {
    return {ok: false, status: 0, text: String(error)};
  }
};
const call = async function (path, options) {
  const result = await request(path, options);
  if (!result.ok) {
    note(path + " -> " + (result.status === 0 ? "network error" : result.status) + " " + result.text);
    return null;
  }
  return result.text;
};
const errorCode = function (text) {
  try {
    const body = JSON.parse(text);
    return typeof body.error === "string" ? body.error : "";
  } catch (error) {
    return "";
  }
};
const formatWhen = function (seconds) {
  if (seconds === null || seconds === undefined) { return "never"; }
  return new Date(seconds * 1000).toLocaleString();
};
const setPlayerState = function (text) { byId("player-state").textContent = text; };
const showFallback = function (text) {
  const fallback = byId("player-fallback");
  fallback.textContent = text;
  fallback.hidden = false;
};
const hideFallback = function () {
  const fallback = byId("player-fallback");
  fallback.hidden = true;
  fallback.textContent = "";
};
const section = function (target) {
  if (scanData === null || scanData.targets === undefined) { return null; }
  return scanData.targets[target] || null;
};
const serviceKey = function (row, service) {
  return row.plan + ":" + service.service_id + ":" + row.freq_hz;
};
const serviceName = function (service) {
  return service.service_name === "" ? "(unnamed)" : service.service_name;
};
/* --- status --------------------------------------------------------------- */
const renderStatusBody = function () {
  const s = statusData;
  byId("status-band").textContent = s.band === null ? "-" : BAND_LABEL[s.band] || s.band;
  byId("status-current").textContent = s.freq_hz === null
    ? "No tuned frequency."
    : s.freq_hz + " Hz" + (s.band === null ? "" : " (" + (BAND_LABEL[s.band] || s.band) + ")");
  byId("status-lock").textContent = s.lock === null
    ? "not polled"
    : s.lock.state + " (byte " + s.lock.byte
      + (s.lock.page === undefined
          ? ""
          : ", page " + s.lock.page.map(function (b) {
              return ("0" + b.toString(16)).slice(-2);
            }).join(" "))
      + ", " + s.lock.age_ms + " ms ago)";
  byId("status-init").textContent = s.device.initialised ? "initialised" : "not initialised";
  byId("status-stream").textContent = s.stream.running
    ? "running"
    : "stopped (" + (s.stream.stopped_reason === null ? "not started" : s.stream.stopped_reason) + ")";
  byId("status-delivery").textContent = s.stream.bytes + " bytes, "
    + s.stream.packets + " packets, " + s.stream.clients + " clients";
  const d = s.descramble || {};
  byId("descramble-state").textContent = (d.state || "-")
    + (d.enabled ? ", enabled" : "")
    + (d.backend ? ", backend " + d.backend : "")
    + (d.programs ? ", " + d.programs + " programme(s)" : "");
  byId("descramble-keys").textContent = (d.keys || "-")
    + ", card " + (d.card || "-")
    + (d.ecm_unpurchased ? ", unpurchased ECMs " + d.ecm_unpurchased : "")
    + (d.last_error ? ", error " + d.last_error : "");
  const h = s.hls_stage || {};
  /* [WATCHUI4] The selector is refreshed from the same status document (the
   * page's existing 2 s poll); a save in flight owns the control until it
   * answers. */
  if (!encoderSaving
      && (h.encoder_setting === "software" || h.encoder_setting === "hardware")) {
    encoderSetting = h.encoder_setting;
  }
  byId("status-hls").textContent = (h.state || "-")
    + ", encoder " + (h.encoder || "none")
    + ", running " + (h.encoder_active || "none")
    + (h.encoder_fell_back ? " (fell back to software)" : "")
    + ", " + (h.segments || 0) + "/" + (h.segments_total || 0) + " segments"
    + (h.last_error ? ", error " + h.last_error : "");
  renderEncoder();
  if (selectedKey === null) {
    byId("now-meta").textContent = s.freq_hz === null
      ? "Choose a service from the channel list to tune and play it."
      : "Current tuner frequency: " + s.freq_hz + " Hz. Choose a service from the channel list.";
  }
};
const syncView = function () {
  if (scanData === null) { return; }
  const s = statusData;
  const viewKey = [
    activeTarget,
    s === null ? "" : s.band,
    s === null ? "" : s.freq_hz,
    s === null ? "" : (s.stream.running ? "1" : "0"),
    selectedKey === null ? "" : selectedKey
  ].join("|");
  if (viewKey !== lastViewKey) {
    lastViewKey = viewKey;
    renderServices();
  }
};
const renderStatus = async function () {
  const result = await request("/api/status");
  if (!result.ok) {
    if (result.status !== 0) { note("/api/status -> " + result.status + " " + result.text); }
    return;
  }
  try {
    statusData = JSON.parse(result.text);
  } catch (error) {
    note("status: " + error);
    return;
  }
  renderStatusBody();
  syncView();
  /* [WATCHUI5] The same tick refreshes the live EIT view and the detail
   * panel; no extra polling loop is created. */
  await refreshLive();
};
/* --- the encoder selector -------------------------------------------------- */
/* [WATCHUI4] Software / Hardware is a segmented control in the settings panel,
 * matching the band toggle's style. It is initialised from GET /api/settings,
 * disabled while a POST is in flight, and its "running" line plus the
 * hardware-fallback note come from /api/status on the existing poll. */
const setEncoderControlsDisabled = function (disabled) {
  for (const value of ["software", "hardware"]) {
    byId("encoder-" + value).disabled = disabled;
  }
};
const setEncoderError = function (text) {
  const line = byId("encoder-error");
  line.textContent = text;
  line.hidden = text === "";
};
const renderEncoder = function () {
  for (const value of ["software", "hardware"]) {
    const button = byId("encoder-" + value);
    const active = value === encoderSetting;
    button.className = active ? "active" : "";
    button.setAttribute("aria-pressed", active ? "true" : "false");
    button.disabled = encoderSaving;
  }
  const h = statusData === null ? {} : (statusData.hls_stage || {});
  const running = h.encoder_active;
  byId("encoder-status").textContent = (running === "software" || running === "hardware")
    ? "Running: " + running + " encoder · saved: " + encoderSetting
    : "Running: no encoder started yet · saved: " + encoderSetting;
  byId("encoder-fallback").hidden = h.encoder_fell_back !== true;
};
const loadEncoder = async function () {
  const result = await request("/api/settings");
  if (!result.ok) {
    if (result.status !== 0) { note("/api/settings -> " + result.status + " " + result.text); }
    return;
  }
  try {
    const body = JSON.parse(result.text);
    if (body.hls_encoder === "software" || body.hls_encoder === "hardware") {
      encoderSetting = body.hls_encoder;
    }
  } catch (error) {
    note("settings: " + error);
    return;
  }
  renderEncoder();
};
const saveEncoder = async function (value) {
  if (encoderSaving || value === encoderSetting) { return; }
  encoderSaving = true;
  setEncoderError("");
  setEncoderControlsDisabled(true);
  const result = await request("/api/settings", {
    method: "POST",
    headers: {"Content-Type": "application/json"},
    body: JSON.stringify({hls_encoder: value})
  });
  encoderSaving = false;
  setEncoderControlsDisabled(false);
  if (!result.ok) {
    const code = errorCode(result.text);
    setEncoderError("Could not save the encoder setting ("
      + (code === "" ? result.status : code) + ").");
    note("/api/settings -> " + result.status + " " + result.text);
    renderEncoder();
    return;
  }
  encoderSetting = value;
  setEncoderError("");
  note("encoder setting saved: " + value);
  renderEncoder();
  /* The save stops the transcoder; refresh the running line once. */
  await renderStatus();
};
/* --- the now-playing detail panel ------------------------------------------ */
/* [WATCHUI5] The panel sits where the old Settings section was, directly under
 * the player. It follows the selected/playing service and is refreshed on the
 * existing 2 s `/api/status` tick; that tick also reads `GET /api/live`, so
 * there is still exactly one polling timer. */
const safeThumb = function (service) {
  if (typeof service.thumb !== "string" || service.thumb === "") { return ""; }
  /* A same-origin path only: the page never requests an external origin. */
  if (service.thumb.charAt(0) !== "/" || service.thumb.charAt(1) === "/") { return ""; }
  return service.thumb;
};
/* The stored service the page selected, if it is still in the scan store. */
const storedSelection = function () {
  if (selectedKey === null || scanData === null) { return null; }
  for (const target of TARGETS) {
    const item = section(target);
    if (item === null) { continue; }
    for (const row of item.results) {
      for (const service of row.services) {
        if (serviceKey(row, service) === selectedKey) {
          return {row: row, service: service};
        }
      }
    }
  }
  return null;
};
/* The /api/live view belongs to the tuned frequency. A service whose key
 * matches the page's selection is the playing one; its EIT fields are the
 * freshest. It carries no thumb URL of its own yet, so the stored row's still
 * is the fallback in `renderNowDetail`. */
const liveSelection = function () {
  if (selectedKey === null || liveData === null || liveData.streaming !== true) { return null; }
  if (typeof liveData.target !== "string" || typeof liveData.freq_hz !== "number") { return null; }
  const services = Array.isArray(liveData.services) ? liveData.services : [];
  for (const service of services) {
    if (liveData.target + ":" + service.service_id + ":" + liveData.freq_hz === selectedKey) {
      return service;
    }
  }
  return null;
};
const setDetailText = function (id, text) {
  const node = byId(id);
  node.textContent = text;
  node.hidden = text === "";
};
/* A missing or broken still hides the image, leaving the text panel intact. */
const setDetailImage = function (url) {
  const image = byId("now-detail-thumb");
  if (url === "") {
    image.hidden = true;
    image.removeAttribute("src");
    return;
  }
  if (image.getAttribute("src") !== url) {
    image.removeAttribute("data-failed");
    image.src = url;
  }
  image.hidden = image.getAttribute("data-failed") === url;
};
const renderNowDetail = function () {
  const stored = storedSelection();
  const live = liveSelection();
  const service = live !== null ? live : (stored === null ? null : stored.service);
  const hint = byId("now-detail-hint");
  if (service === null) {
    byId("now-detail-station").textContent = "No service selected";
    setDetailText("now-detail-title", "");
    setDetailText("now-detail-desc", "");
    setDetailText("now-detail-long", "");
    byId("now-detail-long-wrap").hidden = true;
    setDetailImage("");
    hint.hidden = false;
    hint.textContent = selectedKey === null
      ? "Choose a service from the channel list to tune and play it."
      : "Waiting for programme information…";
    return;
  }
  hint.hidden = true;
  const storedService = stored === null ? null : stored.service;
  /* The live EIT view is authoritative, but a field it has not carried yet
   * falls back to the stored row, so an older store still shows its data. */
  const field = function (name) {
    const liveValue = service[name];
    if (typeof liveValue === "string" && liveValue !== "") { return liveValue; }
    if (storedService !== null && typeof storedService[name] === "string") {
      return storedService[name];
    }
    return "";
  };
  const station = field("service_name");
  byId("now-detail-station").textContent = station === "" ? "(unnamed)" : station;
  setDetailText("now-detail-title", field("now_title"));
  const short = field("now_desc");
  const long = field("now_desc_long");
  setDetailText("now-detail-desc", short);
  setDetailText("now-detail-long", long);
  byId("now-detail-long-wrap").hidden = long === "" || long === short;
  let thumb = safeThumb(service);
  if (thumb === "" && storedService !== null) { thumb = safeThumb(storedService); }
  setDetailImage(thumb);
};
/* `/api/live` costs no tuner time: the running stream's own PSI/EIT view. */
const refreshLive = async function () {
  const result = await request("/api/live");
  if (!result.ok) {
    if (result.status !== 0) { note("/api/live -> " + result.status + " " + result.text); }
    return;
  }
  try {
    liveData = JSON.parse(result.text);
  } catch (error) {
    note("live: " + error);
    return;
  }
  renderNowDetail();
};
/* --- the channel-list overlay ---------------------------------------------- */
const renderServices = function () {
  renderNowDetail();
  const list = byId("channel-rows");
  const empty = byId("service-empty");
  const staleNote = byId("stale-note");
  list.textContent = "";
  const target = section(activeTarget);
  if (target === null) {
    staleNote.hidden = true;
    empty.hidden = false;
    empty.textContent = "No services are stored for " + TARGET_LABEL[activeTarget] + " yet.";
    return;
  }
  /* Staleness is a flag, not a timestamp: the overlay never shows dates. */
  staleNote.hidden = !(target.fresh === false && target.results.length > 0);
  let rows = 0;
  for (const row of target.results) {
    if (row.lock !== "locked" && row.lock !== "stale") { continue; }
    if (row.services.length === 0) {
      const item = document.createElement("li");
      const info = document.createElement("div");
      info.className = "channel-row unavailable";
      const name = document.createElement("span");
      name.className = "channel-name";
      name.textContent = "(no services parsed)";
      const meta = document.createElement("span");
      meta.className = "channel-meta";
      meta.textContent = String(row.freq_hz) + " Hz · " + TARGET_LABEL[row.plan];
      info.appendChild(name);
      info.appendChild(meta);
      item.appendChild(info);
      list.appendChild(item);
      rows += 1;
      continue;
    }
    for (const service of row.services) {
      const item = document.createElement("li");
      const button = document.createElement("button");
      button.type = "button";
      button.className = "channel-row";
      if (row.lock === "stale") { button.className += " stale"; }
      const key = serviceKey(row, service);
      if (key === selectedKey) { button.className += " current"; }
      const text = document.createElement("span");
      text.className = "channel-text";
      const name = document.createElement("span");
      name.className = "channel-name";
      name.textContent = serviceName(service);
      text.appendChild(name);
      const title = typeof service.now_title === "string" ? service.now_title : "";
      if (title !== "") {
        const prog = document.createElement("span");
        prog.className = "channel-prog";
        prog.textContent = title;
        text.appendChild(prog);
      }
      button.appendChild(text);
      button.addEventListener("click", function () { selectService(row, service); });
      item.appendChild(button);
      list.appendChild(item);
      rows += 1;
    }
  }
  empty.hidden = rows !== 0;
  if (rows === 0) {
    empty.textContent = "No services are stored for " + TARGET_LABEL[activeTarget] + " yet.";
  }
};
const renderSettings = function () {
  byId("store-path").textContent = scanData === null ? "-" : scanData.store_path;
  const body = byId("settings-rows");
  body.textContent = "";
  if (scanData === null) { return; }
  for (const target of TARGETS) {
    const item = section(target);
    const tr = document.createElement("tr");
    const cells = [TARGET_LABEL[target],
      item === null ? "never" : formatWhen(item.scanned_at),
      item === null ? "never" : formatWhen(item.listings_refreshed_at)];
    for (const text of cells) {
      const td = document.createElement("td");
      td.textContent = text;
      tr.appendChild(td);
    }
    body.appendChild(tr);
  }
};
/* [WATCHUI4] One panel at a time. While a panel is open the player chrome is
 * hidden (`panel-open` on the frame) and the panel's own × / Escape / row tap
 * carry the close job, matching the chosen button/overlay behaviour. */
const setPanel = function (panel) {
  const channelOpen = panel === "channels";
  const settingsOpen = panel === "settings";
  byId("channel-overlay").hidden = !channelOpen;
  byId("settings-overlay").hidden = !settingsOpen;
  byId("channel-list-button").setAttribute("aria-expanded", channelOpen ? "true" : "false");
  byId("settings-button").setAttribute("aria-expanded", settingsOpen ? "true" : "false");
  byId("player-frame").classList.toggle("panel-open", channelOpen || settingsOpen);
  if (channelOpen) { renderServices(); }
  if (settingsOpen) { renderSettings(); renderEncoder(); }
};
const setChannelOpen = function (open) { setPanel(open ? "channels" : null); };
const setSettingsOpen = function (open) { setPanel(open ? "settings" : null); };
const setTab = function (target) {
  activeTarget = target;
  for (const name of TARGETS) {
    const tab = byId("tab-" + name);
    tab.className = name === target ? "active" : "";
    tab.setAttribute("aria-pressed", name === target ? "true" : "false");
  }
  lastViewKey = "";
  renderServices();
};
const loadAll = async function () {
  const text = await call("/api/scan");
  if (text === null) { return; }
  try {
    scanData = JSON.parse(text);
  } catch (error) {
    note("scan: " + error);
    return;
  }
  lastViewKey = "";
  renderServices();
  renderSettings();
  jobLine(scanData.job);
};
const loadTarget = async function (target) {
  const text = await call("/api/scan?target=" + encodeURIComponent(target));
  if (text === null) { return; }
  try {
    scanData.targets[target] = JSON.parse(text);
  } catch (error) {
    note("scan " + target + ": " + error);
    return;
  }
  lastViewKey = "";
  if (target === activeTarget) { renderServices(); }
  renderSettings();
};
/* --- scan and refresh jobs ------------------------------------------------- */
const jobLine = function (job) {
  if (job === null || job === undefined) {
    byId("job-line").textContent = "idle";
    return;
  }
  const parts = job.progress.map(function (item) {
    return TARGET_LABEL[item.target] + " " + item.done + "/" + item.total;
  });
  byId("job-line").textContent = job.kind + " " + job.state
    + (job.current === null ? "" : " (" + TARGET_LABEL[job.current] + ")")
    + " · " + parts.join(" · ")
    + (job.error === null ? "" : " · " + job.error);
};
const pollScanJob = async function () {
  const text = await call("/api/scan");
  if (text === null) { return; }
  try {
    scanData = JSON.parse(text);
  } catch (error) {
    note("scan: " + error);
    return;
  }
  jobLine(scanData.job);
  lastViewKey = "";
  renderServices();
  renderSettings();
  if (scanData.job !== null && (scanData.job.state === "running" || scanData.job.state === "queued")) {
    setTimeout(pollScanJob, 500);
  } else {
    scanPolling = false;
  }
};
const startScan = async function (target) {
  if (scanPolling) { return; }
  const text = await call("/api/scan?target=" + encodeURIComponent(target), {method: "POST"});
  if (text === null) { return; }
  scanPolling = true;
  setTimeout(pollScanJob, 250);
};
const pollRefreshJob = async function () {
  const text = await call("/api/refresh");
  if (text === null) { return; }
  let job = null;
  try { job = JSON.parse(text); } catch (error) { note("refresh: " + error); return; }
  jobLine(job);
  if (job === null) {
    refreshPolling = false;
    return;
  }
  for (const item of job.progress) {
    if (item.total > 0 && item.done >= item.total && refreshDone[item.target] !== true) {
      refreshDone[item.target] = true;
      await loadTarget(item.target);
    }
  }
  if (job.state === "running" || job.state === "queued") {
    setTimeout(pollRefreshJob, 500);
  } else {
    refreshPolling = false;
    await loadAll();
  }
};
const startRefresh = async function (target) {
  if (refreshPolling) { return; }
  refreshDone = {};
  const text = await call("/api/refresh?target=" + encodeURIComponent(target), {method: "POST"});
  if (text === null) { return; }
  refreshPolling = true;
  setTimeout(pollRefreshJob, 250);
};
/* --- playback ------------------------------------------------------------- */
/* [WATCHUI4] Start-phase retry timers belong to the current playback attempt;
 * stopping or restarting playback clears them. */
const clearHlsStartTimers = function () {
  if (hlsStartTimer !== null) { clearTimeout(hlsStartTimer); hlsStartTimer = null; }
  if (hlsRetryTimer !== null) { clearTimeout(hlsRetryTimer); hlsRetryTimer = null; }
};
const stopPlayback = function () {
  clearHlsStartTimers();
  if (hlsInstance !== null) {
    try { hlsInstance.destroy(); } catch (error) { note("hls destroy: " + error); }
    hlsInstance = null;
  }
  const video = byId("player");
  video.pause();
  video.removeAttribute("src");
  video.load();
};
/* [WATCHUI2] MSE (the vendored hls.js) is the preferred path. A positive
 * canPlayType("application/vnd.apple.mpegurl") is NOT proof that the browser
 * can load an HLS playlist: Android Chrome answers positively and then fails
 * with NotSupportedError. So hls.js is tried first whenever MSE is available;
 * native HLS is only the fallback for browsers without MSE (Safari/iOS). */
const hlsJsSupported = function () {
  return window.Hls !== undefined
    && typeof window.Hls.isSupported === "function"
    && window.Hls.isSupported();
};
const hlsJsLabel = function () {
  return "hls.js " + ((window.Hls && window.Hls.version) || "bundled");
};
const showPlaying = function (label) {
  hideFallback();
  setPlayerState("Playing (" + label + ")");
};
/* [WATCHUI4] The empty-playlist start phase. A channel switch restarts the
 * transcoder, so hls.js can load the playlist before the first segment exists
 * and raise a fatal networkError / levelEmptyError. Before any segment has
 * arrived that is a STARTING state: keep retrying the manifest for up to
 * START_GRACE_MS and show the failure banner only when the window closes with
 * no segment. Anything after the first segment (or past the window) is a
 * genuine failure and keeps the existing message. */
const isStartPhaseError = function (data) {
  if (data.type === "networkError") { return true; }
  return [
    "levelEmptyError", "levelLoadError", "levelLoadTimeOut",
    "manifestLoadError", "manifestLoadTimeOut", "manifestParsingError",
    "fragLoadError", "fragLoadTimeOut"
  ].indexOf(data.details) !== -1;
};
/* The hls.js/MSE path. Called first when MSE is available, and again when the
 * native fallback reports a load error and MSE turns out to be usable. */
const playWithHlsJs = function (token, startingState) {
  const Hls = window.Hls;
  const video = byId("player");
  clearHlsStartTimers();
  if (hlsInstance !== null) {
    try { hlsInstance.destroy(); } catch (error) { note("hls destroy: " + error); }
    hlsInstance = null;
  }
  video.pause();
  video.removeAttribute("src");
  video.load();
  /* Retry the manifest/level/fragment a few times inside hls.js itself, too:
   * these delays line up with the 20 s start window below. */
  hlsInstance = new Hls({
    lowLatencyMode: false,
    manifestLoadingMaxRetry: 8,
    manifestLoadingRetryDelay: 1000,
    levelLoadingMaxRetry: 8,
    levelLoadingRetryDelay: 1000,
    fragLoadingMaxRetry: 8,
    fragLoadingRetryDelay: 1000
  });
  let sawSegment = false;
  let graceDeadline = 0;
  const showFailure = function (data) {
    setPlayerState("Playback error (" + hlsJsLabel() + "): " + data.type + " / " + data.details);
    showFallback("HLS playback failed (" + data.details + "). Use the external player link.");
  };
  const keepStarting = function (details) {
    const now = Date.now();
    if (graceDeadline === 0) {
      graceDeadline = now + START_GRACE_MS;
      hlsStartTimer = setTimeout(function () {
        hlsStartTimer = null;
        if (token !== playerToken || sawSegment) { return; }
        const timeout = {type: "networkError", details: "noSegmentWithin" + (START_GRACE_MS / 1000) + "s"};
        showFailure(timeout);
      }, START_GRACE_MS);
    }
    if (now >= graceDeadline) {
      showFailure({type: "networkError", details: details});
      return;
    }
    hideFallback();
    setPlayerState("Starting… (waiting for the first segment: " + details + ")");
    if (hlsRetryTimer !== null) { clearTimeout(hlsRetryTimer); }
    hlsRetryTimer = setTimeout(function () {
      hlsRetryTimer = null;
      if (token !== playerToken || hlsInstance === null || sawSegment) { return; }
      try {
        hlsInstance.loadSource(HLS_URL);
      } catch (error) {
        note("hls reload: " + error);
      }
    }, START_RETRY_MS);
  };
  hlsInstance.on(Hls.Events.FRAG_LOADED, function () {
    if (token !== playerToken) { return; }
    sawSegment = true;
    clearHlsStartTimers();
  });
  hlsInstance.on(Hls.Events.MANIFEST_PARSED, function () {
    if (token !== playerToken) { return; }
    showPlaying(hlsJsLabel());
    const played = video.play();
    if (played !== undefined) {
      played.catch(function (error) {
        if (token !== playerToken) { return; }
        setPlayerState("Press play to start (" + hlsJsLabel() + "): " + error);
      });
    }
  });
  hlsInstance.on(Hls.Events.ERROR, function (event, data) {
    if (token !== playerToken || !data.fatal) { return; }
    if (!sawSegment && isStartPhaseError(data)) {
      keepStarting(data.details);
      return;
    }
    showFailure(data);
  });
  setPlayerState(startingState === undefined
    ? "Starting HLS playback (" + hlsJsLabel() + ")…"
    : startingState);
  hlsInstance.loadSource(HLS_URL);
  hlsInstance.attachMedia(video);
};
/* The native HLS fallback (Safari/iOS). Only reached when MSE is unavailable.
 * If the element still fails while loading, and hls.js is supported after all,
 * retry through MSE rather than reporting an error for a path that cannot
 * work. */
const playWithNativeHls = function (token) {
  const video = byId("player");
  let settled = false;
  const settle = function () {
    settled = true;
    video.removeEventListener("error", onError);
    video.removeEventListener("playing", onPlaying);
  };
  const onPlaying = function () {
    if (token !== playerToken) { return; }
    settle();
    showPlaying("native HLS");
  };
  const onError = function () {
    if (settled || token !== playerToken) { return; }
    settle();
    video.pause();
    video.removeAttribute("src");
    video.load();
    if (hlsJsSupported()) {
      playWithHlsJs(token, "Native HLS failed; switching to the bundled " + hlsJsLabel() + "…");
      return;
    }
    setPlayerState("Native HLS playback failed");
    showFallback("This browser cannot play the HLS stream: native HLS failed and the bundled hls.js has no MSE support. Use the external player link.");
  };
  video.addEventListener("error", onError);
  video.addEventListener("playing", onPlaying);
  setPlayerState("Starting HLS playback (native HLS)…");
  video.src = HLS_URL;
  const played = video.play();
  if (played !== undefined) {
    played.catch(function (error) {
      if (settled || token !== playerToken) { return; }
      if ((error && error.name === "NotSupportedError")
          || (video.error !== null && video.error !== undefined)) { onError(); return; }
      setPlayerState("Press play to start (native HLS).");
    });
  }
};
/* [INVESTIGATE] Probe the playlist, retrying the one 503 that is a wait rather
 * than a fault (`hls_waiting`: no programme's PIDs are decodable yet). Any
 * other status, or the budget expiring, is returned to the caller as before.
 * The body is read here, because a Response body can only be consumed once. */
const probeHlsPlaylist = async function (token) {
  const deadline = Date.now() + HLS_WAIT_BUDGET_MS;
  for (;;) {
    let response;
    try {
      response = await fetch(HLS_URL, {cache: "no-store"});
    } catch (error) {
      return {ok: false, status: 0, text: String(error)};
    }
    if (token !== playerToken) {
      return {ok: false, status: 0, text: "playback cancelled"};
    }
    if (response.ok) {
      return {ok: true, status: response.status, text: ""};
    }
    const text = await response.text();
    let code = "";
    try {
      const body = JSON.parse(text);
      code = typeof body.error === "string" ? body.error : "";
    } catch (error) {
      code = "";
    }
    if (response.status !== 503 || code !== "hls_waiting"
        || Date.now() >= deadline) {
      return {ok: false, status: response.status, text: text};
    }
    setPlayerState("Waiting for a decodable programme on the tuned multiplex…");
    await sleep(HLS_WAIT_RETRY_MS);
    if (token !== playerToken) {
      return {ok: false, status: 0, text: "playback cancelled"};
    }
  }
};
const startPlayback = async function (token) {
  stopPlayback();
  hideFallback();
  setPlayerState("Starting HLS playback…");
  /* A probe first, so a 501 (no encoder configured) or a 409 (no stream) is
   * shown as a sentence instead of an empty player. */
  const probe = await probeHlsPlaylist(token);
  if (token !== playerToken) { return; }
  if (!probe.ok) {
    const text = probe.text;
    let reason = text;
    try {
      const body = JSON.parse(text);
      reason = typeof body.error === "string"
        ? body.error + (body.message ? ": " + body.message : "")
        : (body.message || text);
    } catch (error) {
      reason = text;
    }
    setPlayerState("HLS unavailable (" + probe.status + ")");
    showFallback("The server cannot serve HLS right now (" + reason + "). Use the external player link, or start the server with an HLS encoder.");
    return;
  }
  const video = byId("player");
  /* [WATCHUI2] Bootstrap order: MSE (hls.js) first, native HLS only as a
   * fallback. A positive canPlayType is never enough to pick the native path:
   * on Android Chrome it is a false positive and the load then fails, while
   * the vendored hls.js would have played the same playlist. */
  if (hlsJsSupported()) {
    playWithHlsJs(token);
    return;
  }
  if (video.canPlayType("application/vnd.apple.mpegurl") !== "") {
    playWithNativeHls(token);
    return;
  }
  setPlayerState("HLS playback is not supported by this browser");
  showFallback("This browser has no MSE (the bundled hls.js did not load or has no MSE support) and no native HLS. Use the external player link to watch in VLC or mpv.");
};
/* --- tune and watch -------------------------------------------------------- */
const tuneWithWait = async function (token, band, freq) {
  for (let attempt = 0; attempt < 120; attempt += 1) {
    const result = await request("/api/tune?band=" + encodeURIComponent(band)
      + "&freq_hz=" + encodeURIComponent(freq), {method: "POST"});
    if (result.ok) { return true; }
    note("/api/tune -> " + result.status + " " + result.text);
    const code = errorCode(result.text);
    if (code === "scan_running" || code === "refresh_running") {
      setPlayerState("Waiting for the running scan or listings refresh to release the tuner…");
      await sleep(1000);
      if (token !== playerToken) { return false; }
      continue;
    }
    setPlayerState("Tune failed (" + (code === "" ? result.status : code) + ") — see the log");
    return false;
  }
  setPlayerState("Tune timed out waiting for the tuner");
  return false;
};
const startStreamWithWait = async function (token) {
  for (let attempt = 0; attempt < 60; attempt += 1) {
    const result = await request("/api/stream?action=start", {method: "POST"});
    if (result.ok) { return true; }
    note("/api/stream -> " + result.status + " " + result.text);
    const code = errorCode(result.text);
    if (code === "scan_running" || code === "refresh_running") {
      setPlayerState("Waiting for the running scan or listings refresh to release the tuner…");
      await sleep(1000);
      if (token !== playerToken) { return false; }
      continue;
    }
    setPlayerState("The stream did not start (" + (code === "" ? result.status : code) + ") — see the log");
    return false;
  }
  setPlayerState("Stream start timed out waiting for the tuner");
  return false;
};
const selectService = async function (row, service) {
  /* A tapped row closes the overlay and switches in the same gesture. */
  setChannelOpen(false);
  const token = playerToken + 1;
  playerToken = token;
  selectedKey = serviceKey(row, service);
  byId("now-service").textContent = serviceName(service);
  byId("now-meta").textContent = (service.provider_name === null ? "" : service.provider_name + " · ")
    + row.freq_hz + " Hz · " + TARGET_LABEL[row.plan];
  setPlayerState("Stopping the previous stream and tuning " + row.freq_hz + " Hz…");
  lastViewKey = "";
  renderServices();
  /* Stop first: a tune on a running stream is refused (409 stream_running),
   * and stop is idempotent when nothing is running. */
  await call("/api/stream?action=stop", {method: "POST"});
  if (token !== playerToken) { return; }
  const band = TARGET_BAND[row.plan] || row.band;
  const tuned = await tuneWithWait(token, band, row.freq_hz);
  if (token !== playerToken || !tuned) { lastViewKey = ""; renderServices(); return; }
  const started = await startStreamWithWait(token);
  if (token !== playerToken || !started) { lastViewKey = ""; renderServices(); return; }
  note("tuned " + TARGET_LABEL[row.plan] + " " + row.freq_hz + " Hz and started the stream");
  await renderStatus();
  if (token !== playerToken) { return; }
  await startPlayback(token);
  lastViewKey = "";
  renderServices();
};
/* --- wiring ---------------------------------------------------------------- */
for (const target of TARGETS) {
  byId("tab-" + target).addEventListener("click", function () { setTab(target); });
}
byId("channel-list-button").addEventListener("click", function () {
  setChannelOpen(byId("channel-overlay").hidden);
});
byId("channel-close").addEventListener("click", function () { setChannelOpen(false); });
byId("settings-button").addEventListener("click", function () {
  setSettingsOpen(byId("settings-overlay").hidden);
});
byId("settings-close").addEventListener("click", function () { setSettingsOpen(false); });
byId("now-detail-thumb").addEventListener("error", function () {
  const image = byId("now-detail-thumb");
  image.hidden = true;
  image.setAttribute("data-failed", image.getAttribute("src") || "");
});
document.addEventListener("keydown", function (event) {
  if (event.key !== "Escape") { return; }
  if (!byId("channel-overlay").hidden) { setChannelOpen(false); }
  if (!byId("settings-overlay").hidden) { setSettingsOpen(false); }
});
/* In fullscreen the native controls own the screen: close the panels and hide
 * the chrome. On a player that is not fullscreen (this browser never enters
 * fullscreen through this page), the chrome stays available. */
document.addEventListener("fullscreenchange", function () {
  if (document.fullscreenElement) { setPanel(null); }
});
document.addEventListener("webkitfullscreenchange", function () {
  if (document.webkitFullscreenElement) { setPanel(null); }
});
for (const value of ["software", "hardware"]) {
  byId("encoder-" + value).addEventListener("click", function () { saveEncoder(value); });
}
byId("scan-target").addEventListener("click", function () { startScan(activeTarget); });
byId("refresh-target").addEventListener("click", function () { startRefresh(activeTarget); });
byId("scan-all").addEventListener("click", function () { startScan("all"); });
byId("refresh-all").addEventListener("click", function () { startRefresh("all"); });
byId("tune-form").addEventListener("submit", async function (event) {
  event.preventDefault();
  const token = playerToken + 1;
  playerToken = token;
  const band = byId("band-select").value;
  const freq = byId("freq-input").value;
  selectedKey = null;
  setPlayerState("Tuning " + freq + " Hz…");
  await call("/api/stream?action=stop", {method: "POST"});
  stopPlayback();
  if (token !== playerToken) { return; }
  const tuned = await tuneWithWait(token, band, freq);
  if (token !== playerToken || !tuned) { return; }
  byId("now-service").textContent = "Manual tune";
  byId("now-meta").textContent = freq + " Hz · " + (BAND_LABEL[band] || band);
  setPlayerState("Tuned " + freq + " Hz. Press Start stream to play it.");
  await renderStatus();
  lastViewKey = "";
  renderServices();
});
byId("lock-button").addEventListener("click", async function () {
  await call("/api/lock");
  await renderStatus();
});
byId("init-button").addEventListener("click", async function () {
  await call("/api/init", {method: "POST"});
  await renderStatus();
});
byId("start-button").addEventListener("click", async function () {
  const token = playerToken + 1;
  playerToken = token;
  const started = await startStreamWithWait(token);
  await renderStatus();
  if (started && selectedKey !== null) { await startPlayback(token); }
});
byId("stop-button").addEventListener("click", async function () {
  playerToken += 1;
  stopPlayback();
  selectedKey = null;
  byId("now-service").textContent = "No service selected";
  byId("now-meta").textContent = "Choose a service from the channel list to tune and play it.";
  setPlayerState("Stopped.");
  hideFallback();
  await call("/api/stream?action=stop", {method: "POST"});
  await renderStatus();
  lastViewKey = "";
  renderServices();
});
/* On load: the store first (instant last-known services), then the access-
 * triggered listings refresh (freshness window; coalesced server-side). The
 * player stays idle until a service is clicked, and nothing about the service
 * list carries a timestamp. */
loadAll().then(function () { startRefresh("auto"); });
loadEncoder();
renderStatus();
setInterval(renderStatus, 2000);
</script>
</body>
</html>
"##;

/// The vendored hls.js build, served at `/assets/hls.min.js`.
///
/// Exact upstream file: hls.js 1.7.4, `dist/hls.min.js`, Apache-2.0. Embedded
/// at compile time so the server stays one binary and the page needs no file
/// on disk or network fetch. Its licence text is kept beside it in the source
/// tree (`assets/hls.js.LICENSE`).
pub(crate) const HLS_JS: &[u8] = include_bytes!("../assets/hls.min.js");
