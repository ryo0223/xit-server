/* test_stream.c - 0x17 -> 0x47 repair, the 188-byte carry and stream lifecycle.
 *
 * Synthetic buffers only: no capture file, no hardware. The sizes are the ones
 * the capture shows (153,408 = 816 x 188) and the snaplen prefix (65,508 = 348 x
 * 188 + 84), REVIEW-ARCH sections 5.5 and 7.1.
 */
#include "test.h"

#include <stdlib.h>

#include "xit/xit_config.h"
#include "xit/xit_stream.h"
#include "xit_fake.h"

#define BIG  XIT_STREAM_NOMINAL_URB
#define PREFIX 65508u

static uint8_t g_big[BIG];
static uint8_t g_copy[BIG];
static uint8_t g_stream_buf[4000];

static void fill_pattern(uint8_t *buf, size_t len, uint8_t marker)
{
    size_t i;

    for (i = 0; i < len; i++) {
        buf[i] = (uint8_t)((i * 7u + 3u) & 0xFFu);
    }
    for (i = 0; i < len / XIT_TS_PACKET_SIZE; i++) {
        buf[i * XIT_TS_PACKET_SIZE] = marker;
    }
}

TEST_CASE(fixup_full_nominal_buffer)
{
    size_t fixes;
    size_t bad = 0;
    size_t i;

    fill_pattern(g_big, BIG, XIT_TS_SYNC_WIRE);
    memcpy(g_copy, g_big, BIG);

    fixes = xit_ts_fixup(g_big, BIG, &bad);
    XIT_CHECK_INT(fixes, 816);
    XIT_CHECK_INT(bad, 0);
    XIT_CHECK(xit_ts_all_sync(g_big, BIG, XIT_TS_SYNC_STD));

    /* Nothing except the 816 first bytes may have changed. */
    for (i = 0; i < BIG; i++) {
        if ((i % XIT_TS_PACKET_SIZE) == 0) {
            XIT_CHECK_INT(g_big[i], XIT_TS_SYNC_STD);
            XIT_CHECK_INT(g_copy[i], XIT_TS_SYNC_WIRE);
        } else if (g_big[i] != g_copy[i]) {
            XIT_CHECK(0);
        }
    }

    /* Idempotent: a second pass changes nothing. */
    XIT_CHECK_INT(xit_ts_fixup(g_big, BIG, &bad), 0);
}

TEST_CASE(fixup_misaligned_buffer_changes_nothing)
{
    size_t fixes;
    size_t i;

    /* Markers one byte off the 188-byte grid: a misaligned buffer must not be
     * "repaired" by hunting for a sync offset. */
    for (i = 0; i < BIG; i++) {
        g_big[i] = (uint8_t)(i & 0xFFu);
    }
    for (i = 0; i + 1 < BIG; i += XIT_TS_PACKET_SIZE) {
        g_big[i + 1] = XIT_TS_SYNC_WIRE;
    }
    memcpy(g_copy, g_big, BIG);

    fixes = xit_ts_fixup(g_big, BIG - 1, NULL);
    XIT_CHECK_INT(fixes, 0);
    XIT_CHECK_MEM(g_big, g_copy, BIG - 1);
}

TEST_CASE(fixup_captured_prefix_with_short_tail)
{
    size_t fixes;
    size_t bad = 0;

    /* 65,508 = 348 complete packets + 84 trailing bytes (snaplen prefix). */
    XIT_CHECK_INT(PREFIX % XIT_TS_PACKET_SIZE, 84);
    fill_pattern(g_big, PREFIX, XIT_TS_SYNC_WIRE);
    memcpy(g_copy, g_big, PREFIX);

    fixes = xit_ts_fixup(g_big, PREFIX, &bad);
    XIT_CHECK_INT(fixes, 348);
    XIT_CHECK_INT(bad, 0);
    XIT_CHECK(xit_ts_all_sync(g_big, PREFIX, XIT_TS_SYNC_STD));
    /* The 84-byte tail is untouched. */
    XIT_CHECK_MEM(&g_big[348u * XIT_TS_PACKET_SIZE],
                  &g_copy[348u * XIT_TS_PACKET_SIZE], 84);
    /* Idempotent. */
    XIT_CHECK_INT(xit_ts_fixup(g_big, PREFIX, &bad), 0);
}

TEST_CASE(bad_marker_accounting)
{
    uint8_t frame[2u * XIT_TS_PACKET_SIZE];
    size_t bad = 0;

    memset(frame, 0x55, sizeof(frame));
    frame[0] = 0x00;                          /* neither 0x17 nor 0x47 */
    frame[XIT_TS_PACKET_SIZE] = 0x47;         /* already standard      */
    XIT_CHECK_INT(xit_ts_fixup(frame, sizeof(frame), &bad), 0);
    XIT_CHECK_INT(bad, 1);
}

TEST_CASE(all_sync_semantics)
{
    uint8_t frame[2u * XIT_TS_PACKET_SIZE + 1u];

    memset(frame, 0x00, sizeof(frame));
    XIT_CHECK(!xit_ts_all_sync(NULL, sizeof(frame), XIT_TS_SYNC_STD));
    XIT_CHECK(!xit_ts_all_sync(frame, 187, XIT_TS_SYNC_STD)); /* no full packet */
    frame[0] = XIT_TS_SYNC_STD;
    XIT_CHECK(xit_ts_all_sync(frame, XIT_TS_PACKET_SIZE, XIT_TS_SYNC_STD));
    XIT_CHECK(!xit_ts_all_sync(frame, 2u * XIT_TS_PACKET_SIZE, XIT_TS_SYNC_STD));
    frame[XIT_TS_PACKET_SIZE] = XIT_TS_SYNC_STD;
    XIT_CHECK(xit_ts_all_sync(frame, 2u * XIT_TS_PACKET_SIZE, XIT_TS_SYNC_STD));
    /* A trailing fragment is ignored. */
    XIT_CHECK(xit_ts_all_sync(frame, 2u * XIT_TS_PACKET_SIZE + 1u,
                              XIT_TS_SYNC_STD));
}

TEST_CASE(fixup_null_is_safe)
{
    size_t bad = 7;

    XIT_CHECK_INT(xit_ts_fixup(NULL, 100, &bad), 0);
    XIT_CHECK_INT(bad, 0);
}

struct sink_stats {
    size_t calls;
    size_t bytes;
    size_t bad;
    uint32_t flags;
};

static int counting_sink(void *ctx, uint8_t *data, size_t len, uint32_t flags)
{
    struct sink_stats *stats = (struct sink_stats *)ctx;

    stats->calls++;
    stats->bytes += len;
    stats->flags |= flags;
    if (!xit_ts_all_sync(data, len, XIT_TS_SYNC_STD)) {
        stats->bad++;
    }
    return XIT_SINK_OK;
}

/* --- scripted stream transport for lifecycle faults ------------------------ */

#define SCRIPTED_STOP_SCRIPT 4u

/* A transport that can be told to fail its start and to return a scripted
 * sequence from stop, recording every call. `watch` lets a stop callback check
 * whether the core still considers the stream started at that moment. */
