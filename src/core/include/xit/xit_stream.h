/* xit_stream.h - asynchronous TS stream transport contract and the 0x17 -> 0x47
 * repair with a 188-byte carry.
 *
 * The stream boundary is deliberately NOT the synchronous command transport: a
 * 153,408-byte receiver needs several transfers in flight, a sink that cannot
 * block, and a stop that reaps in flight transfers [RA 4.2(b), RA X3].
 *
 * Sink contract (copied from [RA 4.3.5] because it is the whole point of the
 * boundary):
 *  - the backend calls sink(ctx, data, len, flags) one call at a time, and never
 *    before start() returned;
 *  - data is a MUTABLE BACKEND-OWNED buffer valid only during the call; the core
 *    writes 0x47 into it in place; the sink must not retain it;
 *  - the sink must not block for long and must not call device or stream functions;
 *  - XIT_SINK_DROP drops this buffer and continues; XIT_SINK_STOP asks the core to
 *    stop after this callback, and the caller still calls xit_stream_stop();
 *  - len is not necessarily a multiple of 188; the core keeps the remainder in a
 *    188-byte carry and only forwards complete packets.
 */
#ifndef XIT_STREAM_H
#define XIT_STREAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "xit/xit_device.h"

#ifdef __cplusplus
extern "C" {
#endif

#define XIT_TS_PACKET_SIZE 188u
#define XIT_TS_SYNC_WIRE 0x17u /* byte 0 of every captured packet [A 7.2] */
#define XIT_TS_SYNC_STD 0x47u  /* the real MPEG-TS sync byte               */

/* [TRANSFORM-DEBUG3] Grid-probe window. find_ts_grid() tests offsets 0..187
 * against four consecutive packets, so data[187 + 3*188] is the highest byte it
 * reads: 4*188 bytes decide every possible grid. The core accumulates at least
 * this many bytes before deciding when a single backend callback is shorter
 * than the window, so a fragmented first USB transfer cannot latch the wrong
 * grid.
 *
 * [TRANSFORM-DEBUG6] A 752-byte window is enough only while the stream is on
 * one grid from its first byte. The bench's live first completion was 512 bytes
 * on a different grid than the stream that followed, so the first window had
 * three 0x17 starts from the prefix and one from the real stream: no offset
 * held four. "No grid in one window" is therefore not a decision. The window
 * grows to XIT_TS_SEARCH_BYTES and is re-searched as bytes arrive; the prefix
 * before the first grid is dropped. */
#define XIT_TS_PROBE_BYTES (4u * XIT_TS_PACKET_SIZE)
#define XIT_TS_SEARCH_BYTES (64u * 1024u)
/* find_ts_grid() result when no 4-sync grid exists in the window. */
#define XIT_TS_GRID_NONE ((size_t)-1)

/* Sink return values. */
enum xit_sink_result {
    XIT_SINK_OK = 0,
    XIT_SINK_DROP = 1,
    XIT_SINK_STOP = 2
};

/* Sink flags. The core owns this namespace: exactly these bits are produced,
 * and no backend-supplied flag bit is ever forwarded. */
#define XIT_SINK_FLAG_FIRST 0x1u  /* first forwarded buffer of this stream      */
#define XIT_SINK_FLAG_SHORT 0x2u  /* transfer length is not a multiple of 188   */

typedef int (*xit_ts_sink_fn)(void *ctx, uint8_t *data, size_t len,
                              uint32_t flags);

struct xit_stream_config {
    uint32_t urb_count;      /* e.g. 4; the backend may cap it             */
    uint32_t urb_size;       /* e.g. 16384 (P4 start) or 153408 (captured) */
    uint32_t stop_timeout_ms;
};

/* Asynchronous stream transport: start(submit + sink dispatch), stop(reap). */
struct xit_stream_transport {
    void *ctx;
    int (*start)(void *ctx, xit_ts_sink_fn sink, void *sink_ctx,
                 const struct xit_stream_config *cfg);
    int (*stop)(void *ctx, uint32_t timeout_ms);
};

struct xit_stream {
    const struct xit_stream_transport *io;
    struct xit_device *dev;
    xit_ts_sink_fn user_sink;
    void *user_ctx;
    struct xit_stream_config cfg;
    uint8_t carry[XIT_TS_PACKET_SIZE];
    size_t carry_len;
    /* [TRANSFORM-DEBUG3] Pending prefix used to resolve the grid across
     * backend buffers, empty once grid_known is 1. It is not output: bytes are
     * forwarded only after the grid is decided.
     * [TRANSFORM-DEBUG6] It holds up to XIT_TS_SEARCH_BYTES: a window that
     * shows no grid is kept and extended instead of being latched as offset 0. */
    uint8_t probe[XIT_TS_SEARCH_BYTES];
    size_t probe_len;
    /* Counters: they describe what the core accepted and forwarded, not what the
     * backend reported.
     *  buffers      sink invocations accepted while the stream was started,
     *               including zero-length transfers and buffers arriving after a
     *               stop request (those are counted, then answered with
     *               XIT_SINK_STOP without being processed). An invocation on a
     *               stream that is not started is refused before counting.
     *  stops        successful xit_stream_stop() calls.
     *  bytes        bytes forwarded in COMPLETE packets after repair, so it is
     *               always a multiple of 188. The carry (fewer than 188 bytes)
     *               is never counted here, and a successful stop discards it.
     *  fixed        bytes changed by the 0x17 -> 0x47 repair, over forwarded
     *               packets including a packet completed from the carry.
     *  bad_markers  complete forwarded packets whose byte 0 is neither 0x17 nor
     *               0x47, including a packet completed from the carry. */
    uint32_t buffers;
    uint32_t stops;
    uint64_t bytes;
    uint64_t fixed;
    uint64_t bad_markers;
    uint8_t started;
    uint8_t stop_requested;
    uint8_t first_done;
    /* [FIX6] 1 once the 188-byte packet grid has been resolved from the first
     * backend buffer(s). A backend may start a transfer mid-packet; the sink
     * drops that leading fragment once and then repairs on the real grid.
     * [TRANSFORM-DEBUG3] Resolution reads accumulated data, never one callback
     * alone.
     * [TRANSFORM-DEBUG5] A window is the only evidence, including when a buffer
     * starts with a sync byte. A lone leading 0x17 can be a payload byte of a
     * transfer that began mid-packet; trusting it (the old FIX5/FIX6 "short but
     * sync-led" path) latched offset 0 for the whole run.
     * [TRANSFORM-DEBUG6] "No grid in XIT_TS_PROBE_BYTES" is not evidence of
     * offset 0 either: the window keeps growing (to XIT_TS_SEARCH_BYTES) until
     * a grid appears or the bounded search is exhausted. The offset may then be
     * larger than one packet, because a non-TS prefix is dropped. */
    uint8_t grid_known;
    /* [FRAMEREPAIR] 1 when grid_known was latched by the non-TS fallback after
     * XIT_TS_SEARCH_BYTES; consecutive bad-marker packets on a non-fallback
     * stream re-trigger grid acquisition. */
    uint8_t fallback_mode;
    uint32_t bad_run;
    /* [FIX2C] The vendor's pre-stream heartbeat triple (d8e9<-01, d8e8<-00,
     * read d8e6) is now sent by xit_stream_start() itself, so every caller that
     * has a device gets it in the vendor's position: after the post-lock work
     * and immediately before the URB submissions. heartbeat_sent is 1 only when
     * all three frames succeeded; heartbeat_byte is the d8e6 read value. */
    uint8_t heartbeat_sent;
    uint8_t heartbeat_byte;
};

/* [FIX2C] The vendor's pre-stream heartbeat triple: d8e9 <- 0x01,
 * d8e8 <- 0x00, read d8e6. It is the last command traffic before the TS URBs in
 * all three captured stream starts (RETUNE-ANALYSIS 1.2 phase 8/17/23 and 5.7).
 * Returns XIT_OK on all three frames, or the first transport error; `status`
 * (optional) receives the d8e6 byte. */
int xit_stream_heartbeat(struct xit_device *dev, uint8_t *status);

/* Starts the stream. dev may be NULL (the sink must not issue commands anyway).
 * [FIX2C] When dev is not NULL the vendor heartbeat triple is sent here, before
 * io->start(), so the runner and the server share the vendor's stream-start
 * order instead of each caller deciding whether to send it.
 * cfg may be NULL for defaults (urb_count 4, urb_size 16384, stop 1000 ms).
 * The effective cfg is validated before the backend is called: urb_count == 0 or
 * urb_size == 0 returns XIT_ERR_ARG with the stream left not started, while
 * stop_timeout_ms == 0 stays legal (backend/default timeout).
 * sink may be NULL to discard data (the repair still runs and is counted).
 * Returns XIT_OK, XIT_ERR_ARG or XIT_ERR_BUSY, or whatever the backend returns;
 * on a backend error the core unwinds with one io->stop so the backend cannot
 * leave transfers in flight behind a failed start. */
int xit_stream_start(struct xit_stream *s, struct xit_device *dev,
                     const struct xit_stream_transport *io,
                     const struct xit_stream_config *cfg, xit_ts_sink_fn sink,
                     void *sink_ctx);

/* Stops the stream. Returns XIT_OK only when no sink call can happen afterwards.
 * If the backend cannot quiesce within timeout_ms, XIT_ERR_TIMEOUT is returned and
 * the stream is NOT destroyable yet: retry stop, or xit_device_fini() which blocks.
 * Calling it on a stream that is not started returns XIT_OK (idempotent). */
int xit_stream_stop(struct xit_stream *s, uint32_t timeout_ms);

/* Stops (BLOCKING until the backend quiesces) and only then clears the object.
 * It retries xit_stream_stop() for as long as the stream is still started; each
 * attempt blocks inside the backend for up to the configured stop_timeout_ms
 * (1000 ms when that is 0), so this is a wait, not a busy-spin, and a stream
 * whose stop keeps timing out is never zeroed underneath a live callback.
 * Destroying a stream that is not started costs no stop call.
 * Not called from a sink. */
void xit_stream_destroy(struct xit_stream *s);

/* Repairs complete 188-byte packets in place: 0x17 -> 0x47.
 * Returns the number of bytes changed. `*bad_markers` (optional) receives the count
 * of complete packets whose byte 0 is neither 0x17 nor 0x47. A trailing fragment
 * shorter than 188 bytes is never touched, and the function never searches for a
 * sync offset (misaligned data therefore yields 0 changes). */
size_t xit_ts_fixup(uint8_t *buf, size_t len, size_t *bad_markers);

/* True when buf is non-NULL, contains at least one complete packet and every
 * complete 188-byte packet starts with `expected`. A trailing partial packet is
 * ignored. */
bool xit_ts_all_sync(const uint8_t *buf, size_t len, uint8_t expected);

#ifdef __cplusplus
}
#endif

#endif /* XIT_STREAM_H */
