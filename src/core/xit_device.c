/* xit_device.c - command engine: one command in flight, sequence allocation,
 * validation and the (narrow) retry policy.
 *
 * Nothing here touches USB, time, memory allocation or locks: the transport
 * callbacks do the I/O and the caller owns every buffer.
 */
#include "xit/xit_device.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "xit/xit_checksum.h"
#include "xit/xit_config.h"
#include "xit/xit_frame.h"
#include "xit/xit_log.h"
#include "xit/xit_protocol.h"

/* True when the last failure may be retried: a transport timeout, or an IN
 * transfer that completed with zero bytes (the capture shows the host retrying
 * the same command with the next sequence in that case [A 3.3]).
 * A bad length/checksum, a wrong sequence and a non-zero status are terminal. */
static int retryable(const struct xit_device *dev, int rc)
{
    if (rc == XIT_ERR_TIMEOUT) {
        return 1;
    }
    if (rc == XIT_ERR_SHORT && dev->empty_response != 0u) {
        return 1;
    }
    return 0;
}

/* One OUT transfer plus one IN transfer, fully validated.
 * Returns XIT_OK only for a well-formed frame with the expected sequence byte and
 * a zero status byte. */
static int transact(struct xit_device *dev, const uint8_t *out, size_t out_len,
                    uint8_t *resp, size_t resp_cap, size_t *resp_len,
                    uint8_t seq)
{
    size_t actual = 0u;
    int rc;

    dev->empty_response = 0u;
    /* [CCP-5] A retained refusal frame describes exactly one exchange. Clear it
     * here, at the start of every attempt, so a later success or a transport
     * failure can never leave an older frame visible. */
    dev->last_response_len = 0u;

    rc = dev->io->bulk_out(dev->io->ctx, XIT_EP_CMD_OUT, out, out_len,
                           dev->timeout_ms);
    if (rc != XIT_OK) {
        return rc;
    }

    rc = dev->io->bulk_in(dev->io->ctx, XIT_EP_CMD_IN, resp, resp_cap, &actual,
                          dev->timeout_ms);
    if (rc != XIT_OK) {
        return rc;
    }
    if (actual == 0u) {
        /* A zero-length IN is a legal "no response" event, not a broken frame. */
        dev->empty_response = 1u;
        return XIT_ERR_SHORT;
    }
    if (actual < XIT_FRAME_MIN) {
        return XIT_ERR_SHORT;
    }
    if (!xit_frame_length_ok(resp, actual)) {
        xit_log_event(XIT_LOG_ERROR, XIT_ERR_LENGTH, (int)actual);
        return XIT_ERR_LENGTH;
    }
    if (!xit_checksum_verify(resp, actual)) {
        xit_log_event(XIT_LOG_ERROR, XIT_ERR_CHECKSUM, (int)actual);
        return XIT_ERR_CHECKSUM;
    }
    if (resp[XIT_IN_OFF_SEQ] != seq) {
        return XIT_ERR_SEQ;
    }
    if (resp[XIT_IN_OFF_STATUS] != 0u) {
        dev->last_status = resp[XIT_IN_OFF_STATUS];
        /* [CCP-5] Keep the refusal frame verbatim for diagnostics. The buffer is
         * a fixed member of the device object; a frame that somehow exceeds it
         * is simply not retained (no truncation that could be mistaken for the
         * real frame). */
        if (actual <= sizeof(dev->last_response)) {
            (void)memcpy(dev->last_response, resp, actual);
            dev->last_response_len = actual;
        }
        return XIT_ERR_STATUS;
    }

    *resp_len = actual;
    return XIT_OK;
}

static int copy_payload(const struct xit_response *r, uint8_t *data,
                        size_t data_cap, size_t *data_len)
{
    if (data_len != NULL) {
        *data_len = r->data_len;
    }
    if (data == NULL) {
        return XIT_OK; /* caller only wanted the length */
    }
    if (r->data_len > data_cap) {
        return XIT_ERR_SPACE;
    }
    if (r->data_len != 0u) {
        (void)memcpy(data, r->data, r->data_len);
    }
    return XIT_OK;
}

int xit_device_init(struct xit_device *dev, const struct xit_cmd_transport *io,
                    const struct xit_device_config *cfg)
{
    int rc;

    if (dev == NULL || io == NULL) {
        return XIT_ERR_ARG;
    }
    if (io->bulk_out == NULL || io->bulk_in == NULL) {
        return XIT_ERR_ARG;
    }

    (void)memset(dev, 0, sizeof(*dev));
    /* [CCP-12] Zero is XIT_BAND_ISDBT: a device that has not been tuned polls
     * with the terrestrial selector, exactly the pre-CCP-12 behaviour. The tune
     * bodies overwrite this when they run; the memset above already guarantees
     * the value, the explicit store documents the contract. */
    dev->last_tune_band = 0u;
    /* [FIX8] The vendor's satellite wait placement is the product default: 11 ms
     * after the frequency burst and 51 ms before the 03cc 08 00 close, with no
     * 55 ms post-close settle. The satprobe bench tool overrides it to 0 to
     * reproduce the old timing; no product path calls the setter. */
    dev->tune_sat_vendor_waits = 1u;
    dev->io = io;
    dev->next_seq = (cfg != NULL) ? cfg->initial_seq : 0u;
    dev->max_retries =
        (cfg != NULL) ? cfg->max_retries : (uint8_t)XIT_DEFAULT_MAX_RETRIES;
    dev->timeout_ms = (cfg != NULL && cfg->command_timeout_ms != 0u)
                          ? cfg->command_timeout_ms
                          : (uint32_t)XIT_DEFAULT_CMD_TIMEOUT_MS;

    if (io->open != NULL) {
        rc = io->open(io->ctx);
        if (rc != XIT_OK) {
            dev->io = NULL;
            return rc;
        }
    }
    dev->opened = 1u;
    return XIT_OK;
}

