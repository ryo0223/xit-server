/* xit_stream.c - core side of the asynchronous stream: carry, in-place TS repair,
 * forwarding to the caller's sink, stop bookkeeping.
 *
 * The backend owns the transfer buffers and the callback context; this file only
 * borrows a buffer for the duration of one callback and never stores the pointer.
 */
#include "xit/xit_stream.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xit/xit_commands.h"
#include "xit/xit_config.h"
#include "xit/xit_frame.h"
#include "xit/xit_log.h"

#define STREAM_DEFAULT_URB_COUNT 4u
#define STREAM_DEFAULT_URB_SIZE 16384u
#define STREAM_DEFAULT_STOP_MS 1000u

/* [TRANSFORM-DEBUG5] XIT_STREAM_TRACE=<non-empty, not "0"> writes one line per
 * backend callback (the first eight), one per grid decision, and the first eight
 * ring writes (in the FFI) to stderr. It is a bench diagnostic, off by default:
 * the sink runs on the backend's delivery thread, so this is a one-time getenv
 * plus a bounded number of fprintf calls, and no product decision reads it.
 *
 * One bench run with the variable set names the divergence: the callback lines
 * show the delivery shape (len/first4) and whether the grid was already known,
 * the grid-* lines show what find_ts_grid() actually saw (grid=-1 when it saw
 * no grid at all, never a misleading 0), and the FFI's ring-write lines show the
 * post-fixup bytes the server's pump will read. */
static int stream_trace_enabled(void)
{
    static int cached = -1;

    if (cached < 0) {
        const char *value = getenv("XIT_STREAM_TRACE");

        cached = (value != NULL && value[0] != '\0' &&
                  !(value[0] == '0' && value[1] == '\0'))
                     ? 1
                     : 0;
    }
    return cached;
}

static void stream_trace(const char *what, const struct xit_stream *s,
                         const uint8_t *data, size_t len, size_t grid)
{
    if (stream_trace_enabled() == 0) {
        return;
    }
    (void)fprintf(stderr,
                  "xit-stream: %s callback=%u len=%lu first4=%02x%02x%02x%02x "
                  "grid=%ld probe_len=%lu fixed=%llu bad=%llu\n",
                  what, (unsigned)s->buffers, (unsigned long)len,
                  (len > 0u) ? (unsigned)data[0] : 0u,
                  (len > 1u) ? (unsigned)data[1] : 0u,
                  (len > 2u) ? (unsigned)data[2] : 0u,
                  (len > 3u) ? (unsigned)data[3] : 0u,
                  (grid != XIT_TS_GRID_NONE) ? (long)grid : -1L,
                  (unsigned long)s->probe_len,
                  (unsigned long long)s->fixed,
                  (unsigned long long)s->bad_markers);
}

/* [TRANSFORM-DEBUG6] The grid decision itself: the window that was searched,
 * the offset it found (or -1), how many leading bytes that drops, and whether
 * the bounded search ran out and forced the non-TS fallback. The old line
 * printed the *decided* offset, so a not-found fallback and a genuine offset-0
 * grid both read "grid=0"; that ambiguity hid the bench failure for a round. */
static void stream_trace_decision(const struct xit_stream *s,
                                  const uint8_t *data, size_t window,
                                  size_t grid, int fallback)
{
    if (stream_trace_enabled() == 0) {
        return;
    }
    (void)fprintf(stderr,
                  "xit-stream: grid-probe callback=%u window=%lu "
                  "first4=%02x%02x%02x%02x grid=%ld skipped=%lu%s "
                  "fixed=%llu bad=%llu\n",
                  (unsigned)s->buffers, (unsigned long)window,
                  (window > 0u) ? (unsigned)data[0] : 0u,
                  (window > 1u) ? (unsigned)data[1] : 0u,
                  (window > 2u) ? (unsigned)data[2] : 0u,
                  (window > 3u) ? (unsigned)data[3] : 0u,
                  fallback ? -1L : (long)grid,
                  (unsigned long)(fallback ? 0u : grid),
                  fallback ? " fallback=1" : "",
                  (unsigned long long)s->fixed,
                  (unsigned long long)s->bad_markers);
}

