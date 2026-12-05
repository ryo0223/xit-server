/* test_ffi_stream_raw.c - the FFI stream-read path from a RAW device stream.
 *
 * The bench regression was: /stream.ts carried the raw device stream (0x17
 * sync on the device's own grid, phase 108) instead of the repaired 0x47
 * stream. The cause was the core sink resolving the 188-byte grid from the
 * FIRST backend callback only: a first completion shorter than four packets
 * that did not begin on a sync byte latched "no grid" and the whole run was
 * forwarded on offset 0.
 *
 * These cases drive the real ABI (xit_stream_read -> C ring) with the fake
 * backend's raw fixture: the generated PSI multiplex delivered as a byte image
 * starting `psiphase` bytes into it, so the first transfer begins mid-packet
 * exactly like a USB boundary. The sample carries a CRC-valid clear PAT, which
 * must be intact once the stream is repaired.
 *
 * The fake backend is used as a data source only: the fixup and the ring are
 * the product code under test.
 */
#define _POSIX_C_SOURCE 200809L

#include "test.h"

#include <stdint.h>
#include <string.h>
#include <time.h>

#include "xit_ffi.h"

/* Error/status constants only (XIT_OK). The core stream/card headers must not be
 * included here: they declare the four D6-colliding names with core signatures. */
#include "xit/xit_config.h"

/* Core constants only; the core headers must not be included in an ABI test
 * TU (the four D6-colliding names). Values mirror xit/xit_stream.h. */
#define TS_PACKET 188u
#define TS_SYNC_STD 0x47u
#define TS_SYNC_WIRE 0x17u
#define TS_TSID 0x1234u

/* The raw fixture starts this many bytes into the image: not a multiple of 188,
 * so the first sync sits at 188 - 80 = 108, the bench exhibit's phase. */
#define TS_RAW_PHASE 80u

#define READ_CAP 192512u /* 1024 packets, the server's read_chunk */

static uint8_t g_buf[READ_CAP];

static uint32_t crc32_mpeg(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    int bit;

    for (i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i] << 24;
        for (bit = 0; bit < 8; bit++) {
            crc = ((crc & 0x80000000u) != 0u) ? ((crc << 1) ^ 0x04C11DB7u)
                                              : (crc << 1);
        }
    }
    return crc;
}

/* Milliseconds since t0, for the read-loop wall-clock bounds. */
static long elapsed_ms(const struct timespec *t0)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }
    return (long)((now.tv_sec - t0->tv_sec) * 1000 +
                  (now.tv_nsec - t0->tv_nsec) / 1000000);
}

/* True when every complete 188-byte packet in buf starts with 0x47. */
static int all_std_sync(const uint8_t *buf, size_t len)
{
    size_t i;

    if (len < TS_PACKET) {
        return 0;
    }
    for (i = 0; i + TS_PACKET <= len; i += TS_PACKET) {
        if (buf[i] != TS_SYNC_STD) {
            return 0;
        }
    }
    return 1;
}

/* Finds a CRC-valid clear PAT with TSID 0x1234 in a repaired stream. This is
 * the assertion that the repair did not merely write 0x47 at plausible offsets
 * but preserved every payload byte: a wrong-grid fixup destroys the section. */
static int has_valid_pat(const uint8_t *buf, size_t len)
{
    size_t off;

    for (off = 0u; off + TS_PACKET <= len; off += TS_PACKET) {
        const uint8_t *pkt = buf + off;
        const uint8_t *sec;
        size_t ptr;
        size_t total;
        uint16_t pid;

        if (pkt[0] != TS_SYNC_STD || (pkt[1] & 0x40u) == 0u) {
            continue;
        }
        pid = (uint16_t)((((uint16_t)pkt[1] & 0x1Fu) << 8) | pkt[2]);
        if (pid != 0u) {
            continue;
        }
        ptr = pkt[4];
        if (ptr >= 184u) {
            continue;
        }
        sec = pkt + 5u + ptr;
        if ((size_t)(sec - pkt) + 3u > TS_PACKET) {
            continue;
        }
        if (sec[0] != 0x00u) {
            continue;
        }
        total = 3u + ((((size_t)sec[1] & 0x0Fu) << 8) | sec[2]);
        if (total < 12u || (size_t)(sec - pkt) + total > TS_PACKET) {
            continue;
        }
        if (crc32_mpeg(sec, total) != 0u) {
            continue;
        }
        if ((((uint16_t)sec[3] << 8) | sec[4]) == TS_TSID) {
            return 1;
        }
    }
    return 0;
}

