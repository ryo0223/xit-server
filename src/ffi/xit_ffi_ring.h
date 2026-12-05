/* xit_ffi_ring.h - the C-owned packet ring behind xit_stream_read.
 *
 * This is an FFI-internal header. It includes no core header and no ABI header,
 * so both translation units of the FFI layer may include it without dragging in
 * either symbol set (REPORT-STEP1.md D6, xit_ffi.h NAME NOTE).
 *
 * Contract:
 *  - the ring holds WHOLE 188-byte TS packets only; the core sink is only ever
 *    called with 188-byte multiples (src/core/xit_stream.c forward()), so no
 *    reader can ever observe a partial packet;
 *  - writes never block and never fail: when the ring is full the OLDEST queued
 *    packets are discarded and counted (drop-oldest, CCP-1 approved in
 *    PLAN-STEP2.md section 17.2 - the stream never stops for a slow consumer);
 *  - reads copy out and return whole packets;
 *  - one mutex and one condition variable; a reader waits for data, for the
 *    producer to stop, or for its timeout. The condition variable runs on
 *    CLOCK_MONOTONIC and xit_ffi_ring_read() builds its deadline from that same
 *    clock, so a wall-clock step cannot stretch or truncate a wait;
 *
 * Every counter below is exact and packet-aligned:
 *   produced_bytes == produced_packets * 188
 *   consumed_bytes == consumed_packets * 188
 *   dropped_bytes  == dropped_packets  * 188
 * and, for all bytes offered to the ring since the last start(),
 *   produced_bytes + dropped_bytes == offered bytes.
 */
#ifndef XIT_FFI_RING_H
#define XIT_FFI_RING_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#define XIT_FFI_RING_PACKET_SIZE 188u

/* 4 MiB rounded DOWN to whole packets: 22,310 x 188 = 4,194,280 bytes, about
 * 1.1 s of buffering at the capture-measured 3.7 MB/s (PLAN-STEP2.md 4.4). */
#define XIT_FFI_RING_DEFAULT_BYTES ((((4u * 1024u * 1024u) / XIT_FFI_RING_PACKET_SIZE)) * XIT_FFI_RING_PACKET_SIZE)

/* Hard bound for the XIT_FFI_RING_BYTES override (64 MiB before rounding). */
#define XIT_FFI_RING_MAX_BYTES (64u * 1024u * 1024u)

/* Environment variable that overrides the capacity (documented, not part of
 * the frozen ABI; used by the overflow gate). */
#define XIT_FFI_RING_ENV_BYTES "XIT_FFI_RING_BYTES"

/* Result of xit_ffi_ring_read(). */
enum xit_ffi_ring_result {
    XIT_FFI_RING_DATA = 0,        /* *copied > 0                            */
    XIT_FFI_RING_TIMEOUT = 1,     /* nothing arrived before timeout_ms      */
    XIT_FFI_RING_STOPPED = 2,     /* drained and the producer has stopped   */
    XIT_FFI_RING_NOT_STARTED = 3, /* no stream has been started yet         */
    XIT_FFI_RING_BAD_ARG = 4      /* bad pointer or cap smaller than a packet */
};

struct xit_ffi_ring {
    pthread_mutex_t lock;
    pthread_cond_t data;
    uint8_t *buffer;
    size_t capacity; /* multiple of 188, > 0 */
    size_t head;     /* index of the oldest queued byte */
    size_t tail;     /* index where the next byte is written */
    size_t used;     /* queued bytes, always a multiple of 188 */

    uint64_t produced_bytes;
    uint64_t produced_packets; /* packets accepted into the ring */
    uint64_t consumed_bytes;
    uint64_t consumed_packets;
    uint64_t dropped_bytes;   /* bytes discarded to make room */
    uint64_t dropped_packets;

    int started; /* a stream has been started since init/last start */
    int stopped; /* the producer ended; readers drain, then see STOPPED */
};

/* Allocates capacity bytes and initialises the mutex/condition variable.
 * capacity must be > 0, a multiple of 188 and <= XIT_FFI_RING_MAX_BYTES.
 * Returns 1 on success, 0 on failure (nothing is left to free). */
int xit_ffi_ring_init(struct xit_ffi_ring *ring, size_t capacity);

/* Destroys the mutex/condition variable and frees the buffer. Safe on an
 * initialised ring only (the FFI calls it exactly once per successful init). */
void xit_ffi_ring_fini(struct xit_ffi_ring *ring);

/* Capacity in bytes (0 when ring is NULL). */
size_t xit_ffi_ring_capacity(const struct xit_ffi_ring *ring);

/* Offers len bytes. Only whole 188-byte packets are stored; a trailing partial
 * packet is ignored because the core contract makes one impossible. Returns the
 * number of bytes stored (0 is legal: everything may have been dropped). */
size_t xit_ffi_ring_write(struct xit_ffi_ring *ring, const uint8_t *data,
                          size_t len);

/* Waits up to timeout_ms for whole packets and copies at most
 * cap - (cap % 188) bytes. timeout_ms == 0 polls once.
 * Returns one of enum xit_ffi_ring_result; *copied is 0 unless DATA. */
int xit_ffi_ring_read(struct xit_ffi_ring *ring, uint8_t *buf, size_t cap,
                      uint32_t timeout_ms, size_t *copied);

/* Begins a new stream: clears queued bytes, counters and the stopped flag, and
 * marks the ring started. */
void xit_ffi_ring_start(struct xit_ffi_ring *ring);

/* Marks the producer as ended and wakes every blocked reader. Idempotent. */
void xit_ffi_ring_stop(struct xit_ffi_ring *ring);

/* Copies the exact counters. Any output pointer may be NULL. */
void xit_ffi_ring_stats(struct xit_ffi_ring *ring, uint64_t *produced_bytes,
                        uint64_t *produced_packets, uint64_t *consumed_bytes,
                        uint64_t *consumed_packets, uint64_t *dropped_bytes,
                        uint64_t *dropped_packets);

#endif /* XIT_FFI_RING_H */