size_t xit_ts_fixup(uint8_t *buf, size_t len, size_t *bad_markers)
{
    size_t complete;
    size_t fixes = 0u;
    size_t bad = 0u;
    size_t i;

    if (bad_markers != NULL) {
        *bad_markers = 0u;
    }
    if (buf == NULL) {
        return 0u;
    }
    complete = len / XIT_TS_PACKET_SIZE;
    for (i = 0u; i < complete; i++) {
        uint8_t *p = &buf[i * XIT_TS_PACKET_SIZE];

        if (*p == XIT_TS_SYNC_WIRE) {
            *p = XIT_TS_SYNC_STD;
            fixes++;
        } else if (*p != XIT_TS_SYNC_STD) {
            bad++;
        }
    }
    if (bad_markers != NULL) {
        *bad_markers = bad;
    }
    return fixes;
}

bool xit_ts_all_sync(const uint8_t *buf, size_t len, uint8_t expected)
{
    size_t complete;
    size_t i;

    if (buf == NULL) {
        return false;
    }
    complete = len / XIT_TS_PACKET_SIZE;
    if (complete == 0u) {
        return false;
    }
    for (i = 0u; i < complete; i++) {
        if (buf[i * XIT_TS_PACKET_SIZE] != expected) {
            return false;
        }
    }
    return true;
}

/* [FIX6] Finds the 188-byte packet grid: the smallest offset o at which four
 * consecutive 188-byte blocks start with a wire (0x17) or standard (0x47) sync
 * byte. Returns XIT_TS_GRID_NONE when the buffer does not show a grid (too
 * short, or not a TS stream). A buffer that already starts on the grid returns
 * 0, so the aligned path is unchanged.
 *
 * [TRANSFORM-DEBUG3] The test reads data[o + 3*188], so 4*188 bytes are exactly
 * enough to decide every offset within one packet.
 *
 * [TRANSFORM-DEBUG6] The scan is no longer limited to the first 188 offsets:
 * the caller may hand in an accumulated window longer than one probe (see
 * stream_probe()), and a grid that starts after a non-TS or different-phase
 * prefix must still be found. The search is O(len) and runs only while the grid
 * is unresolved, over at most XIT_TS_SEARCH_BYTES. */
static size_t find_ts_grid(const uint8_t *data, size_t len)
{
    size_t last;
    size_t o;

    if (data == NULL || len < 3u * XIT_TS_PACKET_SIZE + 1u) {
        return XIT_TS_GRID_NONE;
    }
    /* o is valid while data[o + 3*188] is inside the window. */
    last = len - (3u * XIT_TS_PACKET_SIZE + 1u);
    for (o = 0u; o <= last; o++) {
        size_t k;

        for (k = 0u; k < 4u; k++) {
            uint8_t b = data[o + k * XIT_TS_PACKET_SIZE];

            if (b != XIT_TS_SYNC_WIRE && b != XIT_TS_SYNC_STD) {
                break;
            }
        }
        if (k == 4u) {
            /* [FRAMEREPAIR] Verify the candidate grid holds beyond a 4-packet
             * stale prefix when more packets are available in the window. */
            size_t avail_pkts = (len - o) / XIT_TS_PACKET_SIZE;

            if (avail_pkts > 4u) {
                size_t check_pkts = (avail_pkts < 16u) ? avail_pkts : 16u;
                size_t hits = 0u;

                for (k = 0u; k < check_pkts; k++) {
                    uint8_t b = data[o + k * XIT_TS_PACKET_SIZE];

                    if (b == XIT_TS_SYNC_WIRE || b == XIT_TS_SYNC_STD) {
                        hits++;
                    }
                }
                if (hits + 1u < check_pkts) {
                    continue;
                }
            }
            return o;
        }
    }
    return XIT_TS_GRID_NONE;
}

/* Forwards one contiguous run of complete packets to the user sink after repair. */
static int forward(struct xit_stream *s, uint8_t *data, size_t len, uint32_t flags)
{
    size_t bad = 0u;
    size_t fixed;
    size_t total = len / XIT_TS_PACKET_SIZE;

    fixed = xit_ts_fixup(data, len, &bad);
    s->fixed += (uint64_t)fixed;
    s->bad_markers += (uint64_t)bad;
    s->bytes += (uint64_t)len;
    if (total > 0u) {
        if (bad * 2u < total) {
            s->bad_run = 0u;
        } else {
            s->bad_run += (uint32_t)bad;
        }
    }

    if (s->user_sink == NULL) {
        return XIT_SINK_OK;
    }
    return s->user_sink(s->user_ctx, data, len, flags);
}

