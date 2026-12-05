/* test_ffi.c - whole C ABI chain through the fake backend (PLAN-STEP2.md S3).
 *
 * The ABI cases include only the public ABI header plus the core constants they
 * need; they never reach into struct xit_ctx or the FFI's private fake backend,
 * so they cannot pass by reading implementation details. One extra case drives
 * the internal packet ring directly because the "one counter increment per
 * dropped packet" rule is a property of the ring itself (see the include note
 * below); the ABI-observable drop-oldest behaviour is still proven end-to-end.
 *
 * Geometry expectations are exact, not ranges, because the fake backend's
 * synthetic stream is deterministic (xit_fake.h: continuous 188-byte grid, only
 * byte 0 is the 0x17 marker; the core repairs it to 0x47):
 *   8 x 16,544 = 132,352 bytes = 704 complete packets, no carry;
 *   4 x 16,384 =  65,536 bytes in, 348 complete packets = 65,424 bytes out
 *                 (112-byte tail held in the core carry and discarded on stop).
 *
 * The overflow case forces a 3,760-byte ring (20 packets) through 1,654,400
 * bytes offered (8,800 packets) and asserts drop-oldest accounting exactly:
 * nothing stops, the last 20 packets survive, and every other packet is counted
 * as dropped.
 */
#define _POSIX_C_SOURCE 200809L

#include "test.h"

#include <stdlib.h>
#include <time.h>

#include "xit_ffi.h"

/* Error constants only (XIT_OK, XIT_ERR_*). The core card/stream headers
 * must NOT be included here: they declare the four D6-colliding names with
 * core signatures, which conflict with the ABI declarations above. */
#include "xit/xit_config.h"

/* Constants whose home headers cannot be included in this TU for the same
 * reason; the values mirror those headers exactly (xit/xit_stream.h:
 * XIT_TS_PACKET_SIZE, XIT_TS_SYNC_STD; xit/xit_card.h: XIT_CARD_MAX_READ). */
#define XIT_TS_PACKET_SIZE 188u
#define XIT_TS_SYNC_STD 0x47u
#define XIT_CARD_MAX_READ 57u

/* One section below drives the internal ring directly: the "one counter
 * increment per dropped packet" rule is a property of the ring itself and is
 * cheaper to prove deterministically there than through a raced stream. The
 * ABI-observable drop-oldest behaviour is still proven end-to-end afterwards. */
#include "xit_ffi_ring.h"

#define FFI_MAX_READ 5000u

struct stats_snapshot {
    uint64_t buffers;
    uint64_t bytes;
    uint64_t fixed;
    uint64_t bad;
    uint64_t dropped;
};

static uint8_t g_ts[200000u];

static void sleep_ms(unsigned ms)
{
    struct timespec req;
    struct timespec rem;

    req.tv_sec = (time_t)(ms / 1000u);
    req.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&req, &rem) != 0) {
        req = rem;
    }
}

static xit_ctx *open_ctx(const char *backend, const char *path)
{
    char err[256];
    xit_ctx *ctx;

    err[0] = '\0';
    ctx = xit_open(backend, path, err, sizeof(err));
    if (ctx == NULL) {
        (void)fprintf(stderr, "  open(%s, %s) failed: %s\n",
                      (backend != NULL) ? backend : "(null)",
                      (path != NULL) ? path : "(null)", err);
    }
    return ctx;
}

static int stats_of(xit_ctx *ctx, struct stats_snapshot *stats)
{
    return xit_stream_stats(ctx, &stats->buffers, &stats->bytes, &stats->fixed,
                            &stats->bad, &stats->dropped);
}

static size_t drain_stream(xit_ctx *ctx, uint8_t *buf, size_t cap, int *last)
{
    size_t total = 0u;

    *last = 0;
    while (total < cap) {
        int32_t n = xit_stream_read(ctx, &buf[total], cap - total, FFI_MAX_READ);

        if (n > 0) {
            total += (size_t)n;
            continue;
        }
        *last = (int)n;
        break;
    }
    return total;
}

static int ts_all_sync(const uint8_t *buf, size_t len)
{
    size_t i;

    if (len == 0u || (len % (size_t)XIT_TS_PACKET_SIZE) != 0u) {
        return 0;
    }
    for (i = 0u; i < len; i += (size_t)XIT_TS_PACKET_SIZE) {
        if (buf[i] != XIT_TS_SYNC_STD) {
            return 0;
        }
    }
    return 1;
}

