# src/ffi — the Step 2 C ABI layer

This directory implements the frozen ABI in `xit_ffi.h` over the Step 1 core.
It is the **only** C code Step 2 adds, and it is additive: the default build
(`XIT_BUILD_FFI=OFF`) is byte-for-byte the Step 1 tree and its CTest count stays
12. With `-DXIT_BUILD_FFI=ON`, the `xit_ffi` static library and the `test_ffi`
test are built.

## Files and the two-translation-unit split

| File | Role |
|---|---|
| `xit_ffi.h` | the C ABI (`XIT_FFI_VERSION` 13) and the `XIT_FFI_OK` / `XIT_FFI_ERR_*` status constants that mirror the core enum |
| `xit_ffi.c` | ABI TU: includes `xit_ffi.h` + `xit_ffi_internal.h`, defines the exported names as one-line forwarders. Never includes a core header. |
| `xit_ffi_ctx.c` | core TU: includes `xit/*.h` + `xit_ffi_internal.h`, defines `struct xit_ctx` and every `xit_ffi_impl_*`. Never includes `xit_ffi.h`. |
| `xit_ffi_internal.h` | internal names only; no core header, no ABI header |
| `xit_ffi_ring.{c,h}` | the C-owned packet ring; includes only `<pthread.h>/<stddef.h>/<stdint.h>` |

Why: four ABI entry points (`xit_stream_start`, `xit_stream_stop`,
`xit_card_read`, `xit_card_write`) share a name with core functions of a
different signature, and C has no overloading (REPORT-STEP1.md D6). Keeping the
two header sets in separate translation units is what makes both callable;
gate S2 checks the include invariant mechanically (`grep` for `xit_ffi.h` in the
core TU and for `xit/` in the ABI TU must both return 0).

The archive exports the ABI entry points and their `xit_ffi_impl_*` internal
symbols. The ring's `xit_ffi_ring_*` helpers are internal too, are not part of
the ABI, and must never be bound by Rust.

## Ownership and lifetime

| ABI call | The C side allocates / retains | Caller must |
|---|---|---|
| `xit_open` | heap `xit_ctx`, ring, mutex/condvar, backend objects, fake transfer buffer | call `xit_close` once |
| `xit_close` | frees everything, stops the stream and joins the owner thread | not use `ctx` afterwards; `NULL` is a no-op |
| `xit_init/tune/lock/stream_start/stream_stop/card_read/card_write` | nothing that outlives the call | own every buffer |
| `xit_stream_read` | nothing; copies out of the ring | own `buf`, pass `cap` |
| `xit_last_error` | a `const char *` into `ctx` | copy it immediately; invalid until the next call on `ctx` |
| `xit_stream_stats` | nothing; copies counters | pass any output pointers (each may be `NULL`) |
| `xit_scan_plan` | nothing; a pure mapping | pass any output pointers (not both `NULL`) |
| `xit_scan_begin` | nothing; prepares the session | call it once before the channels; stop a stream first |
| `xit_scan_channel` | nothing; copies one row | pass any output pointers (each may be `NULL`) |
| `xit_scan_target_plan_count/plan` | nothing; a pure mapping | pass output pointers |
| `xit_scan_begin_target` | nothing; prepares the session and the target band | call once before the entries; stop a stream first |
| `xit_scan_entry` | nothing; copies one row | pass any output pointers (each may be `NULL`) |
| `xit_lock_page` | nothing; copies the semantic state and the raw page | pass a 3-byte page buffer when `page` is non-`NULL` |
| `xit_scan_entry_page` | nothing; copies one row and its raw page | pass a 3-byte page buffer when `page` is non-`NULL` |
| `xit_scan_capture` | nothing; copies service records | pass a non-empty array and cap; stop a stream first |
| `xit_live_services` | nothing; copies the live view | pass a non-empty array and cap |

No pointer into the ring, the core carry or a backend URB buffer ever escapes.
The core still allocates nothing; the FFI allocates.

## Threading: the owner thread is the only one that touches the device

`xit_open` starts one owner thread (256 KiB stack). That thread - and only that
thread - calls the core device/stream functions and libusb, including the
backend open. Every command is a job on a one-thread queue; the caller blocks
until its job's status and payload are ready. One command in flight is therefore
structural rather than enforced by a lock inside the core.

`xit_stream_read` does not post a job and never touches the core: it copies
whole packets out of the ring, which is the only object shared between the owner
thread and readers. In the server there is exactly one reader (the pump), which
fans out to clients above the FFI; the ring itself distributes bytes between
readers rather than broadcasting to them.

`xit_ctx` is still not thread-safe in the ABI sense: do not call `xit_close`
while another thread is inside an FFI call. Concurrent commands and reads are
tolerated by the actor/ring design, but the intended model is "one owner thread
above the FFI, copies in and out".

