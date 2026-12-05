/* xit_libusb.c - Linux userspace backend over libusb-1.0.
 *
 * Command channel: synchronous bulk transfers on EP 0x02 / 0x81, exactly as the
 * capture shows (no vendor control requests, no SET_INTERFACE, [A 2]).
 * Stream channel: a chain of libusb_transfer objects on EP 0x84 whose completions
 * run the core's sink and are resubmitted until stop.
 *
 * Written but not executed in this environment: this machine has no libusb-1.0
 * development files and no tuner hardware. See REPORT-STEP1.md.
 */
#define _POSIX_C_SOURCE 200809L

#include "xit_libusb.h"

#include <errno.h>
#include <libusb.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "xit/xit_config.h"
#include "xit/xit_protocol.h"

#define XIT_LIBUSB_CMD_TIMEOUT_MS 250u

static void set_error(struct xit_libusb *h, int status, const char *what)
{
    h->last_error = status;
    if (what != NULL) {
        size_t i = 0;

        while (what[i] != '\0' && i + 1u < sizeof(h->error_text)) {
            h->error_text[i] = what[i];
            i++;
        }
        h->error_text[i] = '\0';
    }
}

static int map_libusb_status(int rc)
{
    switch (rc) {
    case LIBUSB_SUCCESS:
        return XIT_OK;
    case LIBUSB_ERROR_TIMEOUT:
        return XIT_ERR_TIMEOUT;
    case LIBUSB_ERROR_NO_DEVICE:
        return XIT_ERR_DISCONNECTED;
    case LIBUSB_ERROR_BUSY:
        return XIT_ERR_BUSY;
    case LIBUSB_ERROR_NO_MEM:
        return XIT_ERR_NOMEM;
    case LIBUSB_ERROR_IO:
    case LIBUSB_ERROR_PIPE:
    case LIBUSB_ERROR_OVERFLOW:
    case LIBUSB_ERROR_INVALID_PARAM:
    case LIBUSB_ERROR_ACCESS:
    case LIBUSB_ERROR_NOT_FOUND:
    case LIBUSB_ERROR_INTERRUPTED:
    case LIBUSB_ERROR_NOT_SUPPORTED:
    case LIBUSB_ERROR_OTHER:
    default:
        return XIT_ERR_IO;
    }
}

/* [FIX2D] Monotonic milliseconds, for the stop's reap deadline. The old loop
 * counted 10 ms per iteration regardless of how long the event call really
 * took, so the "2 s" bound was neither a wall-clock bound nor a lower one. */
static uint64_t now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static void sleep_ms(uint32_t ms)
{
    struct timespec req;
    struct timespec rem;

    req.tv_sec = (time_t)(ms / 1000u);
    req.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&req, &rem) != 0 && errno == EINTR) {
        req = rem;
    }
}

/* --- command transport ----------------------------------------------------- */

static int lb_open(void *ctx)
{
    struct xit_libusb *h = (struct xit_libusb *)ctx;
    libusb_device_handle *handle = NULL;
    int rc;

    if (h == NULL) {
        return XIT_ERR_ARG;
    }
    if (h->context == NULL) {
        rc = xit_libusb_init(h);
        if (rc != XIT_OK) {
            return rc;
        }
    }
    if (h->handle != NULL) {
        return XIT_OK; /* already open */
    }

    handle = libusb_open_device_with_vid_pid((libusb_context *)h->context,
                                             XIT_USB_VID, XIT_USB_PID);
    if (handle == NULL) {
        set_error(h, XIT_ERR_DISCONNECTED,
                  "no device with VID:PID 06b8:106b (is it plugged in, and is the "
                  "kernel driver detached?)");
        return XIT_ERR_DISCONNECTED;
    }
    h->handle = handle;

    rc = libusb_set_configuration(handle, 1);
    if (rc != LIBUSB_SUCCESS && rc != LIBUSB_ERROR_BUSY) {
        set_error(h, map_libusb_status(rc), "libusb_set_configuration(1) failed");
        return map_libusb_status(rc);
    }
    rc = libusb_claim_interface(handle, 0);
    if (rc != LIBUSB_SUCCESS) {
        set_error(h, map_libusb_status(rc), "libusb_claim_interface(0) failed");
        return map_libusb_status(rc);
    }
    h->claimed = 1u;
    h->disconnected = 0u;
    return XIT_OK;
}

static void lb_close(void *ctx)
{
    struct xit_libusb *h = (struct xit_libusb *)ctx;

    if (h == NULL || h->handle == NULL) {
        return;
    }
    if (h->claimed != 0u) {
        (void)libusb_release_interface((libusb_device_handle *)h->handle, 0);
        h->claimed = 0u;
    }
    libusb_close((libusb_device_handle *)h->handle);
    h->handle = NULL;
}