struct scripted_transport {
    struct xit_stream_transport io;
    struct xit_stream *watch;
    xit_ts_sink_fn sink;
    void *sink_ctx;
    struct xit_stream_config cfg;
    uint32_t start_calls;
    uint32_t stop_calls;
    uint32_t stop_saw_started;
    uint32_t last_stop_timeout;
    int start_rc;
    int stop_rc[SCRIPTED_STOP_SCRIPT];
    size_t stop_script_len;
    size_t stop_script_pos;
    uint8_t started;
};

static int scripted_start(void *ctx, xit_ts_sink_fn sink, void *sink_ctx,
                          const struct xit_stream_config *cfg)
{
    struct scripted_transport *t = (struct scripted_transport *)ctx;

    t->start_calls++;
    t->started = 0u;
    /* Keep the sink even on failure: a real backend that has already submitted
     * transfers still holds it, which is exactly what the core must defend. */
    t->sink = sink;
    t->sink_ctx = sink_ctx;
    if (t->start_rc != XIT_OK) {
        return t->start_rc;
    }
    if (cfg != NULL) {
        t->cfg = *cfg;
    }
    t->started = 1u;
    return XIT_OK;
}

static int scripted_stop(void *ctx, uint32_t timeout_ms)
{
    struct scripted_transport *t = (struct scripted_transport *)ctx;
    int rc = XIT_OK;

    t->stop_calls++;
    t->last_stop_timeout = timeout_ms;
    if (t->watch != NULL && t->watch->started != 0u) {
        t->stop_saw_started++;
    }
    if (t->stop_script_pos < t->stop_script_len) {
        rc = t->stop_rc[t->stop_script_pos];
        t->stop_script_pos++;
    }
    if (rc == XIT_OK) {
        t->started = 0u;
    }
    return rc;
}

static void scripted_transport_init(struct scripted_transport *t)
{
    memset(t, 0, sizeof(*t));
    t->start_rc = XIT_OK;
    t->io.ctx = t;
    t->io.start = scripted_start;
    t->io.stop = scripted_stop;
}

/* F1: destroy must keep stopping until the backend quiesces, then clear. */
TEST_CASE(stream_destroy_retries_stop_until_quiesced)
{
    struct scripted_transport t;
    struct xit_stream stream;
    struct xit_stream_config cfg;

    memset(&stream, 0, sizeof(stream));
    scripted_transport_init(&t);
    t.watch = &stream;
    t.stop_rc[0] = XIT_ERR_TIMEOUT;
    t.stop_rc[1] = XIT_ERR_TIMEOUT;
    t.stop_rc[2] = XIT_OK;
    t.stop_script_len = 3u;

    cfg.urb_count = 4u;
    cfg.urb_size = 1880u;
    cfg.stop_timeout_ms = 250u;

    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, &cfg, NULL, NULL),
                  XIT_OK);
    XIT_CHECK_INT(stream.started, 1);
    XIT_CHECK_INT(t.stop_calls, 0);

    xit_stream_destroy(&stream);
    /* Two timeouts then OK: exactly three stop attempts, and every one of them
     * saw a still-started stream, i.e. the memset did not happen between them. */
    XIT_CHECK_INT(t.stop_calls, 3);
    XIT_CHECK_INT(t.stop_saw_started, 3);
    XIT_CHECK_INT(t.last_stop_timeout, 250);
    XIT_CHECK_INT(stream.started, 0);
    XIT_CHECK_INT(stream.buffers, 0);
    XIT_CHECK_INT(stream.bytes, 0);
    XIT_CHECK_INT(stream.carry_len, 0);
    XIT_CHECK(stream.io == NULL);
    XIT_CHECK(stream.user_sink == NULL);
}

TEST_CASE(stream_destroy_defaults_and_not_started)
{
    struct scripted_transport t;
    struct xit_stream stream;
    struct xit_stream_config cfg;

    /* stop_timeout_ms == 0: destroy retries with the documented 1000 ms default. */
    memset(&stream, 0, sizeof(stream));
    scripted_transport_init(&t);
    t.watch = &stream;
    t.stop_rc[0] = XIT_ERR_TIMEOUT;
    t.stop_rc[1] = XIT_OK;
    t.stop_script_len = 2u;
    cfg.urb_count = 4u;
    cfg.urb_size = 1880u;
    cfg.stop_timeout_ms = 0u;
    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, &cfg, NULL, NULL),
                  XIT_OK);
    xit_stream_destroy(&stream);
    XIT_CHECK_INT(t.stop_calls, 2);
    XIT_CHECK_INT(t.last_stop_timeout, 1000);
    XIT_CHECK_INT(stream.started, 0);

    /* Already stopped (or never started): destroy adds no stop call, clears. */
    memset(&stream, 0, sizeof(stream));
    scripted_transport_init(&t);
    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, NULL, NULL, NULL),
                  XIT_OK);
    XIT_CHECK_INT(xit_stream_stop(&stream, 100), XIT_OK);
    XIT_CHECK_INT(t.stop_calls, 1);
    stream.carry_len = 7u; /* sentinel: destroy must clear it */
    xit_stream_destroy(&stream);
    XIT_CHECK_INT(t.stop_calls, 1);
    XIT_CHECK_INT(stream.carry_len, 0);
    XIT_CHECK_INT(stream.started, 0);
}

/* F3: a failed start is unwound once and a late callback is refused. */
TEST_CASE(stream_start_failure_unwinds_and_rejects_late_sink)
{
    struct scripted_transport t;
    struct xit_stream stream;
    struct xit_stream_config cfg;
    struct sink_stats stats;
    uint8_t buf[XIT_TS_PACKET_SIZE];

    memset(&stream, 0, sizeof(stream));
    memset(&stats, 0, sizeof(stats));
    memset(buf, 0x11, sizeof(buf));
    buf[0] = XIT_TS_SYNC_WIRE;
    scripted_transport_init(&t);
    t.start_rc = XIT_ERR_IO;
    t.watch = &stream;

    cfg.urb_count = 4u;
    cfg.urb_size = 16384u;
    cfg.stop_timeout_ms = 500u;

    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, &cfg, counting_sink,
                                   &stats),
                  XIT_ERR_IO);
    XIT_CHECK_INT(t.start_calls, 1);
    /* The implemented unwind: exactly one stop, with the configured timeout. */
    XIT_CHECK_INT(t.stop_calls, 1);
    XIT_CHECK_INT(t.last_stop_timeout, 500);
    XIT_CHECK_INT(stream.started, 0);

    /* A backend callback that survives the failed start is refused before it
     * can touch counters, carry or the user sink - and does not repair. */
    XIT_CHECK_INT(t.sink(t.sink_ctx, buf, sizeof(buf), 0u), XIT_SINK_STOP);
    XIT_CHECK_INT(stats.calls, 0);
    XIT_CHECK_INT(stats.bytes, 0);
    XIT_CHECK_INT(stream.buffers, 0);
    XIT_CHECK_INT(stream.bytes, 0);
    XIT_CHECK_INT(stream.fixed, 0);
    XIT_CHECK_INT(stream.bad_markers, 0);
    XIT_CHECK_INT(stream.carry_len, 0);
    XIT_CHECK_INT(buf[0], XIT_TS_SYNC_WIRE);
}