## The ring: 188-byte packets, drop-oldest, exact counters (CCP-1)

- Capacity: 4 MiB rounded **down** to whole packets = 22,310 packets =
  **4,194,280 bytes**. Override with the documented environment variable
  `XIT_FFI_RING_BYTES` (clamped to `[188, 64 MiB]`, rounded down to 188).
  Set it before `xit_open`; the server's `--ring-bytes` does exactly that.
- The core sink only ever forwards complete 188-byte packets, so the ring never
  holds a partial packet. Writes and reads use at most two `memcpy` segments;
  there is one mutex and one condition variable.
- Overflow policy is **drop-oldest whole packets**. The stream never stops
  because a consumer is slow, and drop-oldest is honest because CCP-1 exposes
  the count: `xit_stream_stats` reports `dropped` bytes. The former fail-closed
  policy is not implemented.
- Counters are exact: `produced_bytes == produced_packets * 188`,
  `consumed_bytes == consumed_packets * 188`,
  `dropped_bytes == dropped_packets * 188`, and for one stream
  `produced_bytes + dropped_bytes == offered bytes`.
- `xit_stream_read`: `cap == 0` returns 0; `0 < cap < 188` returns
  `XIT_ERR_SPACE`; otherwise it returns whole packets only, blocking up to
  `timeout_ms`. After a stop it **drains remaining packets first**, then returns
  `XIT_ERR_CANCELLED` until the next successful start. A read before any start
  returns `XIT_ERR_BUSY`. Any other ring state is a generic `XIT_ERR_IO`; the
  "buffer too small" status is produced only by the `cap < 188` check.
- Stop is **never wedging**: if the core's stop reports a failure, the ring is
  still stopped and `streaming` is cleared, and that status is returned
  unchanged (it is also in `xit_last_error`). A wedged context is worse than a
  stopped ring: a later start then surfaces the core's own state error if the
  stream really did not stop, and every later read sees `XIT_ERR_CANCELLED`
  instead of waiting forever. Stop while not streaming still calls the core and
  returns the core's own result (normally `XIT_OK`), as before.
- **All waits use `CLOCK_MONOTONIC`.** Both condition variables (the ring's and
  the context's) are created with `pthread_condattr_setclock(CLOCK_MONOTONIC)`,
  and `xit_ffi_ring_read`/`ctx_deadline` build their deadlines from
  `clock_gettime(CLOCK_MONOTONIC)`, so an NTP/wall-clock step cannot stretch or
  truncate a timeout. If `clock_gettime` itself fails, the read returns
  `XIT_ERR_TIMEOUT` rather than waiting on a fabricated (1970) deadline.

`xit_stream_stats(ctx, buffers, bytes, fixed, bad, dropped)` returns the core's
accepted-buffer / forwarded-byte / repaired / bad-marker counters plus the ring's
dropped bytes. Any output pointer may be `NULL`; all-NULL is `XIT_ERR_ARG`.

## Configuration that the frozen ABI has no room for

1. **`xit_open`'s `path`**:
   - `fake`: `buffers=<n>,size=<bytes>,bps=<rate>` (all optional). Defaults:
     unlimited buffers, 16,384-byte transfer, 3,700,000 bytes/s.
     `buffers=0`/absent means unlimited; `bps=0` means unpaced.
     A numeric value that overflows `unsigned long long` is rejected
     (`XIT_ERR_ARG`) instead of silently saturating.
     For the fake, `size=` is the transfer length and must equal the
     `urb_size` passed to `xit_stream_start` when both are given (a mismatch is
     `XIT_ERR_ARG`; silently preferring one source would make gate numbers
     depend on which one was set). The transfer buffer is capped at the captured
     nominal 153,408 bytes.
   - `libusb`: `NULL` means VID:PID discovery (`06b8:106b`); a non-NULL path is
     rejected because no selector exists.
   - [FIX4] fake scan fixtures: `scanms=<ms>` (0..3000, a pause per scan
     channel so an offline HTTP client can observe a running scan),
     `scanfail=<n>` (fail the nth scan channel, 1-based, with
     `XIT_FFI_ERR_IO`), `lockpat=<b.b...>` (up to 16 decimal or 0x-prefixed
     lock bytes, cycled per scan entry; the fake's automatic read returns the
     byte, so it is both the lock byte and the AGC on a locked entry) and
     `psimux=1` (a generated PAT/PMT/SDT/EIT multiplex, so the scan's service
     capture and the live EIT view can be driven offline). They are fixture
     plumbing, never protocol, and the libusb backend ignores them.
     [TRANSFORM-DEBUG3] `psiphase=<0..187>` delivers that multiplex as a
     continuous byte image starting that many bytes into it, so the first
     transfer begins mid-packet like a USB boundary (it implies `psimux=1`).
     [TRANSFORM-DEBUG5] `psiforce17=1` additionally makes the image byte at that
     start 0x17, so the first transfer begins mid-packet *and* leads with a byte
     that looks like a wire sync: the bench's phase-108 shape (with
     `psiphase=80`). Test fixture only; it changes no product code.
