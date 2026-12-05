/* xit_frame.c - frame builder, validator and IN-frame parser.
 *
 * Layouts and ownership rules: see xit_frame.h and docs/IMPLEMENTATION-NOTES.md
 * section 1. The core never allocates and never copies the response payload.
 */
#include "xit/xit_frame.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "xit/xit_checksum.h"
#include "xit/xit_config.h"
#include "xit/xit_protocol.h"

/* Total bytes a frame of args_len argument bytes occupies. */
static size_t frame_total(size_t args_len)
{
    return XIT_FRAME_HDR + args_len + XIT_FRAME_CS;
}

size_t xit_frame_build(uint8_t *out, size_t out_cap, uint8_t cmd, uint8_t seq,
                       const uint8_t *args, size_t args_len)
{
    size_t total;
    uint16_t cs;

    if (out == NULL) {
        return 0u;
    }
    if (args == NULL && args_len != 0u) {
        return 0u;
    }
    if (args_len > XIT_ARGS_MAX) {
        return 0u;
    }
    total = frame_total(args_len);
    /* 256 is the hard ceiling implied by the one-byte length field. */
    if (total > XIT_FRAME_MAX || total > out_cap || total > 256u) {
        return 0u;
    }

    out[0] = (uint8_t)(total - 1u);
    out[1] = XIT_OUT_RESERVED;
    out[2] = cmd;
    out[3] = seq;
    if (args_len != 0u) {
        (void)memcpy(&out[XIT_OUT_OFF_ARGS], args, args_len);
    }

    /* xit_checksum() reads bytes 1..total-3 only, so the length byte and the
     * (not yet written) checksum bytes cannot influence the result. */
    cs = xit_checksum(out, total);
    out[total - 2u] = (uint8_t)(cs >> 8);
    out[total - 1u] = (uint8_t)(cs & 0xFFu);
    return total;
}

bool xit_frame_length_ok(const uint8_t *frame, size_t frame_len)
{
    if (frame == NULL) {
        return false;
    }
    if (frame_len < XIT_FRAME_MIN || frame_len > 256u) {
        return false;
    }
    return frame[0] == (uint8_t)(frame_len - 1u);
}

bool xit_frame_checksum_ok(const uint8_t *frame, size_t frame_len)
{
    if (!xit_frame_length_ok(frame, frame_len)) {
        return false;
    }
    return xit_checksum_verify(frame, frame_len);
}

int xit_response_parse(const uint8_t *in, size_t in_len, struct xit_response *out)
{
    if (in == NULL || out == NULL) {
        return XIT_ERR_ARG;
    }
    if (in_len < XIT_FRAME_MIN) {
        return XIT_ERR_SHORT;
    }
    if (!xit_frame_length_ok(in, in_len)) {
        return XIT_ERR_LENGTH;
    }
    if (!xit_checksum_verify(in, in_len)) {
        return XIT_ERR_CHECKSUM;
    }

    out->seq = in[XIT_IN_OFF_SEQ];
    out->status = in[XIT_IN_OFF_STATUS];
    /* Borrowed view: valid while `in` is alive and unmodified. A zero-length
     * payload still yields a pointer into the caller's buffer, never NULL. */
    out->data = &in[XIT_IN_OFF_DATA];
    /* total = 1 len + 1 seq + 1 status + payload + 2 checksum  =>  payload = n-5 */
    out->data_len = in_len - XIT_FRAME_MIN;
    return XIT_OK;
}