/* F4: the documented counter semantics, including the discarded carry. */
TEST_CASE(stream_counters_document_carry_semantics)
{
    struct xit_fake_stream transport;
    struct xit_stream stream;
    struct sink_stats stats;

    memset(&stats, 0, sizeof(stats));
    memset(&stream, 0, sizeof(stream));
    xit_fake_stream_init(&transport, g_stream_buf, sizeof(g_stream_buf));

    XIT_CHECK_INT(xit_stream_start(&stream, NULL,
                                   xit_fake_stream_transport(&transport), NULL,
                                   counting_sink, &stats),
                  XIT_OK);
    /* 2 x 1000 bytes = 10 complete packets + a 120-byte carry. */
    XIT_CHECK_INT(xit_fake_stream_pump(&transport, 2, 1000, XIT_TS_SYNC_WIRE), 2);
    XIT_CHECK_INT(stream.bytes, 10u * XIT_TS_PACKET_SIZE);
    XIT_CHECK_INT(stats.bytes, 10u * XIT_TS_PACKET_SIZE);
    XIT_CHECK_INT(stream.buffers, 2);
    XIT_CHECK_INT(stream.fixed, 10);
    XIT_CHECK_INT(stream.bad_markers, 0);
    XIT_CHECK_INT(stream.carry_len, 120);

    XIT_CHECK_INT(xit_stream_stop(&stream, 100), XIT_OK);
    /* A successful stop discards the carry; bytes was never counting it. */
    XIT_CHECK_INT(stream.carry_len, 0);
    XIT_CHECK_INT(stream.bytes % XIT_TS_PACKET_SIZE, 0);
    XIT_CHECK_INT(stream.bytes, 10u * XIT_TS_PACKET_SIZE);
    XIT_CHECK_INT(stream.buffers, 2);
    XIT_CHECK_INT(stream.stops, 1);
}

/* F5: backend flag bits must not reach the user sink. */
TEST_CASE(stream_sink_flags_are_core_owned)
{
    struct scripted_transport t;
    struct xit_stream stream;
    struct xit_stream_config cfg;
    struct sink_stats stats;
    uint8_t first[XIT_TS_PACKET_SIZE];
    uint8_t second[3u * XIT_TS_PACKET_SIZE];
    uint8_t third[XIT_TS_PACKET_SIZE + 12u];

    memset(&stream, 0, sizeof(stream));
    memset(&stats, 0, sizeof(stats));
    memset(first, 0x22, sizeof(first));
    memset(second, 0x33, sizeof(second));
    memset(third, 0x44, sizeof(third));
    first[0] = XIT_TS_SYNC_WIRE;
    /* Probe offsets 0, 188, 376 and 564: a proper aligned grid inside the
     * 752-byte window (the second buffer supplies the last three). */
    second[0] = XIT_TS_SYNC_WIRE;
    second[XIT_TS_PACKET_SIZE] = XIT_TS_SYNC_WIRE;
    second[2u * XIT_TS_PACKET_SIZE] = XIT_TS_SYNC_WIRE;
    third[0] = XIT_TS_SYNC_WIRE;
    scripted_transport_init(&t);

    cfg.urb_count = 4u;
    cfg.urb_size = 16384u;
    cfg.stop_timeout_ms = 100u;

    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, &cfg, counting_sink,
                                   &stats),
                  XIT_OK);
    /* The backend passes garbage flags; the sink must see only core bits.
     * [TRANSFORM-DEBUG5] A lone leading sync is no longer enough to forward:
     * the first 188-byte buffer is held in the probe, and the 3-packet second
     * buffer completes the 752-byte window. That first forwarded buffer carries
     * FIRST (and, being 752 bytes, not SHORT). */
    XIT_CHECK_INT(t.sink(t.sink_ctx, first, sizeof(first), 0xFFFFu), XIT_SINK_OK);
    XIT_CHECK_INT(stats.flags, 0);
    stats.flags = 0u; /* the sink ORs flags; check one transfer at a time */
    XIT_CHECK_INT(t.sink(t.sink_ctx, second, sizeof(second), 0xFFFFu),
                  XIT_SINK_OK);
    XIT_CHECK_INT(stats.flags, XIT_SINK_FLAG_FIRST);
    XIT_CHECK_INT(stream.buffers, 2);
    XIT_CHECK_INT(stream.bytes, 4u * XIT_TS_PACKET_SIZE);
    XIT_CHECK_INT(stream.fixed, 4);
    XIT_CHECK_INT(stream.carry_len, 0);
    /* The next transfer is not FIRST, and its length is not packet-aligned. */
    stats.flags = 0u;
    XIT_CHECK_INT(t.sink(t.sink_ctx, third, sizeof(third), 0xFFFFu),
                  XIT_SINK_OK);
    XIT_CHECK_INT(stats.flags, XIT_SINK_FLAG_SHORT);
    XIT_CHECK_INT(stream.buffers, 3);
    XIT_CHECK_INT(stream.bytes, 5u * XIT_TS_PACKET_SIZE);
    XIT_CHECK_INT(stream.fixed, 5);
    XIT_CHECK_INT(stream.carry_len, 12);
    XIT_CHECK_INT(xit_stream_stop(&stream, 100), XIT_OK);
}

/* [FIX6] The ch24 capture starts 20 bytes into a packet. The first backend
 * buffer must be re-gridded before the 0x17 -> 0x47 repair, or every real sync
 * stays unrepaired and the ring, /stream.ts and the PSI capture all see the
 * wrong grid. The leading fragment is dropped; the four complete packets are
 * forwarded with 0x47 at every start. */
TEST_CASE(stream_resyncs_a_mid_packet_first_buffer)
{
    struct scripted_transport t;
    struct xit_stream stream;
    struct xit_stream_config cfg;
    struct sink_stats stats;
    uint8_t buffer[20u + 4u * XIT_TS_PACKET_SIZE];
    size_t i;

    memset(&stream, 0, sizeof(stream));
    memset(&stats, 0, sizeof(stats));
    for (i = 0u; i < sizeof(buffer); i++) {
        buffer[i] = (uint8_t)((i * 7u + 3u) & 0xFFu);
    }
    for (i = 0u; i < 4u; i++) {
        buffer[20u + i * XIT_TS_PACKET_SIZE] = XIT_TS_SYNC_WIRE;
    }
    scripted_transport_init(&t);

    cfg.urb_count = 4u;
    cfg.urb_size = 16384u;
    cfg.stop_timeout_ms = 100u;

    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, &cfg, counting_sink,
                                   &stats),
                  XIT_OK);
    XIT_CHECK_INT(t.sink(t.sink_ctx, buffer, sizeof(buffer), 0u), XIT_SINK_OK);
    XIT_CHECK_INT(stats.calls, 1);
    XIT_CHECK_INT(stats.bytes, 4u * XIT_TS_PACKET_SIZE);
    XIT_CHECK_INT(stats.bad, 0);
    XIT_CHECK_INT(stream.bytes, 4u * XIT_TS_PACKET_SIZE);
    XIT_CHECK_INT(stream.fixed, 4);
    XIT_CHECK_INT(stream.bad_markers, 0);
    XIT_CHECK_INT(stream.carry_len, 0);
    XIT_CHECK_INT(xit_stream_stop(&stream, 100), XIT_OK);
}