/* Processes one contiguous run that is known to start on the packet grid:
 * completes a carried packet, repairs whole packets in place, and keeps the
 * trailing fragment. Runs in the backend's stream context. */
static int stream_feed(struct xit_stream *s, uint8_t *data, size_t len,
                       uint32_t out_flags)
{
    size_t offset = 0u;
    int rc;

    /* 1. Complete a packet left over from the previous buffer. */
    if (s->carry_len != 0u) {
        size_t need = XIT_TS_PACKET_SIZE - s->carry_len;

        if (len < need) {
            (void)memcpy(&s->carry[s->carry_len], data, len);
            s->carry_len += len;
            return XIT_SINK_OK;
        }
        (void)memcpy(&s->carry[s->carry_len], data, need);
        s->carry_len = 0u;
        s->first_done = 1u;
        rc = forward(s, s->carry, XIT_TS_PACKET_SIZE, out_flags);
        if (rc == XIT_SINK_STOP) {
            s->stop_requested = 1u;
            return XIT_SINK_STOP;
        }
        offset = need;
        out_flags &= ~(uint32_t)XIT_SINK_FLAG_FIRST;
    }

    /* 2. Whole packets straight from the backend's buffer, repaired in place. */
    if (len > offset) {
        size_t avail = len - offset;
        size_t whole = avail - (avail % XIT_TS_PACKET_SIZE);

        if (whole != 0u) {
            s->first_done = 1u;
            rc = forward(s, &data[offset], whole, out_flags);
            if (rc == XIT_SINK_STOP) {
                s->stop_requested = 1u;
                return XIT_SINK_STOP;
            }
            offset += whole;
        }
        /* 3. Keep the fragment for the next buffer. */
        if (len > offset) {
            (void)memcpy(s->carry, &data[offset], len - offset);
            s->carry_len = len - offset;
        }
    }

    return XIT_SINK_OK;
}

/* [TRANSFORM-DEBUG3] Accumulates the first XIT_TS_SEARCH_BYTES bytes across
 * backend buffers and decides the grid as soon as the accumulated window shows
 * one, then feeds the window from the grid plus whatever is left of the current
 * buffer.
 *
 * This is the fix for the DEBUG3 bench regression: FIX6 decided the grid from
 * the FIRST callback alone. A backend's first completion can be a single short
 * transfer (libusb ends a bulk transfer on a short packet), and when that
 * fragment was shorter than four packets and did not start with a sync byte,
 * FIX6 latched "no grid" and forwarded the whole stream on offset 0 for the
 * rest of the run: xit_ts_fixup then rewrote bytes at the wrong offsets, every
 * real 0x17 sync survived, and /stream.ts saw the raw
 * device stream.
 *
 * [TRANSFORM-DEBUG5] The window is the only decision, including when the first
 * buffer starts with a sync byte: a transfer that began 80 bytes into a packet
 * can start with a payload byte that happens to be 0x17.
 *
 * [TRANSFORM-DEBUG6] "No grid in the first 752 bytes" is NOT a decision. The
 * bench's live first completion is 512 bytes of a *different* grid than the
 * stream that follows it (the trace's probe window had three 0x17 starts from
 * the first completion and one from the real stream, so no offset had four),
 * and the old code turned that not-found into offset 0 and latched it for the
 * whole run. The window now keeps growing up to XIT_TS_SEARCH_BYTES and is
 * re-searched every callback; a grid that starts after the prefix is found and
 * the prefix is dropped. Only when the bounded search is exhausted is the
 * stream treated as non-TS and forwarded on offset 0 (the FIX5 fallback). */