TEST_CASE(open_close_and_argument_checks)
{
    char err[256];
    xit_ctx *ctx;

    xit_close(NULL); /* idempotent on NULL */

    err[0] = '\0';
    ctx = xit_open("fake", "buffers=1,size=188,bps=0", err, sizeof(err));
    XIT_CHECK(ctx != NULL);
    XIT_CHECK_STR(err, "");
    xit_close(ctx);

    err[0] = '\0';
    XIT_CHECK(xit_open("no-such-backend", NULL, err, sizeof(err)) == NULL);
    XIT_CHECK(err[0] != '\0');

    err[0] = '\0';
    XIT_CHECK(xit_open("fake", "bogus=1", err, sizeof(err)) == NULL);
    XIT_CHECK(err[0] != '\0');

    XIT_CHECK_INT(xit_init(NULL, 1), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_stream_stats(NULL, NULL, NULL, NULL, NULL, NULL),
                  XIT_ERR_ARG);
    XIT_CHECK(xit_last_error(NULL) != NULL);
}

TEST_CASE(init_tune_lock_chain)
{
    xit_ctx *ctx = open_ctx("fake", "buffers=4,size=16384,bps=0");
    uint8_t lock_byte = 0u;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    /* Both replay modes are part of the ABI: exact captured sequence bytes and
     * the re-framed variant. Neither may invent a command. */
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_OK);
    XIT_CHECK_INT(xit_init(ctx, 0), XIT_OK);
    XIT_CHECK_INT(xit_tune(ctx, 0, 473142000ull), XIT_OK);
    XIT_CHECK_INT(xit_tune(ctx, 1, 11996000000ull), XIT_OK);
    XIT_CHECK_INT(xit_lock(ctx, &lock_byte), XIT_OK);
    XIT_CHECK_INT(lock_byte, 0x03);
    XIT_CHECK_INT(xit_lock(ctx, NULL), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_tune(ctx, 7, 473142000ull), XIT_ERR_ARG);
    xit_close(ctx);
}

/* [CCP-24] BENCH-X390-20261107's sequence through the frozen ABI: terr -> sat ->
 * terr must all complete inside one device session, and a re-init must put the
 * context back to a fresh session (the tune history, including the new
 * once-per-session conversation bit, is cleared there). The fake backend runs
 * XIT_TUNE_CONV_OFF for every band, so this covers the job/history plumbing end
 * to end; the LIVE selection and its 0x33/0x34 frame census live in
 * tests/test_tune.c, where the emitted frames are visible.
 *
 * The two runs use separate contexts: the fake's recorder is a fixed 2048-frame
 * diagnostic buffer, and doing both the three-tune sequence and a re-init in one
 * context lands one frame below that cap (the second session-open replay adds
 * another 167+233). Each context below stays comfortably inside it. */
TEST_CASE(tune_history_terr_sat_terr_and_init_reset)
{
    xit_ctx *ctx = open_ctx("fake", "buffers=1,size=188,bps=0");

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_OK);
    XIT_CHECK_INT(xit_tune(ctx, 0, 473142000ull), XIT_OK);
    XIT_CHECK_INT(xit_tune(ctx, 1, 11996000000ull), XIT_OK);
    XIT_CHECK_INT(xit_tune(ctx, 0, 473142000ull), XIT_OK);
    xit_close(ctx);

    ctx = open_ctx("fake", "buffers=1,size=188,bps=0");
    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_OK);
    XIT_CHECK_INT(xit_tune(ctx, 0, 473142000ull), XIT_OK);
    /* A re-init ends the session: the next tune is a fresh cold one again. */
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_OK);
    XIT_CHECK_INT(xit_tune(ctx, 0, 473142000ull), XIT_OK);
    xit_close(ctx);
}

/* [CCP-25] T-HIST-5 at the frozen ABI: satellite cold, satellite warm, then
 * xit_init (the FFI's tune_history_reset) and cold again. The frame counts are
 * pinned in tests/test_tune.c; here the whole C ABI chain must keep completing,
 * including the warm decision below the 12-symbol surface. */
TEST_CASE(satellite_tune_history_and_init_reset)
{
    xit_ctx *ctx = open_ctx("fake", "buffers=1,size=188,bps=0");

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_OK);
    XIT_CHECK_INT(xit_tune(ctx, 1, 11996000000ull), XIT_OK); /* cold */
    XIT_CHECK_INT(xit_tune(ctx, 1, 12291000000ull), XIT_OK); /* warm */
    /* A re-init clears the tune history: the next satellite tune is cold. */
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_OK);
    XIT_CHECK_INT(xit_tune(ctx, 1, 12291000000ull), XIT_OK); /* cold */
    xit_close(ctx);
}

