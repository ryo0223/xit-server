/* xit_frame.h - frame builder, validator and response parser.
 *
 * Wire layouts (capture layout, see docs/IMPLEMENTATION-NOTES.md section 1):
 *   OUT [len][0x00][cmd][seq][args...][cs_hi][cs_lo]   len = total - 1
 *   IN  [len][seq][status][payload...][cs_hi][cs_lo]   len = total - 1
 *
 * Ownership: the caller owns every buffer. The builder writes into the caller's
 * `out`; the parser returns a borrowed view into the caller's `in` buffer that is
 * valid only while `in` is alive and unmodified. The core never allocates.
 */
#ifndef XIT_FRAME_H
#define XIT_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A parsed IN frame. `data` points into the caller's input buffer. */
struct xit_response {
    uint8_t seq;
    uint8_t status;
    const uint8_t *data;
    size_t data_len;
};

/* Builds an OUT frame in `out` (capacity out_cap) from cmd, seq and args.
 * Writes out[0] = total-1, out[1] = 0x00, out[2] = cmd, out[3] = seq, copies args
 * at out[4], appends the big-endian checksum.
 * `args` may be NULL when args_len == 0.
 * Returns the total frame length in bytes, or 0 when out_cap is too small, when
 * args_len exceeds XIT_ARGS_MAX, or when args is NULL with args_len > 0. */
size_t xit_frame_build(uint8_t *out, size_t out_cap, uint8_t cmd, uint8_t seq,
                       const uint8_t *args, size_t args_len);

/* True when frame_len is a legal frame size for this protocol and
 * frame[0] == frame_len - 1. Accepts the 5-byte payload-less response form.
 * Does not check the checksum. */
bool xit_frame_length_ok(const uint8_t *frame, size_t frame_len);

/* True when xit_frame_length_ok() holds and the stored checksum matches. */
bool xit_frame_checksum_ok(const uint8_t *frame, size_t frame_len);

/* Parses an IN frame. Requires in_len >= 5, in[0] == in_len-1 and a valid
 * checksum. On success fills *out with seq, status and a borrowed payload view.
 * Returns XIT_OK, XIT_ERR_ARG (NULL pointers / NULL out), XIT_ERR_SHORT
 * (in_len < 5), XIT_ERR_LENGTH or XIT_ERR_CHECKSUM. */
int xit_response_parse(const uint8_t *in, size_t in_len, struct xit_response *out);

#ifdef __cplusplus
}
#endif

#endif /* XIT_FRAME_H */
