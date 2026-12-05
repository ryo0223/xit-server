/* xit_checksum.c - 16-bit frame checksum, [A 3.2], [A App A].
 *
 * Transcribed semantics: plain modulo-2^16 sum of big-endian word pairs over
 * bytes 1..len-3, odd tail padded with 0x00, stored value = 0xFFFF - sum.
 * The reference implementation of analysis Appendix A is transcribed separately in
 * tests/test_checksum.c (oracle) and is NOT used by production code.
 */
#include "xit/xit_checksum.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

uint16_t xit_checksum(const uint8_t *frame, size_t frame_len)
{
    uint16_t sum = 0u;
    size_t end;
    size_t i;

    /* A frame shorter than 3 bytes has no checksum field at all. */
    if (frame == NULL || frame_len < 3u) {
        return 0u;
    }

    /* Bytes 1 .. frame_len-3 participate; the two checksum bytes are excluded. */
    end = frame_len - 2u;

    for (i = 1u; i < end; i += 2u) {
        uint16_t w = (uint16_t)((uint16_t)frame[i] << 8);

        if (i + 1u < end) {
            w = (uint16_t)(w | (uint16_t)frame[i + 1u]);
        }
        sum = (uint16_t)(sum + w);
    }

    return (uint16_t)(0xFFFFu - sum);
}

bool xit_checksum_verify(const uint8_t *frame, size_t frame_len)
{
    uint16_t want;
    uint16_t got;

    if (frame == NULL || frame_len < 3u) {
        return false;
    }
    want = xit_checksum(frame, frame_len);
    got = (uint16_t)(((uint16_t)frame[frame_len - 2u] << 8) |
                     (uint16_t)frame[frame_len - 1u]);
    return got == want;
}
