/* xit_device.h - device state, command transport contract and the one-in-flight
 * command engine.
 *
 * This layer owns PROTOCOL state (sequence allocation, retry policy, validation),
 * not USB mechanics. The backend owns only transfers [RA 4.1, RA X1].
 *
 * Contract:
 *  - exactly one command may be in flight; a reentrant call returns XIT_ERR_BUSY;
 *  - the object is NOT thread-safe; the owner (runner) serialises access and the
 *    core takes no locks [RA 4.1 principle 4];
 *  - no allocation: every buffer is caller-owned [RA 4.1 principle 3];
 *  - errors are return values [RA 4.1 principle 6];
 *  - a response payload is copied into the caller's buffer; there is no borrow
 *    that outlives the call.
 */
#ifndef XIT_DEVICE_H
#define XIT_DEVICE_H

#include <stddef.h>
#include <stdint.h>

#include "xit/xit_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Synchronous command transport. Implemented by the libusb backend, the fake
 * backend and (later) the ESP-IDF backend.
 *
 * All callbacks return an xit_status value (0 or negative). bulk_in must set
 * *actual to the number of bytes received; a zero-length IN transfer is legal
 * (a missing response) and must be reported as XIT_OK with *actual == 0.
 * delay_ms may be NULL. */
struct xit_cmd_transport {
    void *ctx;
    int (*open)(void *ctx);
    void (*close)(void *ctx);
    int (*bulk_out)(void *ctx, uint8_t ep, const void *data, size_t len,
                    uint32_t timeout_ms);
    int (*bulk_in)(void *ctx, uint8_t ep, void *data, size_t cap,
                   size_t *actual, uint32_t timeout_ms);
    void (*delay_ms)(void *ctx, uint32_t ms);
};

struct xit_device_config {
    uint8_t initial_seq;         /* first sequence byte to use; 0 is the capture */
    uint8_t max_retries;         /* retries per command; default 1, 0 disables  */
    uint32_t command_timeout_ms; /* default XIT_DEFAULT_CMD_TIMEOUT_MS          */
};

/* [PROBE-READS] Optional observation hooks around the one 18-byte 0x03c0
 * terrestrial tune write.
 *
 * The hook pair exists because that write lives inside the core tune body, and
 * the probe must bracket it with 0xF424 reads at the exact wire position - a
 * caller cannot do that from outside the tune. Both pointers are NULL unless a
 * caller installs them; with NULL the tune body is unchanged, frame for frame.
 *
 * `before` runs immediately before the 18-byte write, `after` immediately after
 * it completes successfully. Either pointer may be NULL. The hooks may issue
 * commands through `dev` (the probe does); they must not recurse into a tune.
 * The struct is caller-owned and must outlive the device. */
struct xit_device;
struct xit_tune_probe {
    void (*before_tune_write)(void *ctx, struct xit_device *dev);
    void (*after_tune_write)(void *ctx, struct xit_device *dev);
    void *ctx;
};

struct xit_device {
    const struct xit_cmd_transport *io;
    uint8_t next_seq;   /* sequence byte for the next command   */
    uint8_t max_retries;
    uint8_t last_status;/* status byte of the last XIT_ERR_STATUS */
    uint8_t opened;
    uint8_t in_flight;
    uint8_t empty_response; /* last IN transfer was zero-length */
    uint32_t timeout_ms;
    uint32_t commands;  /* commands that completed successfully */
    uint32_t retries;   /* retry attempts performed           */
    /* [CCP-5] Refusal diagnostic: the raw IN frame of the most recent command
     * that returned XIT_ERR_STATUS (zero bytes beyond last_response_len are
     * undefined and are never exposed). Cleared at the start of every command
     * exchange, so a non-zero length always describes the exchange that just
     * failed. Additive; no wire behaviour depends on it. */
    uint8_t last_response[XIT_FRAME_MAX];
    size_t last_response_len;
    /* [CCP-12] Band of the most recent tune: 0 = XIT_BAND_ISDBT (terrestrial,
     * the init default), 1 = XIT_BAND_ISDBS (satellite). The two block-onward
     * tune bodies record it; xit_lock_poll_once() uses it to pick the captured
     * poll window selector (0x60 terrestrial / 0xa0 satellite). The enum lives
     * in xit_tune.h, which includes this header, so the field carries the enum
     * value as a byte. Additive: no tune-path wire byte depends on it. */
    uint8_t last_tune_band;
    /* [PROBE-READS] Optional tune-write observation hooks; NULL on every
     * pre-existing path. Additive: the tune body calls them only when non-NULL,
     * and no wire byte depends on the field. */
    const struct xit_tune_probe *tune_probe;
    /* [FIX1] Settle delay between the 18-byte 0x2b tune write and the
     * postamble, applied by both terrestrial tune bodies (cold and warm). Zero
     * is the pre-FIX1 behaviour: the body makes no delay call at all, so no
     * transport hook is reached and the wire sequence is unchanged. The value
     * is stored by xit_tune_set_postamble_delay_ms(); it is not a wire byte. */
    uint32_t tune_postamble_delay_ms;
    /* [SATPROBE] 1 = the satellite script uses the vendor's wait placement:
     * 11 ms after the frequency burst step and 51 ms before the 03cc 08 00
     * close, with the ordinary postamble settle suppressed. 0 is the
     * pre-SATPROBE satellite timing: no script waits and the ordinary postamble
     * settle. Frame bytes and order are identical either way; only the delays
     * differ. Stored by xit_tune_set_sat_vendor_waits(); no wire byte depends
     * on it.
     * [FIX8] xit_device_init() now defaults this to 1. The vendor placement is
     * the product behaviour for every satellite tune (runner, FFI/server and
     * scan) and no product caller touches the setter; only the satprobe bench
     * tool still selects 0 to reproduce the old timing. */
    uint8_t tune_sat_vendor_waits;
};

