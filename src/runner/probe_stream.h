/* probe_stream.h - PROBE4: the raw transport-stream observation after the watch.
 *
 * The demod status path is stateful: the same tune can report "acquiring / AGC
 * plateau" or "no-signal / AGC 0x00" depending on which reads the host
 * composition performs. This module therefore observes the TS stream itself,
 * without issuing a single command frame: after the watch has finished the
 * runner starts the stream transport directly (not through xit_stream), collects
 * the RAW transfer bytes for N seconds and analyses the 188-byte grid.
 *
 * It deliberately bypasses xit_stream's 0x17 -> 0x47 repair. That repair is
 * exactly what would hide the distinction the brief asks to count: the stick is
 * known to emit 0x17 in place of 0x47 at packet starts, so the raw bytes are the
 * measurement and both markers are counted, never treated as corruption.
 *
 * The sink sees each backend buffer once, in order, and only while the stream is
 * started. It copies the first 64 bytes and keeps running totals; it never
 * retains the backend's buffer.
 */
#ifndef XIT_PROBE_STREAM_H
#define XIT_PROBE_STREAM_H

#include <stdint.h>
#include <stdio.h>

#include "xit/xit_device.h"
#include "xit/xit_stream.h"

#ifdef __cplusplus
extern "C" {
#endif

/* [PROBE4] --stream-secs: 1..60 seconds, default 5. */
#define XIT_PROBE_STREAM_SECS_DEFAULT 5u
#define XIT_PROBE_STREAM_SECS_MIN 1u
#define XIT_PROBE_STREAM_SECS_MAX 60u

/* The TS grid and the number of leading bytes the report prints. */
#define XIT_PROBE_STREAM_GRID 188u
#define XIT_PROBE_STREAM_FIRST_BYTES 64u

/* A stream is "plausible" when at least this percentage of grid positions carry
 * a sync marker (0x47 or the stick's 0x17). A random byte stream gives ~0.8%
 * (2/256); a TS stream gives ~100%. The threshold is stated in the report. */
#define XIT_PROBE_STREAM_SYNC_MIN_PCT 50u

struct xit_probe_stream {
    FILE *out;
    /* Raw totals over every buffer delivered by the backend. */
    uint64_t bytes;
    uint64_t transfers;
    /* 188-byte grid: positions 0, 188, 376, ... of the concatenated stream. */
    uint64_t grid;
    uint64_t sync47;
    uint64_t sync17;
    uint64_t other;
    uint8_t first[XIT_PROBE_STREAM_FIRST_BYTES];
    size_t first_len;
    uint64_t t_start_us;
    uint64_t t_stop_us;
    int error;
    int started;
};

/* Pump adapter: one iteration of the backend's event loop / synthetic delivery.
 * timeout_ms is a hint; the dry adapter uses it as its own pacing hint. */
typedef int (*xit_probe_stream_pump_fn)(void *ctx, uint32_t timeout_ms);

void xit_probe_stream_init(struct xit_probe_stream *ps, FILE *out);

/* The raw sink. Counts every byte on the continuous 188-byte grid, keeps the
 * first 64 bytes, and never modifies the buffer. Returns XIT_SINK_OK. */
int xit_probe_stream_sink(void *ctx, uint8_t *data, size_t len, uint32_t flags);

/* STREAM-EMPTY (0 bytes), STREAM-GARBAGE (bytes but no plausible sync pattern)
 * or STREAM-FLOWING. */
const char *xit_probe_stream_verdict(const struct xit_probe_stream *ps);

/* Runs the whole observation: prints the start line, starts `io` with this
 * module's sink, pumps until `secs` have elapsed, stops `io`, prints the report
 * (bytes, grid fractions, first 64 bytes, verdict). `dev` is used only to read
 * dev->commands before and after start, so the log states how many command
 * frames were issued between the watch end and the stream start; `t_anchor_us`
 * and `t_watch_end_us` are the watch's own times for the t= fields;
 * `commands_at_watch_end` is dev->commands captured by the caller immediately
 * after the tune/watch returned, so the printed delta covers the whole gap from
 * the last watch activity to the stream start, not just the start call.
 *
 * Returns XIT_OK when the phase completed (the verdict is data, not a status),
 * or the first transport error. */
int xit_probe_stream_after_watch(struct xit_probe_stream *ps,
                                 struct xit_device *dev,
                                 const struct xit_stream_transport *io,
                                 uint32_t secs, uint32_t urb_size,
                                 uint64_t t_anchor_us, uint64_t t_watch_end_us,
                                 uint32_t commands_at_watch_end,
                                 xit_probe_stream_pump_fn pump, void *pump_ctx);

#ifdef __cplusplus
}
#endif

#endif /* XIT_PROBE_STREAM_H */
