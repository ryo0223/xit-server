# xit-sqr100

A networked tuner stack for the Pixela Xit Square (XIT-SQR100) USB
ISDB-T/BS/CS tuner. It turns the USB stick into a home-network TV server:
live viewing in a web browser, an EPG, and timer recordings converted to
MP4 — replacing the vendor's Windows-only software.

The USB protocol was reverse-engineered from the observable behaviour of
the vendor stack. No vendor code or firmware is included in this
repository.

## Features

- Terrestrial (ISDB-T) and satellite (ISDB-S, BS/CS) tuning with a single
  USB stick
- Live viewing in the browser: a WebAssembly MPEG-2 player with optional
  WebGPU super-resolution, ARIB captions rendered client-side
- EPG (guide) collection from the broadcast SI, with timer recordings
- Recordings converted to MP4 (H.264 + AAC) with commercial-cut support
- Split deployment is supported: a small board (e.g. a Raspberry Pi) hosts
  the tuner, a larger machine stores and converts the recordings

## Descrambling is not included

This repository contains **no descrambling implementation**. Scrambled
(pay) services are received and passed through exactly as broadcast.

If you have a lawful viewing setup of your own, the server can pipe the
transport stream through an **external decoder command** that you supply:

```
xit-server --decoder "your-decoder-command"
```

This is the same separation used by Mirakurun: the tuner server stays
clean, and the decoder is the operator's own responsibility. Free-to-air
services need no decoder.

## Components

- `src/` — a portable C core library: USB protocol, tuning, TS pump,
  ARIB SI parsing. Embeddable; a CUSE virtual-DVB adapter is a possible
  future step.
- `server/` — the Rust server (`xit-server`): HTTP API, guide store,
  recording scheduler, plus the x86-side recording receiver/converter.
- `wasm-player/` — the browser player served by `xit-server`.

## Build

```sh
# C core + tests
cmake -S . -B build && cmake --build build && ctest --test-dir build

# Server (Rust)
cargo build --release --manifest-path server/Cargo.toml
```

Requirements: Linux, libusb-1.0, a C compiler, Rust (stable), FFmpeg for
recording conversion (VAAPI used when available).

## Hardware

- Pixela Xit Square XIT-SQR100 (USB VID:PID 06b8:106b)
- Developed and tested on a Raspberry Pi 3A+ (DietPi / Debian 13,
  aarch64) with an x86-64 PC as the recording host. Other Linux hosts
  should work.

## Status

A personal project, published in the hope that it is useful to other
owners of this tuner. It works for the author's setup; expect rough
edges. No warranty of any kind.

## License

Apache License 2.0 — see [LICENSE](LICENSE).

Third-party components keep their own licenses; see [NOTICE](NOTICE)
for the full list. In short: the player core is built from FFmpeg
(LGPL-2.1-or-later, in its LGPL configuration, fetched from ffmpeg.org
at build time), the server bundles hls.js (Apache License 2.0) for its
optional HLS stage, libusb (LGPL) is linked dynamically as a system
library, and the super-resolution weights are the FSRCNN authors'
published model. The `mpegts.js` shipped in `wasm-player/` is this
project's own minimal demuxer, not the library of a similar name.