static int lb_bulk_out(void *ctx, uint8_t ep, const void *data, size_t len,
                       uint32_t timeout_ms)
{
    struct xit_libusb *h = (struct xit_libusb *)ctx;
    int transferred = 0;
    int rc;

    if (h == NULL || h->handle == NULL || data == NULL) {
        return XIT_ERR_ARG;
    }
    rc = libusb_bulk_transfer((libusb_device_handle *)h->handle, ep,
                              (unsigned char *)data, (int)len, &transferred,
                              (unsigned int)timeout_ms);
    if (rc != LIBUSB_SUCCESS) {
        if (rc == LIBUSB_ERROR_NO_DEVICE) {
            h->disconnected = 1u;
        }
        set_error(h, map_libusb_status(rc), "bulk OUT failed");
        return map_libusb_status(rc);
    }
    if ((size_t)transferred != len) {
        set_error(h, XIT_ERR_SHORT, "bulk OUT was short");
        return XIT_ERR_SHORT;
    }
    return XIT_OK;
}

static int lb_bulk_in(void *ctx, uint8_t ep, void *data, size_t cap,
                      size_t *actual, uint32_t timeout_ms)
{
    struct xit_libusb *h = (struct xit_libusb *)ctx;
    int transferred = 0;
    int rc;

    if (h == NULL || h->handle == NULL || data == NULL || actual == NULL) {
        return XIT_ERR_ARG;
    }
    *actual = 0u;
    rc = libusb_bulk_transfer((libusb_device_handle *)h->handle, ep,
                              (unsigned char *)data, (int)cap, &transferred,
                              (unsigned int)timeout_ms);
    if (rc == LIBUSB_ERROR_TIMEOUT) {
        /* A timeout after a partial transfer still reports the bytes. */
        *actual = (transferred > 0) ? (size_t)transferred : 0u;
        set_error(h, XIT_ERR_TIMEOUT, "bulk IN timed out");
        return XIT_ERR_TIMEOUT;
    }
    if (rc != LIBUSB_SUCCESS) {
        if (rc == LIBUSB_ERROR_NO_DEVICE) {
            h->disconnected = 1u;
        }
        set_error(h, map_libusb_status(rc), "bulk IN failed");
        return map_libusb_status(rc);
    }
    *actual = (size_t)transferred;
    return XIT_OK;
}

static void lb_delay(void *ctx, uint32_t ms)
{
    (void)ctx;
    sleep_ms(ms);
}

/* --- stream transport ------------------------------------------------------ */

static void free_urbs(struct xit_libusb *h)
{
    uint32_t i;

    for (i = 0u; i < h->urb_count; i++) {
        if (h->urbs[i].transfer != NULL) {
            libusb_free_transfer((struct libusb_transfer *)h->urbs[i].transfer);
            h->urbs[i].transfer = NULL;
        }
        if (h->urbs[i].buffer != NULL) {
            free(h->urbs[i].buffer);
            h->urbs[i].buffer = NULL;
        }
        h->urbs[i].size = 0u;
    }
    h->urb_count = 0u;
    h->active_urbs = 0u;
}

static void LIBUSB_CALL stream_complete(struct libusb_transfer *transfer);
static void submit_urb(struct xit_libusb *h, struct xit_libusb_urb *urb);
static int lb_stream_stop(void *ctx, uint32_t timeout_ms);

static void resubmit_for(struct xit_libusb *h, struct libusb_transfer *transfer)
{
    uint32_t i;

    for (i = 0u; i < h->urb_count; i++) {
        if (h->urbs[i].transfer == (void *)transfer) {
            submit_urb(h, &h->urbs[i]);
            return;
        }
    }
}

static void submit_urb(struct xit_libusb *h, struct xit_libusb_urb *urb)
{
    struct libusb_transfer *transfer =
        (struct libusb_transfer *)urb->transfer;
    int rc;

    libusb_fill_bulk_transfer(transfer, (libusb_device_handle *)h->handle,
                              XIT_EP_TS_IN, urb->buffer, (int)urb->size,
                              stream_complete, h, 0u);
    rc = libusb_submit_transfer(transfer);
    if (rc != LIBUSB_SUCCESS) {
        set_error(h, map_libusb_status(rc), "libusb_submit_transfer failed");
        h->stopping = 1u;
        return;
    }
    h->active_urbs++;
}