static xit_ctx *open_raw(const char *extra)
{
    char path[192];
    char err[256];

    if (extra != NULL && extra[0] != '\0') {
        (void)snprintf(path, sizeof(path), "psiphase=%u,bps=8000000,buffers=0,%s",
                       (unsigned)TS_RAW_PHASE, extra);
    } else {
        (void)snprintf(path, sizeof(path), "psiphase=%u,bps=8000000,buffers=0",
                       (unsigned)TS_RAW_PHASE);
    }
    return xit_open("fake", path, err, sizeof(err));
}

/* [TRANSFORM-DEBUG3] The unfiltered path: the ring must carry repaired packets
 * even though the very first transfer started mid-packet. */
TEST_CASE(raw_mid_packet_stream_is_repaired_in_the_ring)
{
    xit_ctx *ctx = open_raw(NULL);
    size_t got = 0u;
    int32_t n;
    int reads = 0;
    uint64_t buffers = 0u;
    uint64_t bytes = 0u;
    uint64_t fixed = 0u;
    uint64_t bad = 0u;
    uint64_t dropped = 0u;
    struct timespec t0;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_tune(ctx, 0, 473142000ull), XIT_OK);
    /* One 188-byte transfer per callback: the bench's fragmented first
     * completion. A single 16 KiB transfer would hide the regression. */
    XIT_CHECK_INT(xit_stream_start(ctx, 4u, TS_PACKET), XIT_OK);
    (void)clock_gettime(CLOCK_MONOTONIC, &t0);

    /* 64 KiB is ~348 packets: enough for several repeats of the multiplex.
     * With one packet per callback each read returns one transfer's worth, so
     * the loop is bounded by wall time, not by a small read count. */
    while (got < 64u * 1024u && reads < 200000 && elapsed_ms(&t0) < 30000) {
        n = xit_stream_read(ctx, g_buf + got, READ_CAP - got, 100u);
        reads++;
        if (n <= 0) {
            continue;
        }
        got += (size_t)n;
    }
    XIT_CHECK(got >= 64u * 1024u);
    XIT_CHECK(got > 0u && g_buf[0] == TS_SYNC_STD);
    XIT_CHECK(all_std_sync(g_buf, got));
    XIT_CHECK(has_valid_pat(g_buf, got));
    /* A raw stream must not survive at any packet start. [EPG] The check used
     * to scan every byte, which was only true because the old fake multiplex
     * happened to contain no 0x17 byte; the schedule sections carry real
     * BCD/MJD time bytes (0x17 is a legal BCD minute/second), so the invariant
     * is the packet grid, not the payload. */
    {
        size_t at;
        int wire_sync_at_start = 0;

        for (at = 0u; at + TS_PACKET <= got; at += TS_PACKET) {
            if (g_buf[at] == TS_SYNC_WIRE) {
                wire_sync_at_start = 1;
            }
        }
        XIT_CHECK(wire_sync_at_start == 0);
    }

    XIT_CHECK_INT(xit_stream_stats(ctx, &buffers, &bytes, &fixed, &bad, &dropped),
                  XIT_FFI_OK);
    XIT_CHECK(fixed > 0u); /* 0x17 -> 0x47 rewrites really happened */
    XIT_CHECK_INT(bad, 0);
    XIT_CHECK_INT(xit_stream_stop(ctx), XIT_FFI_OK);
    xit_close(ctx);
}