2. **`XIT_FFI_RING_BYTES`**: ring capacity override, as above.

Neither is a protocol fact and neither can influence device bytes.

## The three-target scan and service discovery (FIX5, ABI version 4)

`xit_scan_target_plan_count(target)` and `xit_scan_target_plan(target, index)`
expose the three plans (terrestrial 13..52, BS 12 transponders, CS110 12
transponders) from the C tables; BS-01 is 11,727,480,000 Hz, field 262370. A
scan is `xit_scan_begin_target(target)` followed by one `xit_scan_entry(target,
index)` per plan entry. The per-entry composition is the shared core one: the
cold tune with the captured pre-tune pacing, the five-frame acquisition (1.2 s
terrestrial, 3 s satellite) and one status block only after a lock. A negative
`xit_scan_entry()` return means the entry was not attempted; a per-entry device
error is a row with `lock = error` and the scan continues.

After a locked entry, `xit_scan_capture()` starts the stack's normal stream path
on the current frequency, parses PAT/PMT/SDT/EIT p/f for at most 5 s (stopping
early when the tables are complete; FIX7 raised the cap from ~3 s because the
measured SDT cadence is 3.56 s), stops the stream and copies up to
`XIT_FFI_SCAN_MAX_SERVICES` service records out. `tsid` is the stream's own
transport_stream_id when the PAT/SDT carried one (never a value inferred from
the frequency). A locked entry with no parseable tables is an empty list, not an
error. `xit_live_services()` is the same collector fed by the stream sink while
a stream runs, so the server can show the current service's now_title,
now_desc and now_desc_long without touching the tuner.

## The satellite acquisition page (FIX8, ABI version 5)

The vendor's ISDB-S acquisition poll reads **three** bytes of `0x03c8` per
five-frame cycle (`00 a0`; `f424=1`; `10`; `f424=0`; `0x2a 03c8` n=3), while the
terrestrial page is one byte. `xit_lock()` is now band-aware: on an ISDB-S tune
it issues the 3-byte cycle and returns the mapped semantic state (`0x03` for the
vendor's live signature, `0x35` status with level >= 0x70). `xit_lock_page()`
is the same poll plus the raw 3 bytes; on ISDB-T it reports `page_len` 1.
`xit_scan_entry_page()` is `xit_scan_entry()` plus the raw page: 3 bytes for a
satellite entry (locked or not), `page_len` 0 for terrestrial and for an entry
whose acquisition never completed a poll. Both are additive; the pre-FIX8
signatures are unchanged and `xit_lock()`/`xit_scan_entry()` remain the calls a
caller that does not need the page uses.

## The scan (FIX4, ABI version 3)

`xit_scan_plan(index)` maps 0..39 to channel 13..52 and its centre in Hz. A scan
is `xit_scan_begin()` followed by one `xit_scan_channel()` per channel; the
per-channel composition lives in the core (`xit/xit_scan.h`, `xit_scan.c`) and
is the same one the runner's `--scan-terrestrial` uses: the cold tune with the
captured pre-tune pacing, the five-frame acquisition bounded by 1.2 s and the
poll count, and one status block only after a lock.

The channel is the unit of work on purpose. The server's actor owns the device
thread and its job queue, so a 60-90 s scan cannot be one blocking FFI call: the
actor runs one channel per turn, publishes the row, and serves any queued job
between channels. A scan begin refuses with `XIT_FFI_ERR_BUSY` while a stream is
started or draining; the server's explicit sequencing is "stop the stream first,
restore nothing". A per-channel device error is a row (`lock = error`), not a
failed scan; a negative `xit_scan_channel()` return means the channel was not
attempted and the caller must not record it.

## Fake-backend determinism (test fixture, not protocol)

- The fake echoes a status-0 response and a one-byte payload 0x03, which is what
  the lock poll reads. Tune/init ignore response payload length; card reads use
  the requested length.
- A card read configures the fake to echo exactly the requested number of bytes
  (a deterministic pattern). This is fixture plumbing so the C test can prove
  copy/opacity semantics; the FFI still never asserts any APDU/T=1 field.
- A finite `buffers=<n>` stops the stream cleanly when exhausted; the ring keeps
  the last packets for the reader, which then sees `XIT_ERR_CANCELLED`.

## Deliberate non-goals

No TS parsing beyond the scan/live PSI collector (`xit_psi.c`: PAT/PMT/SDT/
EIT), no HTTP, JSON, sockets, filesystem, stdio in the device path,
`xit_log_set`, signals, `fork`, `pthread_cancel`, or second-tuner path.
The server's external decoder hook, profile filtering, and fan-out live above
this layer.
