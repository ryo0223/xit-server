/* xit_ffi_ring.c - 188-byte-aligned C ring with drop-oldest overflow accounting.
 *
 * Per write there are at most two memcpy() calls and one broadcast; per read at
 * most two memcpy() calls. No per-byte modulo, no allocation after init. This is
 * deliberately NOT the runner's byte ring (src/runner/stream_ring.c): that one
 * drops the newest bytes and is single-threaded.
 */
#define _POSIX_C_SOURCE 200809L

#include "xit_ffi_ring.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define XIT_FFI_NS_PER_SEC 1000000000ull
#define XIT_FFI_MS_PER_SEC 1000u
#define XIT_FFI_NS_PER_MS 1000000L

int xit_ffi_ring_init(struct xit_ffi_ring *ring, size_t capacity)
{
    pthread_condattr_t attr;

    if (ring == NULL) {
        return 0;
    }
    if (capacity == 0u ||
        (capacity % (size_t)XIT_FFI_RING_PACKET_SIZE) != 0u ||
        capacity > (size_t)XIT_FFI_RING_MAX_BYTES) {
        return 0;
    }

    (void)memset(ring, 0, sizeof(*ring));
    ring->buffer = (uint8_t *)malloc(capacity);
    if (ring->buffer == NULL) {
        return 0;
    }
    if (pthread_mutex_init(&ring->lock, NULL) != 0) {
        free(ring->buffer);
        ring->buffer = NULL;
        return 0;
    }
    /* G2: the reader's timeout must never depend on the wall clock, so the
     * condition variable runs on CLOCK_MONOTONIC (see xit_ffi_ring_read). The
     * attribute is only needed for the init call and is destroyed right after. */
    if (pthread_condattr_init(&attr) != 0) {
        (void)pthread_mutex_destroy(&ring->lock);
        free(ring->buffer);
        ring->buffer = NULL;
        return 0;
    }
    if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) != 0) {
        (void)pthread_condattr_destroy(&attr);
        (void)pthread_mutex_destroy(&ring->lock);
        free(ring->buffer);
        ring->buffer = NULL;
        return 0;
    }
    if (pthread_cond_init(&ring->data, &attr) != 0) {
        (void)pthread_condattr_destroy(&attr);
        (void)pthread_mutex_destroy(&ring->lock);
        free(ring->buffer);
        ring->buffer = NULL;
        return 0;
    }
    (void)pthread_condattr_destroy(&attr);
    ring->capacity = capacity;
    ring->head = 0u;
    ring->tail = 0u;
    ring->used = 0u;
    ring->started = 0;
    ring->stopped = 0;
    return 1;
}

void xit_ffi_ring_fini(struct xit_ffi_ring *ring)
{
    if (ring == NULL || ring->buffer == NULL) {
        return;
    }
    (void)pthread_cond_destroy(&ring->data);
    (void)pthread_mutex_destroy(&ring->lock);
    free(ring->buffer);
    ring->buffer = NULL;
    ring->capacity = 0u;
}

size_t xit_ffi_ring_capacity(const struct xit_ffi_ring *ring)
{
    return (ring != NULL) ? ring->capacity : 0u;
}

void xit_ffi_ring_start(struct xit_ffi_ring *ring)
{
    if (ring == NULL) {
        return;
    }
    (void)pthread_mutex_lock(&ring->lock);
    ring->head = 0u;
    ring->tail = 0u;
    ring->used = 0u;
    ring->produced_bytes = 0u;
    ring->produced_packets = 0u;
    ring->consumed_bytes = 0u;
    ring->consumed_packets = 0u;
    ring->dropped_bytes = 0u;
    ring->dropped_packets = 0u;
    ring->started = 1;
    ring->stopped = 0;
    (void)pthread_mutex_unlock(&ring->lock);
}

void xit_ffi_ring_stop(struct xit_ffi_ring *ring)
{
    if (ring == NULL) {
        return;
    }
    (void)pthread_mutex_lock(&ring->lock);
    ring->stopped = 1;
    (void)pthread_cond_broadcast(&ring->data);
    (void)pthread_mutex_unlock(&ring->lock);
}