int xit_device_set_tune_probe(struct xit_device *dev,
                              const struct xit_tune_probe *probe)
{
    if (dev == NULL) {
        return XIT_ERR_ARG;
    }
    dev->tune_probe = probe;
    return XIT_OK;
}

void xit_device_fini(struct xit_device *dev)
{
    if (dev == NULL) {
        return;
    }
    if (dev->opened != 0u && dev->io != NULL && dev->io->close != NULL) {
        dev->io->close(dev->io->ctx);
    }
    (void)memset(dev, 0, sizeof(*dev));
}

int xit_device_cmd(struct xit_device *dev, uint8_t cmd, const uint8_t *args,
                   size_t args_len, uint8_t *data, size_t data_cap,
                   size_t *data_len)
{
    uint8_t out[XIT_FRAME_MAX];
    uint8_t resp[XIT_FRAME_MAX];
    struct xit_response parsed;
    uint8_t attempts = 0u;
    size_t resp_len = 0u;
    int rc = XIT_OK;

    if (data_len != NULL) {
        *data_len = 0u;
    }
    if (dev == NULL || dev->io == NULL || dev->opened == 0u) {
        return XIT_ERR_ARG;
    }
    /* [CCP-5] Any attempted command invalidates the previous refusal frame, so a
     * frame retained below always belongs to this call. */
    dev->last_response_len = 0u;
    if (dev->in_flight != 0u) {
        return XIT_ERR_BUSY;
    }

    dev->in_flight = 1u;
    for (;;) {
        size_t out_len =
            xit_frame_build(out, sizeof(out), cmd, dev->next_seq, args, args_len);

        if (out_len == 0u) {
            rc = XIT_ERR_ARG;
            break;
        }

        xit_log_event(XIT_LOG_CMD, (int)cmd, (int)attempts);
        rc = transact(dev, out, out_len, resp, sizeof(resp), &resp_len, out[3]);

        /* The sequence counter tracks what was actually sent, including a failed
         * attempt: the capture shows the retry using the NEXT sequence byte. */
        dev->next_seq = (uint8_t)(out[XIT_OUT_OFF_SEQ] + 1u);

        if (rc == XIT_OK) {
            break;
        }
        if (retryable(dev, rc) == 0 || attempts >= dev->max_retries) {
            break;
        }
        attempts = (uint8_t)(attempts + 1u);
        dev->retries++;
        xit_log_event(XIT_LOG_RETRY, rc, (int)dev->next_seq);
    }
    dev->in_flight = 0u;

    if (rc != XIT_OK) {
        xit_log_event(XIT_LOG_ERROR, rc, (int)cmd);
        return rc;
    }

    dev->commands++;
    rc = xit_response_parse(resp, resp_len, &parsed);
    if (rc != XIT_OK) {
        return rc;
    }
    return copy_payload(&parsed, data, data_cap, data_len);
}

int xit_device_exec_raw(struct xit_device *dev, const uint8_t *frame,
                        size_t frame_len, uint8_t *resp, size_t resp_cap,
                        size_t *resp_len)
{
    uint8_t in[XIT_FRAME_MAX];
    size_t in_len = 0u;
    int rc;

    if (resp_len != NULL) {
        *resp_len = 0u;
    }
    if (dev == NULL || dev->io == NULL || frame == NULL || dev->opened == 0u) {
        return XIT_ERR_ARG;
    }
    /* [CCP-5] An attempted exact replay invalidates the previous refusal frame. */
    dev->last_response_len = 0u;
    if (dev->in_flight != 0u) {
        return XIT_ERR_BUSY;
    }
    /* Never put a malformed frame on the wire. */
    if (frame_len < (XIT_FRAME_HDR + XIT_FRAME_CS)) {
        return XIT_ERR_LENGTH;
    }
    if (!xit_frame_length_ok(frame, frame_len)) {
        return XIT_ERR_LENGTH;
    }
    if (!xit_checksum_verify(frame, frame_len)) {
        return XIT_ERR_CHECKSUM;
    }

    dev->in_flight = 1u;
    rc = transact(dev, frame, frame_len, in, sizeof(in), &in_len,
                  frame[XIT_OUT_OFF_SEQ]);
    dev->next_seq = (uint8_t)(frame[XIT_OUT_OFF_SEQ] + 1u);
    dev->in_flight = 0u;

    if (rc != XIT_OK) {
        xit_log_event(XIT_LOG_ERROR, rc, (int)frame[XIT_OUT_OFF_CMD]);
        return rc;
    }

    dev->commands++;
    if (resp_len != NULL) {
        *resp_len = in_len;
    }
    if (resp != NULL && in_len != 0u) {
        if (in_len > resp_cap) {
            return XIT_ERR_SPACE;
        }
        (void)memcpy(resp, in, in_len);
    }
    return XIT_OK;
}

const uint8_t *xit_device_last_response(const struct xit_device *dev,
                                        size_t *len)
{
    if (len != NULL) {
        *len = 0u;
    }
    if (dev == NULL || dev->last_response_len == 0u) {
        return NULL;
    }
    if (len != NULL) {
        *len = dev->last_response_len;
    }
    return dev->last_response;
}

int xit_device_delay(struct xit_device *dev, uint32_t ms)
{
    if (dev == NULL || dev->io == NULL || dev->io->delay_ms == NULL) {
        return XIT_ERR_UNSUPPORTED;
    }
    dev->io->delay_ms(dev->io->ctx, ms);
    return XIT_OK;
}