/* [TRANSFORM-DEBUG3] The bench regression: the first backend callback was a
 * short transfer that did not start on a sync byte (a 188-byte USB completion
 * of a stream that began 108 bytes into a packet). FIX6 decided the grid from
 * that one buffer, found none, latched "no grid", and forwarded the raw 0x17
 * device stream for the rest of the run. The grid must now be resolved from a
 * full probe window accumulated across callbacks. */
TEST_CASE(stream_probe_spans_short_first_buffers)
{
    struct scripted_transport t;
    struct xit_stream stream;
    struct xit_stream_config cfg;
    struct sink_stats stats;
    uint8_t chunk[5u * XIT_TS_PACKET_SIZE];
    size_t phase = 108u; /* first sync at 188 - 108 = 80 within the window */
    size_t sent = 0u;
    size_t i;

    memset(&stream, 0, sizeof(stream));
    memset(&stats, 0, sizeof(stats));
    scripted_transport_init(&t);
    cfg.urb_count = 4u;
    cfg.urb_size = 16384u;
    cfg.stop_timeout_ms = 100u;
    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, &cfg, counting_sink,
                                   &stats),
                  XIT_OK);

    /* Six 188-byte completions: 1128 bytes of a continuous 0x17 stream that
     * starts mid-packet, i.e. exactly the shape of a fragmented first USB
     * transfer. */
    while (sent < 6u * XIT_TS_PACKET_SIZE) {
        size_t n = 0u;

        for (i = 0u; i < XIT_TS_PACKET_SIZE; i++) {
            size_t position = phase + sent + i;

            chunk[n++] = (position % XIT_TS_PACKET_SIZE == 0u)
                             ? XIT_TS_SYNC_WIRE
                             : (uint8_t)((position * 7u + 3u) & 0xFFu);
        }
        XIT_CHECK_INT(t.sink(t.sink_ctx, chunk, n, 0u), XIT_SINK_OK);
        sent += n;
    }

    /* Nothing is forwarded before the window is full; then the grid is found
     * and every forwarded packet is repaired. 1128 bytes starting 108 bytes
     * before a boundary hold 5 complete packets. */
    XIT_CHECK_INT(stream.grid_known, 1);
    XIT_CHECK_INT(stream.probe_len, 0);
    XIT_CHECK_INT(stream.fixed, 5);
    XIT_CHECK_INT(stream.bad_markers, 0);
    XIT_CHECK_INT(stream.bytes, 5u * XIT_TS_PACKET_SIZE);
    XIT_CHECK_INT(stats.bad, 0);
    XIT_CHECK(stats.bytes > 0u);
    XIT_CHECK_INT(xit_stream_stop(&stream, 100), XIT_OK);
}

/* [TRANSFORM-DEBUG3] A single short first buffer that is NOT sync-led must not
 * be forwarded on offset 0 while the grid is still unknown. */
TEST_CASE(stream_probe_holds_a_partial_first_buffer)
{
    struct scripted_transport t;
    struct xit_stream stream;
    struct xit_stream_config cfg;
    struct sink_stats stats;
    uint8_t buffer[4u * XIT_TS_PACKET_SIZE];
    size_t phase = 20u;
    size_t i;

    memset(&stream, 0, sizeof(stream));
    memset(&stats, 0, sizeof(stats));
    for (i = 0u; i < sizeof(buffer); i++) {
        size_t position = phase + i;

        buffer[i] = (position % XIT_TS_PACKET_SIZE == 0u)
                        ? XIT_TS_SYNC_WIRE
                        : (uint8_t)((position * 11u + 5u) & 0xFFu);
    }
    scripted_transport_init(&t);
    cfg.urb_count = 4u;
    cfg.urb_size = 16384u;
    cfg.stop_timeout_ms = 100u;
    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, &cfg, counting_sink,
                                   &stats),
                  XIT_OK);

    /* 300 bytes is less than the probe window and byte 0 is payload. */
    XIT_CHECK_INT(t.sink(t.sink_ctx, buffer, 300u, 0u), XIT_SINK_OK);
    XIT_CHECK_INT(stats.calls, 0);
    XIT_CHECK_INT(stream.bytes, 0);
    XIT_CHECK_INT(stream.probe_len, 300);

    /* The rest of the same transfer completes the window. */
    XIT_CHECK_INT(t.sink(t.sink_ctx, &buffer[300], sizeof(buffer) - 300u, 0u),
                  XIT_SINK_OK);
    XIT_CHECK_INT(stream.grid_known, 1);
    XIT_CHECK_INT(stream.probe_len, 0);
    /* The window starts 20 bytes before a boundary: 3 complete packets are
     * forwarded and the 20-byte tail of the fourth is carried. */
    XIT_CHECK_INT(stream.fixed, 3);
    XIT_CHECK_INT(stream.bad_markers, 0);
    XIT_CHECK_INT(stats.bad, 0);
    XIT_CHECK_INT(stats.bytes, 3u * XIT_TS_PACKET_SIZE);
    XIT_CHECK_INT(stream.carry_len, 20);
    XIT_CHECK_INT(xit_stream_stop(&stream, 100), XIT_OK);
}

/* [TRANSFORM-DEBUG3] A window with no grid anywhere is not a TS stream: the
 * FIX5 fallback forwards it (and counts its bad markers).
 *
 * [TRANSFORM-DEBUG6] The fallback is now bounded, not immediate: a window that
 * shows no grid at 752 bytes is kept and extended (that is what fixes the bench
 * shape), so a non-TS stream is forwarded only once XIT_TS_SEARCH_BYTES has
 * been searched. Nothing is forwarded before that, and the grid is then latched
 * at 0 so later buffers take the normal offset-0 path. */