size_t xit_ffi_ring_write(struct xit_ffi_ring *ring, const uint8_t *data,
                          size_t len)
{
    size_t packets;
    size_t room;
    size_t drop;
    size_t first;
    size_t second;

    if (ring == NULL || ring->buffer == NULL || data == NULL || len == 0u) {
        return 0u;
    }
    packets = len / (size_t)XIT_FFI_RING_PACKET_SIZE;
    if (packets == 0u) {
        return 0u;
    }
    /* The core never forwards a partial packet; if a future caller does, only
     * whole packets below are accounted for. */
    len = packets * (size_t)XIT_FFI_RING_PACKET_SIZE;

    (void)pthread_mutex_lock(&ring->lock);
    if (ring->started == 0) {
        /* No stream is running: a late callback must not inflate counters. The
         * core refuses such a callback before it reaches this sink. */
        (void)pthread_mutex_unlock(&ring->lock);
        return 0u;
    }

    if (len > ring->capacity) {
        /* More data than the whole ring: keep the newest capacity bytes and
         * count everything older (queued or incoming) as dropped. */
        size_t skip = len - ring->capacity;

        ring->dropped_bytes += (uint64_t)ring->used;
        ring->dropped_packets +=
            (uint64_t)(ring->used / (size_t)XIT_FFI_RING_PACKET_SIZE);
        ring->used = 0u;
        ring->head = 0u;
        ring->tail = 0u;
        ring->dropped_bytes += (uint64_t)skip;
        ring->dropped_packets +=
            (uint64_t)(skip / (size_t)XIT_FFI_RING_PACKET_SIZE);
        data += skip;
        len = ring->capacity;
    }

    room = ring->capacity - ring->used;
    if (len > room) {
        drop = len - room;
        ring->head = (ring->head + drop) % ring->capacity;
        ring->used -= drop;
        ring->dropped_bytes += (uint64_t)drop;
        ring->dropped_packets +=
            (uint64_t)(drop / (size_t)XIT_FFI_RING_PACKET_SIZE);
    }

    first = ring->capacity - ring->tail;
    if (first > len) {
        first = len;
    }
    (void)memcpy(&ring->buffer[ring->tail], data, first);
    second = len - first;
    if (second != 0u) {
        (void)memcpy(&ring->buffer[0], &data[first], second);
    }
    ring->tail = (ring->tail + len) % ring->capacity;
    ring->used += len;
    /* produced counts everything offered to the ring, including any head of
     * an oversize write skipped above (already counted in dropped); that is
     * what makes produced == consumed + queued + dropped hold. (Verification
     * fix: the oversize path previously counted produced after truncation,
     * unlike the eviction path, breaking that identity by the skipped
     * amount.) */
    ring->produced_bytes +=
        (uint64_t)packets * (uint64_t)XIT_FFI_RING_PACKET_SIZE;
    ring->produced_packets += (uint64_t)packets;

    (void)pthread_cond_broadcast(&ring->data);
    (void)pthread_mutex_unlock(&ring->lock);
    return len;
}