/* Binds a transport. Calls io->open() when present. cfg may be NULL for defaults.
 * Returns XIT_OK, XIT_ERR_ARG or whatever io->open() returned. */
int xit_device_init(struct xit_device *dev, const struct xit_cmd_transport *io,
                    const struct xit_device_config *cfg);

/* [PROBE-READS] Installs (or clears, with NULL) the tune-write observation hooks.
 * Purely additive: it stores the pointer and sends no frame. Returns XIT_ERR_ARG
 * for a NULL dev. The struct must outlive the device. */
int xit_device_set_tune_probe(struct xit_device *dev,
                              const struct xit_tune_probe *probe);

/* Calls io->close() when present and clears the object. Safe on a NULL pointer. */
void xit_device_fini(struct xit_device *dev);

/* Builds an OUT frame with the device's next sequence byte, performs one
 * request/response exchange and validates length, checksum, sequence and status.
 *
 * Retry policy [RA 4.3.3, IMPLEMENTATION-NOTES section 10]: retry only on a
 * transport timeout or a zero-length IN, with the next sequence byte, up to
 * max_retries times. A bad length/checksum, a wrong sequence and a non-zero
 * status are never retried.
 *
 * On success the response payload (data_len bytes) is copied into `data` when
 * `data` is non-NULL; `data` may be NULL to discard the payload. `*data_len`
 * always receives the payload length when `data_len` is non-NULL. If the payload
 * does not fit, XIT_ERR_SPACE is returned and `*data_len` still reports the size.
 *
 * Returns XIT_OK or a negative xit_status. XIT_ERR_STATUS means the device said
 * no; the byte is in dev->last_status and the raw frame is available through
 * xit_device_last_response() [CCP-5]. */
int xit_device_cmd(struct xit_device *dev, uint8_t cmd, const uint8_t *args,
                   size_t args_len, uint8_t *data, size_t data_cap,
                   size_t *data_len);

/* Sends an already-built frame verbatim (exact replay) and validates the response.
 * The sequence byte in frame[3] is used as-is and the device's next sequence is set
 * to frame[3]+1 on completion. No retries: exact replay must not invent commands.
 * The whole raw response frame is copied into `resp` (up to resp_cap) and its length
 * is written to `*resp_len`; `resp` may be NULL.
 * Returns XIT_OK or a negative xit_status. */
int xit_device_exec_raw(struct xit_device *dev, const uint8_t *frame,
                        size_t frame_len, uint8_t *resp, size_t resp_cap,
                        size_t *resp_len);

/* [CCP-5] The raw response frame retained when the last command exchange was
 * refused with XIT_ERR_STATUS, or NULL when no frame is retained.
 *
 * The bytes are exactly what the command IN endpoint delivered (capture layout:
 * [len][seq][status][payload...][cs_hi][cs_lo]); `*len` receives their count.
 * The retention lives in this command engine, which every backend (libusb, fake,
 * any later one) funnels through, so it is backend-independent by construction.
 * A transport failure (timeout, short/zero-length IN, bad length/checksum/seq)
 * keeps nothing, and every command call on an open device clears the previous
 * frame first, so a non-NULL return always belongs to the call that just failed.
 * Purely additive diagnostics: no retry decision, error code or wire byte
 * depends on it.
 *
 * The pointer is borrowed from the device object; it stays valid until the next
 * command exchange or xit_device_fini(). len may be NULL. */
const uint8_t *xit_device_last_response(const struct xit_device *dev,
                                        size_t *len);

/* Sleeps via the transport's delay hook when it has one; otherwise returns
 * XIT_ERR_UNSUPPORTED without touching any clock (the core has no time source). */
int xit_device_delay(struct xit_device *dev, uint32_t ms);

#ifdef __cplusplus
}
#endif

#endif /* XIT_DEVICE_H */