static void LIBUSB_CALL stream_complete(struct libusb_transfer *transfer)
{
    struct xit_libusb *h = (struct xit_libusb *)transfer->user_data;
    size_t got;

    if (h == NULL) {
        return;
    }
    if (h->active_urbs > 0u) {
        h->active_urbs--;
    }

    if (transfer->status == LIBUSB_TRANSFER_NO_DEVICE) {
        h->disconnected = 1u;
        h->stopping = 1u;
        return;
    }
    if (h->stopping != 0u || transfer->status == LIBUSB_TRANSFER_CANCELLED) {
        return; /* stop() is reaping: never call the sink here */
    }
    if (transfer->status != LIBUSB_TRANSFER_COMPLETED) {
        set_error(h, XIT_ERR_IO, "stream transfer did not complete");
        h->stopping = 1u;
        return;
    }

    got = (size_t)transfer->actual_length;
    h->completed++;
    if (got != 0u && (got % XIT_TS_PACKET_SIZE) != 0u) {
        h->short_transfers++;
    }

    if (got != 0u && h->sink != NULL) {
        /* Buffer is backend-owned and valid only for this call. A zero-length
         * completion is not an error and never reaches the sink. */
        int sink_rc = h->sink(h->sink_ctx, transfer->buffer, got, 0u);

        if (sink_rc == XIT_SINK_STOP) {
            h->stopping = 1u;
            return;
        }
    }

    resubmit_for(h, transfer);
}

static int lb_stream_start(void *ctx, xit_ts_sink_fn sink, void *sink_ctx,
                           const struct xit_stream_config *cfg)
{
    struct xit_libusb *h = (struct xit_libusb *)ctx;
    uint32_t count;
    uint32_t size;
    uint32_t i;

    if (h == NULL || h->handle == NULL || sink == NULL) {
        return XIT_ERR_ARG;
    }
    if (h->stream_started != 0u) {
        return XIT_ERR_BUSY;
    }

    count = (cfg != NULL && cfg->urb_count != 0u) ? cfg->urb_count : 4u;
    size = (cfg != NULL && cfg->urb_size != 0u) ? cfg->urb_size
                                                : XIT_STREAM_NOMINAL_URB;
    if (count > XIT_LIBUSB_MAX_URBS) {
        count = XIT_LIBUSB_MAX_URBS;
    }
    if (size > 1024u * 1024u) {
        return XIT_ERR_RANGE;
    }

    h->sink = sink;
    h->sink_ctx = sink_ctx;
    h->stopping = 0u;
    h->completed = 0u;
    h->short_transfers = 0u;
    h->urb_size = size;

    /* [INVESTIGATE] A previous stop cancels the EP 0x84 chain. If the device
     * left that endpoint halted (or the host controller did), every later
     * submission can be accepted and then complete as a STALL/error without a
     * byte reaching the sink, which is exactly "started but no data arrived"
     * until a USB reset. Clearing the halt before a fresh chain is safe on a
     * healthy endpoint (libusb_clear_halt is a no-op there) and costs one
     * control request per start. */
    if (h->claimed != 0u) {
        (void)libusb_clear_halt((libusb_device_handle *)h->handle,
                                XIT_EP_TS_IN);
    }

    for (i = 0u; i < count; i++) {
        struct libusb_transfer *transfer = libusb_alloc_transfer(0);

        if (transfer == NULL) {
            free_urbs(h);
            set_error(h, XIT_ERR_NOMEM, "libusb_alloc_transfer failed");
            return XIT_ERR_NOMEM;
        }
        h->urbs[i].transfer = transfer;
        h->urbs[i].buffer = (uint8_t *)malloc(size);
        if (h->urbs[i].buffer == NULL) {
            h->urbs[i].transfer = NULL;
            libusb_free_transfer(transfer);
            free_urbs(h);
            set_error(h, XIT_ERR_NOMEM, "stream buffer allocation failed");
            return XIT_ERR_NOMEM;
        }
        h->urbs[i].size = size;
        h->urb_count = i + 1u;
    }

    for (i = 0u; i < count; i++) {
        submit_urb(h, &h->urbs[i]);
        if (h->stopping != 0u) {
            /* A submission failed after earlier transfers were already in
             * flight. free_urbs() would free transfers libusb still owns and
             * with it the buffers they point at, so instead take the started
             * state and let stop() cancel and reap them before anything is
             * freed. If the reap times out, stop() leaves stream_started set
             * and the core retries stop() as its unwind. */
            uint32_t timeout = (cfg != NULL && cfg->stop_timeout_ms != 0u)
                                   ? cfg->stop_timeout_ms
                                   : 1000u;

            h->stream_started = 1u;
            (void)lb_stream_stop(h, timeout);
            return XIT_ERR_IO;
        }
    }

    h->stream_started = 1u;
    return XIT_OK;
}