TEST_CASE(stream_aligned_geometry_no_carry)
{
    xit_ctx *ctx = open_ctx("fake", "buffers=8,size=16544,bps=0");
    struct stats_snapshot stats;
    size_t total;
    int last = 0;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_stream_start(ctx, 4u, 16544u), XIT_OK);
    XIT_CHECK_INT(xit_stream_start(ctx, 4u, 16544u), XIT_ERR_BUSY);

    total = drain_stream(ctx, g_ts, sizeof(g_ts), &last);
    XIT_CHECK_INT(total, 132352);
    XIT_CHECK_INT(last, XIT_ERR_CANCELLED);
    XIT_CHECK(ts_all_sync(g_ts, total));

    XIT_CHECK_INT(stats_of(ctx, &stats), XIT_OK);
    XIT_CHECK_INT(stats.buffers, 8);
    XIT_CHECK_INT(stats.bytes, 132352);
    XIT_CHECK_INT(stats.fixed, 704);
    XIT_CHECK_INT(stats.bad, 0);
    XIT_CHECK_INT(stats.dropped, 0);

    /* Idempotent stop after the fake ran out, and every later read is
     * CANCELLED (a normal control path, not an error). */
    XIT_CHECK_INT(xit_stream_stop(ctx), XIT_OK);
    XIT_CHECK_INT(xit_stream_read(ctx, g_ts, 188u, 100u), XIT_ERR_CANCELLED);
    xit_close(ctx);
}

TEST_CASE(stream_misaligned_geometry_carry)
{
    xit_ctx *ctx = open_ctx("fake", "buffers=4,size=16384,bps=0");
    struct stats_snapshot stats;
    size_t total;
    int last = 0;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_stream_start(ctx, 4u, 16384u), XIT_OK);
    total = drain_stream(ctx, g_ts, sizeof(g_ts), &last);
    /* 4 x 16,384 = 65,536 bytes in; 348 whole packets = 65,424 bytes out; the
     * 112-byte tail is never forwarded (the core's carry, discarded by stop). */
    XIT_CHECK_INT(total, 65424);
    XIT_CHECK_INT(last, XIT_ERR_CANCELLED);
    XIT_CHECK(ts_all_sync(g_ts, total));
    XIT_CHECK_INT(stats_of(ctx, &stats), XIT_OK);
    XIT_CHECK_INT(stats.buffers, 4);
    XIT_CHECK_INT(stats.bytes, 65424);
    XIT_CHECK_INT(stats.fixed, 348);
    XIT_CHECK_INT(stats.bad, 0);
    XIT_CHECK_INT(stats.dropped, 0);
    xit_close(ctx);
}

TEST_CASE(read_argument_semantics)
{
    xit_ctx *ctx = open_ctx("fake", "buffers=1,size=188,bps=0");

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_stream_read(ctx, g_ts, 188u, 10u), XIT_ERR_BUSY);
    XIT_CHECK_INT(xit_stream_read(ctx, g_ts, 0u, 10u), 0);
    XIT_CHECK_INT(xit_stream_read(ctx, g_ts, 100u, 10u), XIT_ERR_SPACE);
    XIT_CHECK_INT(xit_stream_read(ctx, NULL, 188u, 10u), XIT_ERR_ARG);
    xit_close(ctx);
}

TEST_CASE(card_channel_is_opaque)
{
    xit_ctx *ctx = open_ctx("fake", NULL);
    uint8_t card[64];
    uint8_t write_buf[5] = {0x01u, 0x02u, 0x03u, 0x04u, 0x05u};
    size_t n;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    (void)memset(card, 0xEE, sizeof(card));
    n = 13u;
    XIT_CHECK_INT(xit_card_read(ctx, card, 13u, &n), XIT_OK);
    XIT_CHECK_INT(n, 13);
    /* Length/opacity only: the fake echoes the requested length with a
     * deterministic payload. NO APDU/T=1 field is asserted, ever. */
    XIT_CHECK_INT(card[0], 0xA0);
    XIT_CHECK_INT(card[12], 0xAC);

    n = 13u;
    XIT_CHECK_INT(xit_card_read(ctx, card, 5u, &n), XIT_ERR_SPACE);
    XIT_CHECK_INT(n, 13); /* the needed length is reported */

    n = 0u;
    XIT_CHECK_INT(xit_card_read(ctx, card, sizeof(card), &n), XIT_ERR_RANGE);
    n = (size_t)XIT_CARD_MAX_READ + 1u;
    XIT_CHECK_INT(xit_card_read(ctx, card, sizeof(card), &n), XIT_ERR_RANGE);

    XIT_CHECK_INT(xit_card_write(ctx, write_buf, sizeof(write_buf)), XIT_OK);
    XIT_CHECK_INT(xit_card_write(ctx, write_buf, 0u), XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_card_write(ctx, NULL, 1u), XIT_ERR_ARG);
    xit_close(ctx);
}

