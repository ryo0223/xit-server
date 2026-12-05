# xit-server — Step 2 control/streaming server

The Rust server for the XIT-SQR100 networked tuner: a std-only,
zero-third-party-crate HTTP/1.1 server over the frozen C FFI (ABI v9,
30 symbols). It initialises the tuner, tunes, polls for lock, and
streams the transport stream to multiple clients (`full` profile) or
per-client PID-filtered subsets (`pids` profile). Design and gates:
`../PLAN-STEP2.md`.

**Security note.** Step 2 has **no authentication and no TLS**
(PLAN-STEP2.md Q9). The default listen address is loopback
(`127.0.0.1:8077`). The systemd unit listens on `0.0.0.0:8077` —
only do that on a trusted home network.

## Install (target: Raspberry Pi, aarch64)

Recorded target decision (Q2, 2026-11-05): the Pi runs a 64-bit OS,
so the target triple is **`aarch64-unknown-linux-gnu`**.

```sh
sudo useradd --system --no-create-home --shell /usr/sbin/nologin xit
sudo install -m 0755 xit-server /usr/local/bin/xit-server
sudo install -m 0644 packaging/xit-server.service /etc/systemd/system/
sudo install -m 0644 packaging/99-xit-sqr100.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules && sudo udevadm trigger
sudo systemctl daemon-reload && sudo systemctl enable --now xit-server
```

The packaging files are **unverified until H1** (the first hardware
session on the Pi records what the install actually required,
including whether the udev rule is needed at all).

## Run (by hand)

```sh
xit-server                              # fake backend, 127.0.0.1:8077
xit-server --backend libusb             # real hardware (the only way
                                        # to touch the device)
xit-server --real --listen 0.0.0.0:8077 # LAN, trusted networks only
```

Then open `http://<host>:8077/` for the control page, or use the API
(`POST /api/init`, `POST /api/tune?band=isdb-t&freq_hz=473142000`,
`POST /api/stream?action=start`, `GET /stream.ts`,
`GET /stream.ts?profile=pids&pids=0x100,0x111`, `GET /api/status`,
`POST /api/scan?target=terrestrial|bs|cs|all`, `GET /api/scan`,
`POST /api/refresh?target=terrestrial|bs|cs|all|auto`, `GET /api/refresh`,
`GET /api/live`, `GET /thumbs/<band>-<freq_hz>-<service_id>.jpg`). The page has three tabs (地上波 / BS / CS), each listing the
scanned SERVICES by name; clicking one tunes its parent frequency and starts
the stream. "Scan all" runs the three targets sequentially as one job, and
"Refresh programmes" updates only the stored locked frequencies' names/titles
(the set is never replaced by a refresh). A page load calls
`POST /api/refresh?target=auto` once: the server applies a 30-minute freshness
window, serves the current/last tune's target first, coalesces repeated loads,
and queues the refresh while a stream is actively consumed (it runs when the
tuner is free; the tuned service's now_title comes from the live EIT at zero
tuner cost).

Each service in `GET /api/scan` carries `now_title`, `now_start` and
`now_end` (the EIT p/f present event, in epoch seconds), `now_desc` (the
short_event_descriptor's text) and `now_desc_long` (the concatenated
extended_event_descriptor item text, best-effort) plus `video_pid`, `pmt_pid`
and `thumb`. The scan capture waits up to 1.8 s past the base
tables for EIT. During a refresh, after the capture, the server drains up to
5 s of the normal stream and one background worker writes a
~320 px JPEG per service video PID under `thumbs/` beside the scan store;
the file is then served at `/thumbs/...` and its URL re-derived from the
service key on every store load. A full scan does not add that second dwell;
the first access-triggered refresh fills the stills.

Scan results persist in `./xit-scan-results.json` (override with
`--scan-store <PATH>`), written atomically after each completed target and
loaded at startup; a corrupt store is logged and starts empty. The settings
section of the page shows the per-target `scanned_at` /
`listings_refreshed_at` and the store path; the channel tabs show no dates.