TEST_CASE(stream_probe_falls_back_when_no_grid_exists)
{
    struct scripted_transport t;
    struct xit_stream stream;
    struct xit_stream_config cfg;
    struct sink_stats stats;
    uint8_t *buffer;

    memset(&stream, 0, sizeof(stream));
    memset(&stats, 0, sizeof(stats));
    buffer = (uint8_t *)malloc(XIT_TS_SEARCH_BYTES);
    XIT_CHECK(buffer != NULL);
    if (buffer == NULL) {
        return;
    }
    /* No 0x17 and no 0x47 anywhere: this is not a TS stream. */
    memset(buffer, 0xAA, XIT_TS_SEARCH_BYTES);
    scripted_transport_init(&t);
    cfg.urb_count = 4u;
    cfg.urb_size = 16384u;
    cfg.stop_timeout_ms = 100u;
    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, &cfg, counting_sink,
                                   &stats),
                  XIT_OK);

    /* One probe window of non-TS data is held, not forwarded. */
    XIT_CHECK_INT(t.sink(t.sink_ctx, buffer, XIT_TS_PROBE_BYTES, 0u),
                  XIT_SINK_OK);
    XIT_CHECK_INT(stream.grid_known, 0);
    XIT_CHECK_INT(stream.probe_len, XIT_TS_PROBE_BYTES);
    XIT_CHECK_INT(stats.calls, 0);

    /* Fill the bounded search: the fallback forwards the whole window on
     * offset 0, every marker foreign. */
    XIT_CHECK_INT(t.sink(t.sink_ctx, &buffer[XIT_TS_PROBE_BYTES],
                         XIT_TS_SEARCH_BYTES - XIT_TS_PROBE_BYTES, 0u),
                  XIT_SINK_OK);
    XIT_CHECK_INT(stream.grid_known, 1);
    XIT_CHECK_INT(stream.fixed, 0);
    XIT_CHECK_INT(stream.bytes,
                  (XIT_TS_SEARCH_BYTES / XIT_TS_PACKET_SIZE) *
                      XIT_TS_PACKET_SIZE);
    XIT_CHECK_INT(stream.bad_markers,
                  XIT_TS_SEARCH_BYTES / XIT_TS_PACKET_SIZE);
    XIT_CHECK_INT(stats.bad, 1);

    /* The grid is latched at 0: a later buffer is forwarded unchanged. */
    stats.calls = 0u;
    XIT_CHECK_INT(t.sink(t.sink_ctx, buffer, XIT_TS_PACKET_SIZE, 0u),
                  XIT_SINK_OK);
    XIT_CHECK_INT(stats.calls, 1);
    XIT_CHECK_INT(stream.bad_markers,
                  XIT_TS_SEARCH_BYTES / XIT_TS_PACKET_SIZE + 1u);
    free(buffer);
    XIT_CHECK_INT(xit_stream_stop(&stream, 100), XIT_OK);
}

/* [TRANSFORM-DEBUG5] The bench regression: the first backend completion was a
 * short transfer whose byte 0 happened to be 0x17 although the transfer began
 * mid-packet (the device's phase-108 stream). FIX5/FIX6/DEBUG3 trusted that one
 * sync byte, latched offset 0, and forwarded the whole run on the wrong grid:
 * /stream.ts carried the raw 0x17 device stream with no repair damage at the
 * real grid (the fixup only rewrote the rare forwarded block that happened to
 * start with 0x17). A lone sync byte is not evidence; the grid must come from
 * the probe window. */
TEST_CASE(stream_rejects_a_coincidental_sync_first_byte)
{
    struct scripted_transport t;
    struct xit_stream stream;
    struct xit_stream_config cfg;
    struct sink_stats stats;
    uint8_t first[XIT_TS_PACKET_SIZE];
    uint8_t second[4u * XIT_TS_PACKET_SIZE];
    size_t phase = 80u; /* first real sync is at 188 - 80 = 108 */
    size_t i;

    memset(&stream, 0, sizeof(stream));
    memset(&stats, 0, sizeof(stats));
    /* A continuous raw wire stream starting 80 bytes into a packet. */
    for (i = 0u; i < sizeof(first); i++) {
        size_t position = phase + i;

        first[i] = (position % XIT_TS_PACKET_SIZE == 0u)
                       ? XIT_TS_SYNC_WIRE
                       : (uint8_t)((position * 7u + 3u) & 0xFFu);
    }
    /* The coincidence: byte 0 of the transfer is 0x17 but not a packet start. */
    first[0] = XIT_TS_SYNC_WIRE;
    for (i = 0u; i < sizeof(second); i++) {
        size_t position = phase + sizeof(first) + i;

        second[i] = (position % XIT_TS_PACKET_SIZE == 0u)
                        ? XIT_TS_SYNC_WIRE
                        : (uint8_t)((position * 7u + 3u) & 0xFFu);
    }
    scripted_transport_init(&t);
    cfg.urb_count = 4u;
    cfg.urb_size = 16384u;
    cfg.stop_timeout_ms = 100u;
    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, &cfg, counting_sink,
                                   &stats),
                  XIT_OK);

    /* One sync byte is not a grid: nothing is forwarded yet. */
    XIT_CHECK_INT(t.sink(t.sink_ctx, first, sizeof(first), 0u), XIT_SINK_OK);
    XIT_CHECK_INT(stream.grid_known, 0);
    XIT_CHECK_INT(stream.probe_len, XIT_TS_PACKET_SIZE);
    XIT_CHECK_INT(stats.calls, 0);

    /* The window completes: the real grid is 108, not 0. */
    XIT_CHECK_INT(t.sink(t.sink_ctx, second, sizeof(second), 0u), XIT_SINK_OK);
    XIT_CHECK_INT(stream.grid_known, 1);
    XIT_CHECK_INT(stream.probe_len, 0);
    XIT_CHECK_INT(stream.fixed, 4);
    XIT_CHECK_INT(stream.bad_markers, 0);
    XIT_CHECK_INT(stats.bad, 0);
    XIT_CHECK_INT(stats.bytes, 4u * XIT_TS_PACKET_SIZE);
    XIT_CHECK_INT(stream.carry_len, 80);
    XIT_CHECK_INT(xit_stream_stop(&stream, 100), XIT_OK);
}

/* [TRANSFORM-DEBUG5] The old "short but sync-led" fast path is gone: a second
 * sync one packet later is not accepted either, because a payload byte can sit
 * at the same offset in two consecutive packets. Nothing is forwarded until the
 * full 752-byte window has been accumulated and find_ts_grid() has decided. */