static int stream_probe(struct xit_stream *s, uint8_t *data, size_t len,
                        uint32_t out_flags)
{
    size_t room = XIT_TS_SEARCH_BYTES - s->probe_len;
    size_t take = (len < room) ? len : room;
    size_t window;
    size_t grid = XIT_TS_GRID_NONE;
    int fallback = 0;
    int rc;

    if (take != 0u) {
        (void)memcpy(&s->probe[s->probe_len], data, take);
        s->probe_len += take;
    }
    window = s->probe_len;

    if (window >= XIT_TS_PROBE_BYTES) {
        grid = find_ts_grid(s->probe, window);
        if (grid == XIT_TS_GRID_NONE && window >= XIT_TS_SEARCH_BYTES) {
            /* The bounded search ran out: not a TS stream. Keep the FIX5
             * passthrough, but only after every window size was tried. */
            grid = 0u;
            fallback = 1;
        }
    }

    if (grid == XIT_TS_GRID_NONE) {
        if (window >= XIT_TS_PROBE_BYTES &&
            window < XIT_TS_PROBE_BYTES + XIT_TS_PACKET_SIZE) {
            /* One line for the first decidable window that showed no grid: the
             * bench divergence in a single run. */
            stream_trace("grid-hold", s, s->probe, window, XIT_TS_GRID_NONE);
        }
        return XIT_SINK_OK; /* not enough evidence yet; nothing is forwarded */
    }

    s->grid_known = 1u;
    s->fallback_mode = (uint8_t)fallback;
    s->bad_run = 0u;
    s->probe_len = 0u;
    stream_trace_decision(s, s->probe, window, grid, fallback);
    rc = stream_feed(s, &s->probe[grid], window - grid, out_flags);
    if (rc == XIT_SINK_STOP) {
        s->stop_requested = 1u;
        return XIT_SINK_STOP;
    }
    if (take < len) {
        /* The rest of this callback is a continuation of the same transfer, so
         * it is not the "first" forwarded buffer any more. */
        rc = stream_feed(s, &data[take], len - take,
                         out_flags & ~(uint32_t)XIT_SINK_FLAG_FIRST);
        if (rc == XIT_SINK_STOP) {
            s->stop_requested = 1u;
            return XIT_SINK_STOP;
        }
    }
    return XIT_SINK_OK;
}

/* The sink installed into the backend. Runs in the backend's stream context.
 *
 * [FIX6] The first backend buffer does not necessarily start on a TS packet
 * boundary. The stick's USB transfers can begin mid-packet (the 30 MB ch24
 * sample starts 20 bytes into a packet), and the FIX5 repair only inspected
 * byte 0 of each 188-byte block, so a mid-packet first buffer left every real
 * 0x17 sync byte unrepaired: the ring, /stream.ts and the PSI capture all saw
 * wire-format data on the wrong grid. Resolve the grid once, drop the leading
 * fragment (it is the tail of a packet whose start was never captured), and
 * then run the normal carry/repair path. A buffer that is already on the grid
 * takes the offset-0 path and is byte-for-byte the FIX5 behaviour.
 *
 * [TRANSFORM-DEBUG3] The resolution is no longer tied to one callback: a first
 * buffer shorter than the probe window that does not begin on a sync byte is
 * accumulated until the window is full, so a fragmented first transfer cannot
 * latch the wrong grid (see stream_probe()).
 *
 * [TRANSFORM-DEBUG5] The same holds for a short buffer that *does* begin on a
 * sync byte: offset 0 is never trusted from one byte. A single 0x17 at byte 0
 * can be a payload byte of a transfer that began mid-packet, and latching
 * offset 0 from it forwards the whole run on the wrong grid.
 *
 * [TRANSFORM-DEBUG6] And a window that shows no grid is not offset 0 either:
 * the bench's 512-byte first completion was on a different grid than the stream
 * after it, so the first 752 bytes had no 4-sync column and the old fallback
 * latched the raw stream. The window now grows until a grid appears (see
 * stream_probe()). */