/* [TRANSFORM-DEBUG5] The bench regression, end to end: the first transfer is a
 * single 188-byte completion that begins mid-packet but whose byte 0 happens to
 * be 0x17. Trusting that one sync latched offset 0 for the whole run, so the
 * ring (and /stream.ts) carried the raw device stream: a perfect 0x17 grid at
 * the device phase, no 0x47 grid anywhere, and almost no repair damage because
 * only the rare forwarded block that starts with 0x17 was rewritten. The grid
 * must come from the full 752-byte window instead. The start geometry is the
 * server's real one (urb_count 6, one 188-byte completion per callback). */
TEST_CASE(raw_coincidental_sync_first_byte_is_repaired)
{
    /* psiphase=80: the first sync is at 108. psiforce17=1: the transfer's
     * first byte is 0x17 although it is mid-packet. size=188: one packet per
     * callback, the fragmented-first-completion shape. */
    xit_ctx *ctx = open_raw("psiforce17=1,size=188");
    size_t got = 0u;
    int32_t n;
    int reads = 0;
    uint64_t buffers = 0u;
    uint64_t bytes = 0u;
    uint64_t fixed = 0u;
    uint64_t bad = 0u;
    uint64_t dropped = 0u;
    struct timespec t0;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_tune(ctx, 0, 473142000ull), XIT_OK);
    XIT_CHECK_INT(xit_stream_start(ctx, 6u, TS_PACKET), XIT_OK);
    (void)clock_gettime(CLOCK_MONOTONIC, &t0);
    while (got < 64u * 1024u && reads < 200000 && elapsed_ms(&t0) < 30000) {
        n = xit_stream_read(ctx, g_buf + got, READ_CAP - got, 100u);
        reads++;
        if (n <= 0) {
            continue;
        }
        got += (size_t)n;
    }
    XIT_CHECK(got >= 64u * 1024u);
    XIT_CHECK(got > 0u && g_buf[0] == TS_SYNC_STD);
    XIT_CHECK(all_std_sync(g_buf, got));
    XIT_CHECK(has_valid_pat(g_buf, got));
    /* The fixture's forced 0x17 is a payload byte once the image repeats, so a
     * raw 0x17 can legitimately appear inside a packet; the property under test
     * is the grid: every 188-byte block starts with the standard sync. */

    XIT_CHECK_INT(xit_stream_stats(ctx, &buffers, &bytes, &fixed, &bad, &dropped),
                  XIT_FFI_OK);
    XIT_CHECK(fixed > 0u);
    XIT_CHECK_INT(bad, 0);
    XIT_CHECK_INT(xit_stream_stop(ctx), XIT_FFI_OK);
    xit_close(ctx);
}

/* [TRANSFORM-DEBUG3] Control: an aligned fixture is unchanged, so the probe
 * path did not alter the historical (phase 0) shape. */
TEST_CASE(aligned_stream_is_unchanged)
{
    char err[256];
    xit_ctx *ctx = xit_open("fake", "psimux=1,bps=8000000,buffers=0", err,
                            sizeof(err));
    size_t got = 0u;
    int32_t n;
    int reads = 0;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_tune(ctx, 0, 473142000ull), XIT_OK);
    XIT_CHECK_INT(xit_stream_start(ctx, 4u, 16384u), XIT_OK);
    while (got < 32u * 1024u && reads < 40) {
        n = xit_stream_read(ctx, g_buf + got, READ_CAP - got, 500u);
        reads++;
        if (n > 0) {
            got += (size_t)n;
        }
    }
    XIT_CHECK(got >= 32u * 1024u);
    XIT_CHECK(got > 0u && g_buf[0] == TS_SYNC_STD);
    XIT_CHECK(all_std_sync(g_buf, got));
    XIT_CHECK(has_valid_pat(g_buf, got));
    XIT_CHECK_INT(xit_stream_stop(ctx), XIT_FFI_OK);
    xit_close(ctx);
}

TEST_MAIN_BEGIN()
    RUN(raw_mid_packet_stream_is_repaired_in_the_ring);
    RUN(raw_coincidental_sync_first_byte_is_repaired);
    RUN(aligned_stream_is_unchanged);
TEST_MAIN_END()