TEST_CASE(stream_holds_a_sync_led_short_first_buffer)
{
    struct scripted_transport t;
    struct xit_stream stream;
    struct xit_stream_config cfg;
    struct sink_stats stats;
    uint8_t first[XIT_TS_PACKET_SIZE];
    uint8_t second[XIT_TS_PACKET_SIZE + 12u];
    uint8_t third[3u * XIT_TS_PACKET_SIZE];
    size_t i;

    memset(&stream, 0, sizeof(stream));
    memset(&stats, 0, sizeof(stats));
    for (i = 0u; i < sizeof(first); i++) {
        first[i] = (uint8_t)((i * 7u + 3u) & 0xFFu);
    }
    for (i = 0u; i < sizeof(second); i++) {
        second[i] = (uint8_t)((i * 11u + 5u) & 0xFFu);
    }
    for (i = 0u; i < sizeof(third); i++) {
        third[i] = (uint8_t)((i * 13u + 9u) & 0xFFu);
    }
    /* A proper aligned grid at probe offsets 0, 188, 376 and 564. */
    first[0] = XIT_TS_SYNC_WIRE;
    second[0] = XIT_TS_SYNC_WIRE;
    second[XIT_TS_PACKET_SIZE] = XIT_TS_SYNC_WIRE;
    third[176] = XIT_TS_SYNC_WIRE;   /* probe[564] */
    third[364] = XIT_TS_SYNC_WIRE;   /* the packet after the window */
    scripted_transport_init(&t);
    cfg.urb_count = 4u;
    cfg.urb_size = 16384u;
    cfg.stop_timeout_ms = 100u;
    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, &cfg, counting_sink,
                                   &stats),
                  XIT_OK);

    XIT_CHECK_INT(t.sink(t.sink_ctx, first, sizeof(first), 0u), XIT_SINK_OK);
    XIT_CHECK_INT(stream.grid_known, 0);
    XIT_CHECK_INT(stream.probe_len, XIT_TS_PACKET_SIZE);

    /* probe[188] is the second buffer's first byte -- a sync -- and that is
     * still not enough: the sink waits for the window. */
    XIT_CHECK_INT(t.sink(t.sink_ctx, second, sizeof(second), 0u), XIT_SINK_OK);
    XIT_CHECK_INT(stream.grid_known, 0);
    XIT_CHECK_INT(stream.probe_len, 2u * XIT_TS_PACKET_SIZE + 12u);
    XIT_CHECK_INT(stats.calls, 0);

    /* The third transfer completes the window: grid 0, four packets repaired. */
    XIT_CHECK_INT(t.sink(t.sink_ctx, third, sizeof(third), 0u), XIT_SINK_OK);
    XIT_CHECK_INT(stream.grid_known, 1);
    XIT_CHECK_INT(stream.probe_len, 0);
    /* Four packets from the window plus one from the rest of the transfer. */
    XIT_CHECK_INT(stream.fixed, 5);
    XIT_CHECK_INT(stream.bad_markers, 0);
    XIT_CHECK_INT(stats.bad, 0);
    XIT_CHECK_INT(stats.bytes, 5u * XIT_TS_PACKET_SIZE);
    XIT_CHECK_INT(stream.carry_len, 12);
    XIT_CHECK_INT(xit_stream_stop(&stream, 100), XIT_OK);
}

struct record_stats {
    uint8_t buf[2048];
    size_t len;
};

static int record_sink(void *ctx, uint8_t *data, size_t len, uint32_t flags)
{
    struct record_stats *r = (struct record_stats *)ctx;

    (void)flags;
    if (r->len + len <= sizeof(r->buf)) {
        (void)memcpy(&r->buf[r->len], data, len);
    }
    r->len += len;
    return XIT_SINK_OK;
}

/* [TRANSFORM-DEBUG6] The bench's live delivery shape, offline: the first
 * completion is 512 bytes on a *different* grid than the stream that follows
 * it, so the first 752-byte window has three 0x17 starts from the prefix and
 * one from the real stream -- no offset holds four. The old sink turned that
 * "not found" into offset 0 and forwarded the raw stream forever. The window
 * must grow past the prefix, find the real grid (672 here) and drop the 672
 * bytes before it. */
TEST_CASE(stream_finds_a_grid_after_a_foreign_prefix)
{
    struct scripted_transport t;
    struct xit_stream stream;
    struct xit_stream_config cfg;
    struct record_stats out;
    uint8_t first[512];
    uint8_t second[1024];
    size_t i;

    memset(&stream, 0, sizeof(stream));
    memset(&out, 0, sizeof(out));
    /* The foreign prefix: its own 188-byte grid, three syncs inside 512 bytes,
     * and a payload value that never appears in the real stream. */
    memset(first, 0x55, sizeof(first));
    first[80] = XIT_TS_SYNC_WIRE;
    first[268] = XIT_TS_SYNC_WIRE;
    first[456] = XIT_TS_SYNC_WIRE;
    /* The real stream: a continuous 0x17 grid at phase 160. */
    memset(second, 0xAA, sizeof(second));
    for (i = 160u; i < sizeof(second); i += XIT_TS_PACKET_SIZE) {
        second[i] = XIT_TS_SYNC_WIRE;
    }

    scripted_transport_init(&t);
    cfg.urb_count = 6u;     /* the server's real start geometry */
    cfg.urb_size = 153408u; /* STREAM_URB_SIZE_REAL */
    cfg.stop_timeout_ms = 100u;
    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, &cfg, record_sink,
                                   &out),
                  XIT_OK);

    /* Callback 1: the live 512-byte short completion. Nothing forwarded. */
    XIT_CHECK_INT(t.sink(t.sink_ctx, first, sizeof(first), 0u), XIT_SINK_OK);
    XIT_CHECK_INT(stream.grid_known, 0);
    XIT_CHECK_INT(stream.probe_len, sizeof(first));
    XIT_CHECK_INT(out.len, 0);

    /* Callback 2: the real stream. The window grows to 1536 bytes and the grid
     * is 672, so 672 bytes (the whole prefix plus 160 bytes of the real
     * stream's partial packet) are dropped. */
    XIT_CHECK_INT(t.sink(t.sink_ctx, second, sizeof(second), 0u), XIT_SINK_OK);
    XIT_CHECK_INT(stream.grid_known, 1);
    XIT_CHECK_INT(stream.probe_len, 0);
    XIT_CHECK_INT(stream.fixed, 4);
    XIT_CHECK_INT(stream.bad_markers, 0);
    XIT_CHECK_INT(stream.bytes, 4u * XIT_TS_PACKET_SIZE);
    XIT_CHECK_INT(stream.carry_len, 112);
    /* The output is the real stream from its first sync, repaired: no prefix
     * byte (0x55) survives, and every block starts 0x47. */
    XIT_CHECK_INT(out.len, 4u * XIT_TS_PACKET_SIZE);
    XIT_CHECK_INT(out.buf[0], XIT_TS_SYNC_STD);
    for (i = 0u; i < out.len; i++) {
        uint8_t want = second[160u + i];

        if (i % XIT_TS_PACKET_SIZE == 0u) {
            want = XIT_TS_SYNC_STD;
        }
        if (out.buf[i] != want) {
            XIT_CHECK(out.buf[i] == want);
            break;
        }
    }
    XIT_CHECK_INT(xit_stream_stop(&stream, 100), XIT_OK);
}

/* [FIX6] An already-standard 0x47 stream is untouched: the grid resolves to 0,
 * the repair changes no byte, and the counters stay exact. */
TEST_CASE(stream_47_aligned_is_idempotent)
{
    struct scripted_transport t;
    struct xit_stream stream;
    struct xit_stream_config cfg;
    struct sink_stats stats;
    uint8_t buffer[4u * XIT_TS_PACKET_SIZE];
    size_t i;

    memset(&stream, 0, sizeof(stream));
    memset(&stats, 0, sizeof(stats));
    for (i = 0u; i < sizeof(buffer); i++) {
        buffer[i] = (uint8_t)((i * 11u + 5u) & 0xFFu);
    }
    for (i = 0u; i < 4u; i++) {
        buffer[i * XIT_TS_PACKET_SIZE] = XIT_TS_SYNC_STD;
    }
    scripted_transport_init(&t);
    cfg.urb_count = 4u;
    cfg.urb_size = 16384u;
    cfg.stop_timeout_ms = 100u;

    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, &cfg, counting_sink,
                                   &stats),
                  XIT_OK);
    XIT_CHECK_INT(t.sink(t.sink_ctx, buffer, sizeof(buffer), 0u), XIT_SINK_OK);
    XIT_CHECK_INT(stats.calls, 1);
    XIT_CHECK_INT(stats.bytes, sizeof(buffer));
    XIT_CHECK_INT(stats.bad, 0);
    XIT_CHECK_INT(stream.fixed, 0);
    XIT_CHECK_INT(stream.bad_markers, 0);
    XIT_CHECK_INT(stream.bytes, sizeof(buffer));
    XIT_CHECK_INT(xit_stream_stop(&stream, 100), XIT_OK);
}