static int stream_sink(void *ctx, uint8_t *data, size_t len, uint32_t flags)
{
    struct xit_stream *s = (struct xit_stream *)ctx;
    uint32_t out_flags = 0u;

    /* The core owns the sink flag namespace; a backend's flag value is not part
     * of this contract and is deliberately not forwarded. */
    (void)flags;

    if (s == NULL || data == NULL) {
        return XIT_SINK_DROP;
    }
    /* Not started: a callback that outlived a failed start (or arrives after a
     * successful stop) must touch neither counters, carry nor user sink. Answer
     * STOP so the backend quiesces. */
    if (s->started == 0u) {
        return XIT_SINK_STOP;
    }
    s->buffers++;
    if (s->buffers <= 8u) {
        stream_trace("callback", s, data, len, XIT_TS_GRID_NONE);
    }

    if (s->stop_requested != 0u) {
        return XIT_SINK_STOP;
    }

    if (s->first_done == 0u) {
        out_flags |= XIT_SINK_FLAG_FIRST;
    }
    if ((len % XIT_TS_PACKET_SIZE) != 0u) {
        out_flags |= XIT_SINK_FLAG_SHORT;
    }

    if (s->grid_known != 0u && s->fallback_mode == 0u && s->bad_run >= 32u) {
        stream_trace("grid-resync", s, data, len, XIT_TS_GRID_NONE);
        s->grid_known = 0u;
        s->carry_len = 0u;
        s->probe_len = 0u;
        s->bad_run = 0u;
    }

    if (s->grid_known == 0u) {
        /* [TRANSFORM-DEBUG6] Every first buffer goes through the accumulator:
         * a single large completion is copied into the search window too, so a
         * grid that starts after a prefix is found by the same code path. The
         * copy is bounded by XIT_TS_SEARCH_BYTES and happens once per stream. */
        return stream_probe(s, data, len, out_flags);
    }

    return stream_feed(s, data, len, out_flags);
}

/* [FIX2C] One 0x01 WRITE_MEM of a single XDATA byte. */
static int heartbeat_write_u8(struct xit_device *dev, uint32_t addr,
                              uint8_t value)
{
    uint8_t out[XIT_FRAME_MAX];
    size_t len;

    len = xit_cmd_write_mem(out, sizeof(out), dev->next_seq, addr, &value, 1u);
    if (len == 0u) {
        return XIT_ERR_ARG;
    }
    return xit_device_exec_raw(dev, out, len, NULL, 0u, NULL);
}

/* [FIX2C] One 0x00 READ_MEM of a single XDATA byte, with the same strict
 * one-byte response check the runner's FIX1 triple used. */
static int heartbeat_read_u8(struct xit_device *dev, uint32_t addr,
                             uint8_t *value)
{
    uint8_t out[XIT_FRAME_MAX];
    uint8_t resp[XIT_FRAME_MAX];
    struct xit_response parsed;
    size_t len;
    size_t resp_len = 0u;
    int rc;

    if (value == NULL) {
        return XIT_ERR_ARG;
    }
    len = xit_cmd_read_mem(out, sizeof(out), dev->next_seq, 1u, addr);
    if (len == 0u) {
        return XIT_ERR_ARG;
    }
    rc = xit_device_exec_raw(dev, out, len, resp, sizeof(resp), &resp_len);
    if (rc != XIT_OK) {
        return rc;
    }
    if (xit_response_parse(resp, resp_len, &parsed) != XIT_OK ||
        parsed.data_len != 1u) {
        return XIT_ERR_LENGTH;
    }
    *value = parsed.data[0];
    return XIT_OK;
}

int xit_stream_heartbeat(struct xit_device *dev, uint8_t *status)
{
    /* The vendor's stream-start heartbeat, from every captured stream start
     * (RETUNE-ANALYSIS 5.7): d8e9=01 ; d8e8=00 ; read d8e6. The read returns
     * 0x01 in all three episodes. */
    static const uint32_t addr_enable = 0x0000D8E9u;
    static const uint32_t addr_release = 0x0000D8E8u;
    static const uint32_t addr_status = 0x0000D8E6u;
    uint8_t value = 0u;
    int rc;

    if (dev == NULL) {
        return XIT_ERR_ARG;
    }
    rc = heartbeat_write_u8(dev, addr_enable, 0x01u);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = heartbeat_write_u8(dev, addr_release, 0x00u);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = heartbeat_read_u8(dev, addr_status, &value);
    if (rc != XIT_OK) {
        return rc;
    }
    if (status != NULL) {
        *status = value;
    }
    return XIT_OK;
}

