/* xit_checksum.h - the XIT-SQR100 frame checksum.
 *
 * Algorithm, [A 3.2] and [A App A]: a plain 16-bit modulo-2^16 sum of big-endian
 * 16-bit words over bytes 1 .. frame_len-3 (everything except the length byte and
 * the two checksum bytes), an odd trailing byte padded with 0x00, and the stored
 * value is 0xFFFF - sum, big-endian at frame[frame_len-2 .. frame_len-1].
 *
 * It is NOT an internet checksum (no end-around carry) and NOT CRC-16 [A 3.2].
 * Equivalent invariant: sum_words + stored_checksum == 0xFFFF (mod 0x10000).
 */
#ifndef XIT_CHECKSUM_H
#define XIT_CHECKSUM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Computes the 16-bit checksum for a frame of frame_len bytes.
 * frame_len must be >= 3 (at least one length byte plus the two checksum bytes),
 * otherwise 0 is returned; callers validate the frame with xit_frame_* first.
 * Does not read frame[0] and does not require the checksum bytes to be correct. */
uint16_t xit_checksum(const uint8_t *frame, size_t frame_len);

/* True when frame[frame_len-2..frame_len-1] equals xit_checksum(frame, frame_len)
 * and frame_len >= 3. Does not validate the length byte; use
 * xit_frame_checksum_ok() for the full check. */
bool xit_checksum_verify(const uint8_t *frame, size_t frame_len);

#ifdef __cplusplus
}
#endif

#endif /* XIT_CHECKSUM_H */