/* F6: zero geometry is rejected before the backend is called. */
TEST_CASE(stream_config_is_validated)
{
    struct scripted_transport t;
    struct xit_stream stream;
    struct xit_stream_config cfg;

    memset(&stream, 0, sizeof(stream));
    scripted_transport_init(&t);

    cfg.urb_count = 0u;
    cfg.urb_size = 16384u;
    cfg.stop_timeout_ms = 500u;
    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, &cfg, NULL, NULL),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(t.start_calls, 0);
    XIT_CHECK_INT(t.stop_calls, 0);
    XIT_CHECK_INT(stream.started, 0);
    XIT_CHECK(stream.io == NULL);

    cfg.urb_count = 4u;
    cfg.urb_size = 0u;
    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, &cfg, NULL, NULL),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(t.start_calls, 0);
    XIT_CHECK_INT(t.stop_calls, 0);
    XIT_CHECK_INT(stream.started, 0);

    /* stop_timeout_ms == 0 stays legal and reaches the backend unchanged. */
    cfg.urb_count = 4u;
    cfg.urb_size = 16384u;
    cfg.stop_timeout_ms = 0u;
    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, &cfg, NULL, NULL),
                  XIT_OK);
    XIT_CHECK_INT(t.start_calls, 1);
    XIT_CHECK_INT(t.cfg.urb_count, 4);
    XIT_CHECK_INT(t.cfg.urb_size, 16384);
    XIT_CHECK_INT(t.cfg.stop_timeout_ms, 0);
    XIT_CHECK_INT(stream.started, 1);
    XIT_CHECK_INT(xit_stream_stop(&stream, 100), XIT_OK);

    /* NULL cfg still means the documented defaults. */
    memset(&stream, 0, sizeof(stream));
    scripted_transport_init(&t);
    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, NULL, NULL, NULL),
                  XIT_OK);
    XIT_CHECK_INT(t.start_calls, 1);
    XIT_CHECK_INT(t.cfg.urb_count, 4);
    XIT_CHECK_INT(t.cfg.urb_size, 16384);
    XIT_CHECK_INT(t.cfg.stop_timeout_ms, 1000);
    XIT_CHECK_INT(xit_stream_stop(&stream, 100), XIT_OK);
}

TEST_CASE(stream_carry_reassembles_packets)
{
    struct xit_fake_stream transport;
    struct xit_stream stream;
    struct sink_stats stats;
    struct xit_stream_config cfg;
    int pumped;

    memset(&stats, 0, sizeof(stats));
    memset(&stream, 0, sizeof(stream));
    xit_fake_stream_init(&transport, g_stream_buf, sizeof(g_stream_buf));

    cfg.urb_count = 4;
    cfg.urb_size = (uint32_t)sizeof(g_stream_buf);
    cfg.stop_timeout_ms = 500;

    XIT_CHECK_INT(xit_stream_start(&stream, NULL,
                                   xit_fake_stream_transport(&transport), &cfg,
                                   counting_sink, &stats),
                  XIT_OK);
    pumped = xit_fake_stream_pump(&transport, 3, 1000, XIT_TS_SYNC_WIRE);
    XIT_CHECK_INT(pumped, 3);

    /* 3000 bytes = 15 complete packets + 180 bytes of carry. */
    XIT_CHECK_INT(stats.bytes, 15u * XIT_TS_PACKET_SIZE);
    XIT_CHECK_INT(stats.bad, 0);
    XIT_CHECK(stats.calls >= 2); /* a split packet forces a second call */
    XIT_CHECK_INT(stream.carry_len, 180);
    XIT_CHECK_INT(stream.buffers, 3);
    XIT_CHECK_INT(stream.fixed, 15);
    XIT_CHECK_INT(stream.bad_markers, 0);
    XIT_CHECK((stats.flags & XIT_SINK_FLAG_FIRST) != 0u);
    XIT_CHECK((stats.flags & XIT_SINK_FLAG_SHORT) != 0u);

    /* A fourth buffer completes the carry and forwards the rest. */
    pumped = xit_fake_stream_pump(&transport, 1, 1000, XIT_TS_SYNC_WIRE);
    XIT_CHECK_INT(pumped, 4);
    XIT_CHECK_INT(stream.carry_len, (180u + 1000u) % XIT_TS_PACKET_SIZE);

    XIT_CHECK_INT(xit_stream_stop(&stream, 500), XIT_OK);
    XIT_CHECK_INT(transport.stop_calls, 1);
    /* Idempotent stop. */
    XIT_CHECK_INT(xit_stream_stop(&stream, 500), XIT_OK);

    xit_stream_destroy(&stream);
    XIT_CHECK_INT(stream.started, 0);
    XIT_CHECK_INT(stream.carry_len, 0);
}

TEST_CASE(stream_without_sink_still_repairs)
{
    struct xit_fake_stream transport;
    struct xit_stream stream;

    memset(&stream, 0, sizeof(stream));
    xit_fake_stream_init(&transport, g_stream_buf, sizeof(g_stream_buf));
    XIT_CHECK_INT(xit_stream_start(&stream, NULL,
                                   xit_fake_stream_transport(&transport), NULL,
                                   NULL, NULL),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_stream_pump(&transport, 1, 1880, XIT_TS_SYNC_WIRE), 1);
    XIT_CHECK_INT(stream.fixed, 10);
    XIT_CHECK_INT(xit_stream_stop(&stream, 100), XIT_OK);
}

static int stopping_sink(void *ctx, uint8_t *data, size_t len, uint32_t flags)
{
    struct sink_stats *stats = (struct sink_stats *)ctx;

    (void)data;
    (void)len;
    (void)flags;
    stats->calls++;
    return XIT_SINK_STOP;
}

TEST_CASE(sink_stop_request)
{
    struct xit_fake_stream transport;
    struct xit_stream stream;
    struct sink_stats stats;
    int pumped;

    memset(&stats, 0, sizeof(stats));
    memset(&stream, 0, sizeof(stream));
    xit_fake_stream_init(&transport, g_stream_buf, sizeof(g_stream_buf));

    XIT_CHECK_INT(xit_stream_start(&stream, NULL,
                                   xit_fake_stream_transport(&transport), NULL,
                                   stopping_sink, &stats),
                  XIT_OK);
    pumped = xit_fake_stream_pump(&transport, 5, 1880, XIT_TS_SYNC_WIRE);
    /* The pump stops after the first buffer because the sink asked to stop. */
    XIT_CHECK_INT(pumped, 1);
    XIT_CHECK_INT(stats.calls, 1);
    XIT_CHECK_INT(stream.stop_requested, 1);
    XIT_CHECK_INT(xit_stream_stop(&stream, 100), XIT_OK);
}