static int lb_stream_stop(void *ctx, uint32_t timeout_ms)
{
    struct xit_libusb *h = (struct xit_libusb *)ctx;
    uint64_t deadline;
    uint32_t i;

    if (h == NULL) {
        return XIT_ERR_ARG;
    }
    if (h->stream_started == 0u) {
        return XIT_OK;
    }

    h->stopping = 1u;
    for (i = 0u; i < h->urb_count; i++) {
        if (h->urbs[i].transfer != NULL) {
            (void)libusb_cancel_transfer(
                (struct libusb_transfer *)h->urbs[i].transfer);
        }
    }

    /* [FIX2D] A real wall-clock deadline, and the transfers are only freed once
     * every cancellation has been reaped (active_urbs == 0). A timeout leaves
     * stream_started set so the caller's retry reaps and frees them later; the
     * old code could free transfers libusb still owned from another path. */
    deadline = now_ms() + (uint64_t)((timeout_ms != 0u) ? timeout_ms : 1000u);
    while (h->active_urbs != 0u) {
        struct timeval tv;
        uint64_t now = now_ms();
        uint64_t left;
        int rc;

        if (now >= deadline) {
            set_error(h, XIT_ERR_TIMEOUT, "stream did not quiesce in time");
            return XIT_ERR_TIMEOUT; /* caller must retry stop */
        }
        left = deadline - now;
        if (left > 10u) {
            left = 10u;
        }
        tv.tv_sec = 0;
        tv.tv_usec = (long)left * 1000L; /* at most a 10 ms slice */
        rc = libusb_handle_events_timeout_completed(
            (libusb_context *)h->context, &tv, NULL);
        if (rc != LIBUSB_SUCCESS && rc != LIBUSB_ERROR_INTERRUPTED) {
            set_error(h, map_libusb_status(rc), "event loop failed during stop");
            return map_libusb_status(rc);
        }
    }

    free_urbs(h);
    h->stream_started = 0u;
    h->sink = NULL;
    h->sink_ctx = NULL;
    return XIT_OK;
}

/* --- public entry points --------------------------------------------------- */

int xit_libusb_init(struct xit_libusb *h)
{
    libusb_context *context = NULL;
    int rc;

    if (h == NULL) {
        return XIT_ERR_ARG;
    }
    (void)memset(h, 0, sizeof(*h));
    rc = libusb_init(&context);
    if (rc != LIBUSB_SUCCESS) {
        h->last_error = map_libusb_status(rc);
        return map_libusb_status(rc);
    }
    h->context = context;
    h->cmd.ctx = h;
    h->cmd.open = lb_open;
    h->cmd.close = lb_close;
    h->cmd.bulk_out = lb_bulk_out;
    h->cmd.bulk_in = lb_bulk_in;
    h->cmd.delay_ms = lb_delay;
    h->stream.ctx = h;
    h->stream.start = lb_stream_start;
    h->stream.stop = lb_stream_stop;
    return XIT_OK;
}

void xit_libusb_shutdown(struct xit_libusb *h)
{
    if (h == NULL) {
        return;
    }
    if (h->stream_started != 0u) {
        (void)lb_stream_stop(h, 1000u);
    }
    if (h->active_urbs != 0u) {
        /* [FIX2D] The device never confirmed the cancellation, so libusb still
         * owns these transfers and their buffers. Freeing them (or calling
         * libusb_exit() with them in flight) is undefined behaviour, so the
         * handle is left alone: the process is leaving and a leak is strictly
         * safer than a use-after-free. */
        lb_close(h);
        return;
    }
    free_urbs(h);
    lb_close(h);
    if (h->context != NULL) {
        libusb_exit((libusb_context *)h->context);
        h->context = NULL;
    }
}

const struct xit_cmd_transport *xit_libusb_cmd_transport(struct xit_libusb *h)
{
    if (h == NULL) {
        return NULL;
    }
    return &h->cmd;
}

const struct xit_stream_transport *xit_libusb_stream_transport(
    struct xit_libusb *h)
{
    if (h == NULL) {
        return NULL;
    }
    return &h->stream;
}

int xit_libusb_pump(struct xit_libusb *h, uint32_t timeout_ms)
{
    struct timeval tv;
    int rc;

    if (h == NULL || h->context == NULL) {
        return XIT_ERR_ARG;
    }
    tv.tv_sec = (time_t)(timeout_ms / 1000u);
    tv.tv_usec = (long)(timeout_ms % 1000u) * 1000L;
    rc = libusb_handle_events_timeout_completed((libusb_context *)h->context,
                                               &tv, NULL);
    if (rc != LIBUSB_SUCCESS && rc != LIBUSB_ERROR_INTERRUPTED) {
        set_error(h, map_libusb_status(rc), "libusb_handle_events failed");
        return map_libusb_status(rc);
    }
    if (h->disconnected != 0u) {
        return XIT_ERR_DISCONNECTED;
    }
    return XIT_OK;
}

const char *xit_libusb_error(const struct xit_libusb *h)
{
    if (h == NULL) {
        return "no backend";
    }
    if (h->error_text[0] == '\0') {
        return "";
    }
    return h->error_text;
}
