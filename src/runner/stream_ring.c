/* stream_ring.c - bounded byte ring, no allocation, single-threaded by design. */
#include "stream_ring.h"

#include <stddef.h>
#include <stdint.h>

void xit_ring_init(struct xit_stream_ring *ring, uint8_t *buf, size_t cap)
{
    ring->buf = buf;
    ring->cap = cap;
    ring->head = 0u;
    ring->tail = 0u;
    ring->used = 0u;
}

size_t xit_ring_write(struct xit_stream_ring *ring, const uint8_t *data,
                      size_t len)
{
    size_t written = 0u;

    if (ring->buf == NULL || data == NULL || ring->cap == 0u) {
        return 0u;
    }
    while (written < len && ring->used < ring->cap) {
        ring->buf[ring->head] = data[written];
        ring->head = (ring->head + 1u) % ring->cap;
        ring->used++;
        written++;
    }
    return written;
}

size_t xit_ring_read(struct xit_stream_ring *ring, uint8_t *dst, size_t cap)
{
    size_t read_bytes = 0u;

    if (ring->buf == NULL || dst == NULL) {
        return 0u;
    }
    while (read_bytes < cap && ring->used != 0u) {
        dst[read_bytes] = ring->buf[ring->tail];
        ring->tail = (ring->tail + 1u) % ring->cap;
        ring->used--;
        read_bytes++;
    }
    return read_bytes;
}

size_t xit_ring_used(const struct xit_stream_ring *ring)
{
    return (ring != NULL) ? ring->used : 0u;
}

size_t xit_ring_free(const struct xit_stream_ring *ring)
{
    if (ring == NULL) {
        return 0u;
    }
    return ring->cap - ring->used;
}