TEST_CASE(stream_stats_zero_before_start)
{
    xit_ctx *ctx = open_ctx("fake", "buffers=1,size=188,bps=0");
    struct stats_snapshot stats;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    (void)memset(&stats, 0xFF, sizeof(stats));
    XIT_CHECK_INT(stats_of(ctx, &stats), XIT_OK);
    XIT_CHECK_INT(stats.buffers, 0);
    XIT_CHECK_INT(stats.bytes, 0);
    XIT_CHECK_INT(stats.fixed, 0);
    XIT_CHECK_INT(stats.bad, 0);
    XIT_CHECK_INT(stats.dropped, 0);
    xit_close(ctx);
}

TEST_CASE(ring_counter_increments_once_per_dropped_packet)
{
    struct xit_ffi_ring ring;
    uint8_t data[40u * 188u];
    uint8_t out[188u];
    uint64_t produced_bytes = 0u;
    uint64_t produced_packets = 0u;
    uint64_t consumed_bytes = 0u;
    uint64_t consumed_packets = 0u;
    uint64_t dropped_bytes = 0u;
    uint64_t dropped_packets = 0u;
    const size_t capacity = 20u * 188u;
    size_t copied = 0u;
    size_t i;

    for (i = 0u; i < 40u; i++) {
        (void)memset(&data[i * 188u], (int)(0x10u + (unsigned)i), 188u);
    }
    XIT_CHECK_INT(xit_ffi_ring_init(&ring, capacity), 1);
    xit_ffi_ring_start(&ring);

    XIT_CHECK_INT(xit_ffi_ring_write(&ring, data, capacity), capacity);
    xit_ffi_ring_stats(&ring, &produced_bytes, &produced_packets,
                       &consumed_bytes, &consumed_packets, &dropped_bytes,
                       &dropped_packets);
    XIT_CHECK_INT(produced_packets, 20);
    XIT_CHECK_INT(produced_bytes, 20u * 188u);
    XIT_CHECK_INT(consumed_packets, 0);
    XIT_CHECK_INT(dropped_packets, 0);
    XIT_CHECK_INT(dropped_bytes, 0);

    /* Five one-packet writes into a full ring must increment the dropped
     * counter by exactly one packet (188 bytes) each time. */
    for (i = 0u; i < 5u; i++) {
        XIT_CHECK_INT(
            xit_ffi_ring_write(&ring, &data[(20u + i) * 188u], 188u), 188u);
        xit_ffi_ring_stats(&ring, &produced_bytes, &produced_packets,
                           &consumed_bytes, &consumed_packets, &dropped_bytes,
                           &dropped_packets);
        XIT_CHECK_INT(produced_packets, 21u + i);
        XIT_CHECK_INT(dropped_packets, 1u + i);
        XIT_CHECK_INT(dropped_bytes, (1u + i) * 188u);
        XIT_CHECK_INT(produced_bytes, produced_packets * 188u);
        XIT_CHECK_INT(dropped_bytes, dropped_packets * 188u);
    }

    /* Drop-oldest really is oldest: five packets went, so the first readable
     * packet is number 5 (marker 0x15). */
    XIT_CHECK_INT(xit_ffi_ring_read(&ring, out, sizeof(out), 0u, &copied),
                  XIT_FFI_RING_DATA);
    XIT_CHECK_INT(copied, 188u);
    XIT_CHECK_INT(out[0], 0x15);
    for (i = 0u; i < 19u; i++) {
        XIT_CHECK_INT(xit_ffi_ring_read(&ring, out, sizeof(out), 0u, &copied),
                      XIT_FFI_RING_DATA);
        XIT_CHECK_INT(copied, 188u);
    }
    XIT_CHECK_INT(ring.used, 0);

    /* A write larger than the whole ring keeps the newest capacity bytes and
     * counts the skipped packets one by one. */
    XIT_CHECK_INT(xit_ffi_ring_write(&ring, data, 25u * 188u), capacity);
    xit_ffi_ring_stats(&ring, &produced_bytes, &produced_packets,
                       &consumed_bytes, &consumed_packets, &dropped_bytes,
                       &dropped_packets);
    XIT_CHECK_INT(produced_packets, 50);
    XIT_CHECK_INT(dropped_packets, 10);
    XIT_CHECK_INT(consumed_packets, 20);
    XIT_CHECK_INT(consumed_bytes, 20u * 188u);
    XIT_CHECK_INT(produced_bytes, produced_packets * 188u);
    XIT_CHECK_INT(dropped_bytes, dropped_packets * 188u);
    XIT_CHECK_INT(ring.used, capacity);
    /* Nothing disappeared without an account: produced == read + queued + dropped. */
    XIT_CHECK_INT(produced_packets,
                  consumed_packets + (uint64_t)(ring.used / 188u) +
                      dropped_packets);

    xit_ffi_ring_stop(&ring);
    xit_ffi_ring_fini(&ring);
}

