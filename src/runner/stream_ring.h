/* stream_ring.h - bounded byte ring between the stream sink and the writer.
 *
 * NOT thread-safe: Step 1's runner drains the ring on the same thread that pumps
 * the backend (the libusb backend is driven from the main loop, so the sink runs
 * there too). If a future version moves the backend onto its own thread, the
 * runner must add the mutex; the core must not grow one.
 */
#ifndef XIT_STREAM_RING_H
#define XIT_STREAM_RING_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct xit_stream_ring {
    uint8_t *buf;
    size_t cap;
    size_t head; /* next byte to write */
    size_t tail; /* next byte to read  */
    size_t used;
};

void xit_ring_init(struct xit_stream_ring *ring, uint8_t *buf, size_t cap);

/* Copies as much as fits; returns the number of bytes written. */
size_t xit_ring_write(struct xit_stream_ring *ring, const uint8_t *data,
                      size_t len);

/* Copies at most cap bytes out; returns the number of bytes read. */
size_t xit_ring_read(struct xit_stream_ring *ring, uint8_t *dst, size_t cap);

size_t xit_ring_used(const struct xit_stream_ring *ring);
size_t xit_ring_free(const struct xit_stream_ring *ring);

#ifdef __cplusplus
}
#endif

#endif /* XIT_STREAM_RING_H */