The HLS encoder choice persists beside the scan store in `xit-settings.json`
(override with `--settings-store <PATH>`) and is loaded at startup:
`POST /api/settings` with `{"hls_encoder":"software"|"hardware"}` saves it and
stops the running transcoder, and `GET /api/settings` reads it back. `software`
is the default and keeps the historical libx264 pipeline; `hardware` uploads
decoded frames to VAAPI, deinterlaces with `deinterlace_vaapi` and encodes with
`h264_vaapi` on `/dev/dri/card0` at an 8 Mbit/s target (10 Mbit/s ceiling).
`/api/status`'s `hls` object adds `encoder_setting` (the saved choice),
`encoder_active` (what the current/last transcoder ran) and
`encoder_fell_back`. A hardware encoder that exits during its first seconds
before writing a segment is retried once with the software profile, so the
viewer keeps a live feed.

The fake backend accepts `--fake-scan-ms <MS>`, `--fake-scan-fail <N>`,
`--fake-lock-pat <b.b...>` (the scripted lock-byte cycle) and `--fake-psi`
(a generated PAT/PMT/SDT/EIT multiplex, so services and the live EIT view can
be driven offline); all are ignored by the real backend.

### External decoder (`--decoder`, default OFF)

`--decoder <command>` pipes the outgoing transport stream (live stream and
recording sink paths) through an external command via `/bin/sh -c <command>`
(stdin -> stdout). Without `--decoder`, the repaired transport stream passes
through unchanged.

If the decoder exits mid-stream, the server stops the stream and surfaces
`stopped_reason: "decoder_error"` (and `descramble.state: "error"`) in
`/api/status` without passing undecoded bytes through.

`/api/status` carries a `descramble` object reflecting the external decoder
pipe (`enabled`, `state`, `backend: "external"`, `transform: "<command>"`,
`input_bytes`, `output_bytes`, `last_error`).

## Develop (host)

```sh
cd server
cargo build --locked --workspace
cargo test  --locked --workspace
cargo fmt   --all -- --check
cargo clippy --locked --workspace --all-targets -- -D warnings
```

Prerequisite: `libusb-1.0-0-dev` (the FFI links the system libusb for
native builds). No other dependencies: the workspace is two crates
(`xit-server`, `xit-sys`) and zero third-party crates
(`DEPENDENCIES.md`).

## Cross (host → aarch64)

Host prerequisites (Debian/Ubuntu):

```sh
rustup target add aarch64-unknown-linux-gnu
sudo dpkg --add-architecture arm64
sudo apt-get update
sudo apt-get install gcc-aarch64-linux-gnu libusb-1.0-0-dev:arm64
```

Build (the `.cargo/config.toml` in this directory supplies the
linker; the env vars steer `xit-sys`' CMake build — a cross build
without `XIT_LIBUSB=ON` and a target libusb would produce a binary
that cannot run `--backend libusb`, and gate S19 rejects it):

```sh
cd server
XIT_LIBUSB=ON XIT_CMAKE_TOOLCHAIN="$PWD/toolchain-aarch64.cmake" \
  cargo build --release --locked --target aarch64-unknown-linux-gnu -p xit-server
file target/aarch64-unknown-linux-gnu/release/xit-server
```

Verify the artifact (S19): an `ELF 64-bit LSB pie executable, ARM
aarch64` whose `readelf -d` NEEDED list is only `libusb-1.0.so.0`,
`libc.so.6`, `libgcc_s.so.1` and the loader. It can be smoke-run on
the host under `qemu-aarch64` (package `qemu-user-static`) against
the fake backend:

```sh
qemu-aarch64 -L /usr/aarch64-linux-gnu \
  target/aarch64-unknown-linux-gnu/release/xit-server --backend fake
```