TEST_CASE(ring_overflow_drops_oldest_and_keeps_running)
{
    xit_ctx *ctx;
    struct stats_snapshot stats;
    size_t total;
    int last = 0;
    unsigned polls;

    /* 3,760 = 20 x 188. Set before open; the FFI reads it once per context. */
    XIT_CHECK_INT(setenv("XIT_FFI_RING_BYTES", "3760", 1), 0);
    ctx = open_ctx("fake", "buffers=100,size=16544,bps=0");
    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        (void)unsetenv("XIT_FFI_RING_BYTES");
        return;
    }
    XIT_CHECK_INT(xit_stream_start(ctx, 4u, 16544u), XIT_OK);

    /* Wait until all 100 buffers have passed through the core, without reading.
     * xit_stream_stats is safe while the owner thread is pumping. */
    (void)memset(&stats, 0, sizeof(stats));
    for (polls = 0u; polls < 5000u; polls++) {
        XIT_CHECK_INT(stats_of(ctx, &stats), XIT_OK);
        if (stats.buffers >= 100u) {
            break;
        }
        sleep_ms(1u);
    }
    XIT_CHECK_INT(stats.buffers, 100);

    total = drain_stream(ctx, g_ts, sizeof(g_ts), &last);
    /* Exactly the newest 20 packets survived; nothing stopped the stream. */
    XIT_CHECK_INT(total, 3760);
    XIT_CHECK_INT(last, XIT_ERR_CANCELLED);
    XIT_CHECK(ts_all_sync(g_ts, total));

    XIT_CHECK_INT(stats_of(ctx, &stats), XIT_OK);
    XIT_CHECK_INT(stats.buffers, 100);
    XIT_CHECK_INT(stats.bytes, 100u * 16544u);
    XIT_CHECK_INT(stats.fixed, 8800);
    XIT_CHECK_INT(stats.bad, 0);
    XIT_CHECK_INT(stats.dropped, (100u * 16544u) - 3760u);
    /* One 188-byte packet per drop, and the byte/packet invariant holds. */
    XIT_CHECK_INT(stats.dropped % 188u, 0);
    XIT_CHECK_INT(stats.bytes % 188u, 0);
    XIT_CHECK_INT(stats.bytes - (uint64_t)total, stats.dropped);

    XIT_CHECK_INT(xit_stream_stop(ctx), XIT_OK);
    xit_close(ctx);
    XIT_CHECK_INT(unsetenv("XIT_FFI_RING_BYTES"), 0);
}

TEST_CASE(last_error_reports_the_status)
{
    xit_ctx *ctx = open_ctx("fake", NULL);
    const char *text;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_tune(ctx, 0, 0u), XIT_ERR_RANGE);
    text = xit_last_error(ctx);
    XIT_CHECK(text != NULL);
    XIT_CHECK(text != NULL && strstr(text, "range") != NULL);

    XIT_CHECK_INT(xit_tune(ctx, 0, 473142000ull), XIT_OK);
    XIT_CHECK(xit_last_error(ctx) != NULL);
    xit_close(ctx);
}

/* [FIX2D] A stop whose backend cannot confirm the cancellation must be bounded,
 * retried, and must never orphan the stream: the ring is stopped at once, the
 * owner keeps driving the backend until the transfers are freed, and a later
 * start is accepted instead of answering XIT_ERR_BUSY. The fake's `stopfail=1`
 * fixture makes exactly one stop answer XIT_ERR_TIMEOUT (the same status a real
 * reap returns when it cannot quiesce). */