TEST_CASE(stream_start_twice_is_busy)
{
    struct xit_fake_stream transport;
    struct xit_stream stream;

    memset(&stream, 0, sizeof(stream));
    xit_fake_stream_init(&transport, g_stream_buf, sizeof(g_stream_buf));
    XIT_CHECK_INT(xit_stream_start(&stream, NULL,
                                   xit_fake_stream_transport(&transport), NULL,
                                   NULL, NULL),
                  XIT_OK);
    XIT_CHECK_INT(xit_stream_start(&stream, NULL,
                                   xit_fake_stream_transport(&transport), NULL,
                                   NULL, NULL),
                  XIT_ERR_BUSY);
    XIT_CHECK_INT(xit_stream_stop(&stream, 100), XIT_OK);

    /* A null transport is refused. */
    memset(&stream, 0, sizeof(stream));
    XIT_CHECK_INT(xit_stream_start(&stream, NULL, NULL, NULL, NULL, NULL),
                  XIT_ERR_ARG);
}

/* [FRAMEREPAIR] A stale 4-packet prefix at the start of a large transfer must
 * not lock find_ts_grid() onto the wrong phase when the real 0x17 grid
 * follows immediately at a different offset. */
TEST_CASE(stream_skips_stale_four_packet_prefix)
{
    static uint8_t buf[4u * XIT_TS_PACKET_SIZE + 53u + 32u * XIT_TS_PACKET_SIZE];
    struct scripted_transport t;
    struct xit_stream stream;
    struct xit_stream_config cfg;
    size_t pos = 0u;
    size_t i;

    memset(&stream, 0, sizeof(stream));
    memset(buf, 0x55, sizeof(buf));
    for (i = 0u; i < 4u; i++) {
        buf[pos] = XIT_TS_SYNC_WIRE;
        pos += XIT_TS_PACKET_SIZE;
    }
    pos += 53u;
    for (i = 0u; i < 32u; i++) {
        buf[pos] = XIT_TS_SYNC_WIRE;
        pos += XIT_TS_PACKET_SIZE;
    }

    scripted_transport_init(&t);
    cfg.urb_count = 6u;
    cfg.urb_size = 153408u;
    cfg.stop_timeout_ms = 100u;

    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, &cfg, NULL, NULL),
                  XIT_OK);
    XIT_CHECK_INT(t.sink(t.sink_ctx, buf, sizeof(buf), 0u), XIT_SINK_OK);
    XIT_CHECK_INT(stream.grid_known, 1);
    XIT_CHECK_INT(stream.fixed, 32u);
    XIT_CHECK_INT(stream.bad_markers, 0u);
    XIT_CHECK_INT(xit_stream_stop(&stream, 100u), XIT_OK);
}

/* [FRAMEREPAIR] If an initial callback latches a grid that subsequently
 * breaks (cross-callback phase slip), bad_run >= 32 re-acquires the true 0x17
 * grid and resumes repairing 0x17 -> 0x47. */
TEST_CASE(stream_resyncs_after_phase_slip_across_callbacks)
{
    static uint8_t cb1[4u * XIT_TS_PACKET_SIZE];
    static uint8_t cb2[77u + 40u * XIT_TS_PACKET_SIZE];
    static uint8_t cb3[8u * XIT_TS_PACKET_SIZE];
    struct scripted_transport t;
    struct xit_stream stream;
    struct xit_stream_config cfg;
    struct record_stats rec;
    size_t i;

    memset(&stream, 0, sizeof(stream));
    memset(&rec, 0, sizeof(rec));
    memset(cb1, 0x11, sizeof(cb1));
    for (i = 0u; i < 4u; i++) {
        cb1[i * XIT_TS_PACKET_SIZE] = XIT_TS_SYNC_WIRE;
    }
    memset(cb2, 0x22, sizeof(cb2));
    for (i = 0u; i < 40u; i++) {
        cb2[77u + i * XIT_TS_PACKET_SIZE] = XIT_TS_SYNC_WIRE;
    }
    memset(cb3, 0x33, sizeof(cb3));
    for (i = 0u; i < 8u; i++) {
        cb3[i * XIT_TS_PACKET_SIZE] = XIT_TS_SYNC_WIRE;
    }

    scripted_transport_init(&t);
    cfg.urb_count = 6u;
    cfg.urb_size = 153408u;
    cfg.stop_timeout_ms = 100u;

    XIT_CHECK_INT(xit_stream_start(&stream, NULL, &t.io, &cfg, record_sink,
                                   &rec),
                  XIT_OK);
    XIT_CHECK_INT(t.sink(t.sink_ctx, cb1, sizeof(cb1), 0u), XIT_SINK_OK);
    XIT_CHECK_INT(stream.fixed, 4u);

    /* Feed shifted cb2 (triggers bad_run >= 32), then reset rec and feed cb3. */
    XIT_CHECK_INT(t.sink(t.sink_ctx, cb2, sizeof(cb2), 0u), XIT_SINK_OK);
    rec.len = 0u;
    XIT_CHECK_INT(t.sink(t.sink_ctx, cb3, sizeof(cb3), 0u), XIT_SINK_OK);

    XIT_CHECK_INT(stream.fixed, 12u);
    XIT_CHECK_INT(rec.len, sizeof(cb3));
    for (i = 0u; i < 8u; i++) {
        XIT_CHECK_INT(rec.buf[i * XIT_TS_PACKET_SIZE], XIT_TS_SYNC_STD);
    }
    XIT_CHECK_INT(xit_stream_stop(&stream, 100u), XIT_OK);
}

TEST_MAIN_BEGIN()
    RUN(fixup_full_nominal_buffer);
    RUN(fixup_misaligned_buffer_changes_nothing);
    RUN(fixup_captured_prefix_with_short_tail);
    RUN(bad_marker_accounting);
    RUN(all_sync_semantics);
    RUN(fixup_null_is_safe);
    RUN(stream_destroy_retries_stop_until_quiesced);
    RUN(stream_destroy_defaults_and_not_started);
    RUN(stream_start_failure_unwinds_and_rejects_late_sink);
    RUN(stream_counters_document_carry_semantics);
    RUN(stream_sink_flags_are_core_owned);
    RUN(stream_resyncs_a_mid_packet_first_buffer);
    RUN(stream_probe_spans_short_first_buffers);
    RUN(stream_probe_holds_a_partial_first_buffer);
    RUN(stream_probe_falls_back_when_no_grid_exists);
    RUN(stream_finds_a_grid_after_a_foreign_prefix);
    RUN(stream_rejects_a_coincidental_sync_first_byte);
    RUN(stream_holds_a_sync_led_short_first_buffer);
    RUN(stream_47_aligned_is_idempotent);
    RUN(stream_config_is_validated);
    RUN(stream_carry_reassembles_packets);
    RUN(stream_without_sink_still_repairs);
    RUN(sink_stop_request);
    RUN(stream_start_twice_is_busy);
    RUN(stream_skips_stale_four_packet_prefix);
    RUN(stream_resyncs_after_phase_slip_across_callbacks);
TEST_MAIN_END()
