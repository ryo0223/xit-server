/* xit_libusb.h - Linux libusb backend (userspace, no kernel module).
 *
 * Only this directory includes libusb headers; nothing above it does
 * (REVIEW-ARCH 4.2). The backend implements the two transports the core expects:
 *
 *   - synchronous command transport (bulk_out/bulk_in with a timeout);
 *   - asynchronous stream transport (a URB chain on EP 0x84 with a sink callback).
 *
 * Threading model for Step 1: the backend is driven from the caller's thread. The
 * runner calls xit_libusb_pump() in its main loop, which calls
 * libusb_handle_events(); completion callbacks (and therefore the TS sink) run
 * inside that call, on the same thread that owns the device object. That removes
 * the cross-thread handoff, so this file needs no locking and the core needs none
 * either. A later version may move the event loop onto its own thread, at which
 * point the runner (not the core) must supply the mutex.
 */
#ifndef XIT_LIBUSB_H
#define XIT_LIBUSB_H

#include <stddef.h>
#include <stdint.h>

#include "xit/xit_config.h"
#include "xit/xit_device.h"
#include "xit/xit_stream.h"

#ifdef __cplusplus
extern "C" {
#endif

#define XIT_LIBUSB_MAX_URBS 8u

struct xit_libusb_urb {
    void *transfer; /* libusb_transfer *, intentionally opaque here */
    uint8_t *buffer;
    size_t size;
};

struct xit_libusb {
    void *context;
    void *handle;
    uint8_t claimed;
    uint8_t disconnected;
    uint8_t stopping;
    uint8_t stream_started;
    int last_error;
    char error_text[192];
    struct xit_cmd_transport cmd;
    struct xit_stream_transport stream;
    struct xit_libusb_urb urbs[XIT_LIBUSB_MAX_URBS];
    uint32_t urb_count;
    uint32_t urb_size;
    uint32_t active_urbs;
    uint32_t completed;
    uint32_t short_transfers;
    xit_ts_sink_fn sink;
    void *sink_ctx;
};

/* Creates the libusb context. Returns XIT_OK or a negative status. */
int xit_libusb_init(struct xit_libusb *h);

/* Releases the interface, closes the device and destroys the context. Safe to
 * call twice. */
void xit_libusb_shutdown(struct xit_libusb *h);

/* Transport vtables; the command one opens the device by VID/PID. */
const struct xit_cmd_transport *xit_libusb_cmd_transport(struct xit_libusb *h);
const struct xit_stream_transport *xit_libusb_stream_transport(
    struct xit_libusb *h);

/* Processes pending libusb events for at most timeout_ms. Must be called from the
 * thread that owns the object (see the threading model above). */
int xit_libusb_pump(struct xit_libusb *h, uint32_t timeout_ms);

/* Last error text, or "" when there was none. */
const char *xit_libusb_error(const struct xit_libusb *h);

#ifdef __cplusplus
}
#endif

#endif /* XIT_LIBUSB_H */