TEST_CASE(stream_stop_retries_a_failed_stop)
{
    /* 250 refusals x the FFI's 5 ms retry pause is longer than the 900 ms stop
     * budget, so the first stop spends its budget and reports XIT_ERR_TIMEOUT;
     * the owner's draining loop then finishes the job. */
    xit_ctx *ctx = open_ctx("fake", "buffers=0,size=16544,bps=0,stopfail=250");
    struct stats_snapshot stats;
    struct timespec t0;
    struct timespec t1;
    long first_stop_ms;
    int rc = XIT_OK;
    int last = 0;
    int i;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_stream_start(ctx, 4u, 16544u), XIT_OK);
    for (i = 0; i < 4; i++) {
        int32_t n = xit_stream_read(ctx, g_ts, sizeof(g_ts), 100u);

        XIT_CHECK(n > 0);
    }

    (void)clock_gettime(CLOCK_MONOTONIC, &t0);
    XIT_CHECK_INT(xit_stream_stop(ctx), XIT_ERR_TIMEOUT);
    (void)clock_gettime(CLOCK_MONOTONIC, &t1);
    first_stop_ms = (long)((t1.tv_sec - t0.tv_sec) * 1000 +
                           (t1.tv_nsec - t0.tv_nsec) / 1000000);
    /* The whole stop budget is 900 ms; the old single 2 s slice must not come
     * back. */
    XIT_CHECK(first_stop_ms < 1500);

    /* The ring is stopped before the backend quiesces, so readers do not hang:
     * drain what is queued, then the answer is CANCELLED. */
    for (i = 0; i < 200 && last != XIT_ERR_CANCELLED; i++) {
        int32_t n = xit_stream_read(ctx, g_ts, 188u, 10u);

        if (n > 0) {
            continue;
        }
        last = (int)n;
    }
    XIT_CHECK_INT(last, XIT_ERR_CANCELLED);

    /* The counters stay readable and describe the run that just ended. */
    XIT_CHECK_INT(stats_of(ctx, &stats), XIT_OK);
    XIT_CHECK(stats.buffers >= 4u);
    XIT_CHECK(stats.bytes >= 4u * 16544u);

    /* No orphan, and no second stop call needed: the owner loop keeps pumping
     * and retries the stop by itself, so `draining` clears without the caller's
     * help. While it drains a new start answers BUSY (the old transfers still
     * own the endpoint); once the retry frees them the start is accepted. */
    last = XIT_OK;
    for (i = 0; i < 300; i++) {
        rc = xit_stream_start(ctx, 4u, 16544u);
        if (rc == XIT_OK) {
            break;
        }
        last = rc;
        sleep_ms(10u);
    }
    XIT_CHECK_INT(rc, XIT_OK);
    /* Every refusal on the way was the draining stream's BUSY, never a stale
     * "the device is not initialised" or a real argument error. */
    XIT_CHECK(last == XIT_OK || last == XIT_ERR_BUSY);
    XIT_CHECK_INT(xit_stream_stop(ctx), XIT_OK);
    xit_close(ctx);
}

TEST_CASE(close_while_streaming_is_clean)
{
    xit_ctx *ctx = open_ctx("fake", "buffers=0,size=16544,bps=3700000");

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_stream_start(ctx, 4u, 16544u), XIT_OK);
    XIT_CHECK_INT(xit_stream_start(ctx, 4u, 16544u), XIT_ERR_BUSY);
    sleep_ms(20u);
    xit_close(ctx); /* stops, joins the owner thread, frees; no crash */
}

TEST_MAIN_BEGIN()
    RUN(open_close_and_argument_checks);
    RUN(init_tune_lock_chain);
    RUN(tune_history_terr_sat_terr_and_init_reset);
    RUN(satellite_tune_history_and_init_reset);
    RUN(stream_aligned_geometry_no_carry);
    RUN(stream_misaligned_geometry_carry);
    RUN(read_argument_semantics);
    RUN(card_channel_is_opaque);
    RUN(stream_stats_zero_before_start);
    RUN(ring_counter_increments_once_per_dropped_packet);
    RUN(ring_overflow_drops_oldest_and_keeps_running);
    RUN(last_error_reports_the_status);
    RUN(stream_stop_retries_a_failed_stop);
    RUN(close_while_streaming_is_clean);
TEST_MAIN_END()