int xit_stream_start(struct xit_stream *s, struct xit_device *dev,
                     const struct xit_stream_transport *io,
                     const struct xit_stream_config *cfg, xit_ts_sink_fn sink,
                     void *sink_ctx)
{
    struct xit_stream_config effective;
    int rc;

    if (s == NULL || io == NULL || io->start == NULL || io->stop == NULL) {
        return XIT_ERR_ARG;
    }
    if (s->started != 0u) {
        return XIT_ERR_BUSY;
    }

    if (cfg != NULL) {
        effective = *cfg;
    } else {
        effective.urb_count = STREAM_DEFAULT_URB_COUNT;
        effective.urb_size = STREAM_DEFAULT_URB_SIZE;
        effective.stop_timeout_ms = STREAM_DEFAULT_STOP_MS;
    }
    /* A zero URB count or size is a backend hazard, not "let the backend
     * choose": reject it before touching the stream or calling io->start, so a
     * rejected start changes nothing and a later valid one still works. */
    if (effective.urb_count == 0u || effective.urb_size == 0u) {
        return XIT_ERR_ARG;
    }

    (void)memset(&s->carry[0], 0, sizeof(s->carry));
    s->carry_len = 0u;
    (void)memset(&s->probe[0], 0, sizeof(s->probe));
    s->probe_len = 0u;
    s->buffers = 0u;
    s->stops = 0u;
    s->bytes = 0u;
    s->fixed = 0u;
    s->bad_markers = 0u;
    s->stop_requested = 0u;
    s->first_done = 0u;
    s->grid_known = 0u;
    s->fallback_mode = 0u;
    s->bad_run = 0u;
    s->heartbeat_sent = 0u;
    s->heartbeat_byte = 0u;
    s->dev = dev;
    s->io = io;
    s->user_sink = sink;
    s->user_ctx = sink_ctx;
    s->cfg = effective;

    /* [FIX2C] The vendor heartbeat is the last command traffic before the TS
     * URBs (RETUNE-ANALYSIS 1.2 phases 8/17/23). A caller with no device (the
     * synthetic unit tests) keeps the pre-FIX2C no-command start. A failure
     * aborts before any URB is submitted and leaves the stream not started. */
    if (dev != NULL) {
        uint8_t beat = 0u;

        rc = xit_stream_heartbeat(dev, &beat);
        if (rc != XIT_OK) {
            xit_log_event(XIT_LOG_ERROR, rc, 2);
            return rc;
        }
        s->heartbeat_sent = 1u;
        s->heartbeat_byte = beat;
    }

    s->started = 1u;
    rc = io->start(io->ctx, stream_sink, s, &s->cfg);
    if (rc != XIT_OK) {
        /* The backend may have submitted transfers before failing. Mark the
         * stream stopped first, so a late callback is refused by stream_sink,
         * then unwind the backend's own submissions exactly once. Both backends
         * make stop-after-a-failed-start safe (REPORT-FIX-STREAM.md, F3). */
        s->started = 0u;
        (void)io->stop(io->ctx, s->cfg.stop_timeout_ms);
        xit_log_event(XIT_LOG_ERROR, rc, 0);
    }
    return rc;
}

int xit_stream_stop(struct xit_stream *s, uint32_t timeout_ms)
{
    int rc;

    if (s == NULL) {
        return XIT_ERR_ARG;
    }
    if (s->started == 0u) {
        return XIT_OK; /* idempotent: nothing can call the sink */
    }

    rc = s->io->stop(s->io->ctx, timeout_ms);
    if (rc == XIT_OK) {
        s->started = 0u;
        s->stops++;
        s->carry_len = 0u;
        s->probe_len = 0u;
    } else {
        xit_log_event(XIT_LOG_ERROR, rc, 1);
    }
    return rc;
}

void xit_stream_destroy(struct xit_stream *s)
{
    uint32_t timeout;

    if (s == NULL) {
        return;
    }
    timeout = (s->cfg.stop_timeout_ms != 0u) ? s->cfg.stop_timeout_ms
                                             : STREAM_DEFAULT_STOP_MS;
    /* Blocking by design: no callback may survive destroy [RA 4.3.5]. A stop
     * that timed out leaves the stream NOT destroyable yet, so retry until it
     * quiesces: every attempt blocks inside the backend for up to `timeout`,
     * which makes this a wait rather than a busy-spin, and the memset happens
     * only once no callback can still reach the object. */
    while (s->started != 0u) {
        (void)xit_stream_stop(s, timeout);
    }
    (void)memset(s, 0, sizeof(*s));
}