int xit_ffi_ring_read(struct xit_ffi_ring *ring, uint8_t *buf, size_t cap,
                      uint32_t timeout_ms, size_t *copied)
{
    size_t usable;
    struct timespec deadline = {0, 0};
    int result = XIT_FFI_RING_TIMEOUT;

    if (copied != NULL) {
        *copied = 0u;
    }
    if (ring == NULL || ring->buffer == NULL || buf == NULL || copied == NULL) {
        return XIT_FFI_RING_BAD_ARG;
    }
    usable = cap - (cap % (size_t)XIT_FFI_RING_PACKET_SIZE);
    if (usable == 0u) {
        return XIT_FFI_RING_BAD_ARG;
    }

    if (timeout_ms != 0u) {
        /* G2: the deadline is an absolute CLOCK_MONOTONIC value, matching the
         * clock the ring's condition variable was created with. A wall-clock
         * step (NTP at boot) therefore cannot stretch or truncate this wait. */
        if (clock_gettime(CLOCK_MONOTONIC, &deadline) != 0) {
            /* RING-1: never fabricate a 1970 deadline for pthread: it would be
             * read as an already-expired wait. Report what the wait itself
             * represents instead. *copied is already 0. */
            return XIT_FFI_RING_TIMEOUT;
        }
        deadline.tv_sec += (time_t)(timeout_ms / XIT_FFI_MS_PER_SEC);
        deadline.tv_nsec +=
            (long)(timeout_ms % XIT_FFI_MS_PER_SEC) * XIT_FFI_NS_PER_MS;
        if (deadline.tv_nsec >= (long)XIT_FFI_NS_PER_SEC) {
            deadline.tv_sec += 1;
            deadline.tv_nsec -= (long)XIT_FFI_NS_PER_SEC;
        }
    }

    (void)pthread_mutex_lock(&ring->lock);
    for (;;) {
        if (ring->used != 0u) {
            size_t n = (usable < ring->used) ? usable : ring->used;
            size_t first = ring->capacity - ring->head;

            if (first > n) {
                first = n;
            }
            (void)memcpy(buf, &ring->buffer[ring->head], first);
            if (n > first) {
                (void)memcpy(&buf[first], &ring->buffer[0], n - first);
            }
            ring->head = (ring->head + n) % ring->capacity;
            ring->used -= n;
            ring->consumed_bytes += (uint64_t)n;
            ring->consumed_packets +=
                (uint64_t)(n / (size_t)XIT_FFI_RING_PACKET_SIZE);
            *copied = n;
            result = XIT_FFI_RING_DATA;
            break;
        }
        if (ring->started == 0) {
            result = XIT_FFI_RING_NOT_STARTED;
            break;
        }
        if (ring->stopped != 0) {
            result = XIT_FFI_RING_STOPPED;
            break;
        }
        if (timeout_ms == 0u) {
            result = XIT_FFI_RING_TIMEOUT;
            break;
        }
        {
            int rc = pthread_cond_timedwait(&ring->data, &ring->lock,
                                            &deadline);

            if (rc == 0) {
                continue; /* woken: re-check data/stop below */
            }
            if (rc == ETIMEDOUT) {
                if (ring->used == 0u) {
                    result = XIT_FFI_RING_TIMEOUT;
                    break;
                }
                continue; /* data arrived just before the deadline */
            }
            /* RING-2: defensive, unreachable with a valid monotonic deadline.
             * Any other result (EINVAL, EPERM, a stray EINTR) exits the wait
             * loop as a timeout instead of re-looping on a broken wait. */
            result = XIT_FFI_RING_TIMEOUT;
            break;
        }
    }
    (void)pthread_mutex_unlock(&ring->lock);
    return result;
}

void xit_ffi_ring_stats(struct xit_ffi_ring *ring, uint64_t *produced_bytes,
                        uint64_t *produced_packets, uint64_t *consumed_bytes,
                        uint64_t *consumed_packets, uint64_t *dropped_bytes,
                        uint64_t *dropped_packets)
{
    if (ring == NULL) {
        return;
    }
    (void)pthread_mutex_lock(&ring->lock);
    if (produced_bytes != NULL) {
        *produced_bytes = ring->produced_bytes;
    }
    if (produced_packets != NULL) {
        *produced_packets = ring->produced_packets;
    }
    if (consumed_bytes != NULL) {
        *consumed_bytes = ring->consumed_bytes;
    }
    if (consumed_packets != NULL) {
        *consumed_packets = ring->consumed_packets;
    }
    if (dropped_bytes != NULL) {
        *dropped_bytes = ring->dropped_bytes;
    }
    if (dropped_packets != NULL) {
        *dropped_packets = ring->dropped_packets;
    }
    (void)pthread_mutex_unlock(&ring->lock);
}
