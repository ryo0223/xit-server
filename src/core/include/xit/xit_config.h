/* xit_config.h - XIT-SQR100 Step 1 constants, limits and status codes.
 *
 * Provenance for every constant is given inline. Sources:
 *   [A n]   docs/XIT-SQR100-usb-analysis.md section n
 *   [D n]   SESSION-DIGEST.md section n
 *   [V1 n]  VERIFY-1.md section n
 *   [V1A]   VERIFY-1-ADDENDUM.md
 *   [RA n]  REVIEW-ARCH.md section n
 * Nothing here is guessed: unknown items are documented in
 * docs/IMPLEMENTATION-NOTES.md section 16 instead of being given a value.
 */
#ifndef XIT_CONFIG_H
#define XIT_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XIT_VERSION_MAJOR 0
#define XIT_VERSION_MINOR 1
#define XIT_VERSION_PATCH 0
#define XIT_VERSION_STRING "0.1.0"

/* USB identity, [A 2], [RA F1]. */
#define XIT_USB_VID 0x06B8u /* Pixela Corporation */
#define XIT_USB_PID 0x106Bu

/* Endpoint roles, [A 2], [RA F3].
 * 0x85 exists on the device but was never observed in any capture [A 2], [RA F17],
 * [RA Y15]. It is deliberately NOT defined: there is no second-tuner code path. */
#define XIT_EP_CMD_OUT 0x02u /* bulk OUT, commands to device        */
#define XIT_EP_CMD_IN 0x81u  /* bulk IN,  command responses         */
#define XIT_EP_TS_IN 0x84u   /* bulk IN,  MPEG-TS                   */

/* wMaxPacketSize of every bulk endpoint, [A 2]. */
#define XIT_BULK_MAX_PACKET 512u

/* Frame geometry, [A 3.1]. A frame is
 *   [len][b1][b2][b3][args...][cs_hi][cs_lo]
 * with len = total-1. The smallest legal frame is a response with no payload:
 * 5 bytes, e.g. `04 43 00 bc ff` [A 3.1]. The largest frame this core builds is the
 * 54-byte 0x29 block write [A 4.5]; 64 is used as a comfortable static bound. */
#define XIT_FRAME_MAX 64u
#define XIT_FRAME_HDR 4u /* len + 3 header bytes */
#define XIT_FRAME_CS 2u  /* 16-bit big-endian checksum */
#define XIT_FRAME_MIN 5u
#define XIT_ARGS_MAX (XIT_FRAME_MAX - XIT_FRAME_HDR - XIT_FRAME_CS)

/* Nominal captured device stream buffer: 153408 = 816 * 188, [A 7.1].
 * This is a capture fact, not a hard API requirement [RA 4.5]. */
#define XIT_STREAM_NOMINAL_URB 153408u

/* Defaults, [RA 4.3.3]: one command in flight, ~200-450 us round trip [A 3.3]. */
#define XIT_DEFAULT_CMD_TIMEOUT_MS 100u
#define XIT_DEFAULT_MAX_RETRIES 1u

/* Error/status model, [RA 4.3.1]. Errors are return values; the core has no
 * exceptions, no abort() and no longjmp(). */
enum xit_status {
    XIT_OK = 0,
    XIT_ERR_ARG = -1,          /* caller passed an unusable argument            */
    XIT_ERR_SPACE = -2,        /* caller's output buffer is too small           */
    XIT_ERR_IO = -3,           /* transport reported a generic failure          */
    XIT_ERR_TIMEOUT = -4,      /* transport timed out                           */
    XIT_ERR_SHORT = -5,        /* response shorter than a legal frame           */
    XIT_ERR_LENGTH = -6,       /* frame[0] != total-1                           */
    XIT_ERR_CHECKSUM = -7,     /* checksum mismatch                             */
    XIT_ERR_SEQ = -8,          /* response sequence != request sequence         */
    XIT_ERR_STATUS = -9,       /* device status byte non-zero; see last_status  */
    XIT_ERR_RANGE = -10,       /* value outside the documented wire range       */
    XIT_ERR_UNSUPPORTED = -11, /* feature not built into this binary            */
    XIT_ERR_CANCELLED = -12,   /* normal control path, not a device error       */
    XIT_ERR_DISCONNECTED = -13,/* device gone; no auto-reopen                   */
    XIT_ERR_BUSY = -14,        /* reentrant use of a non-thread-safe object     */
    XIT_ERR_NOMEM = -15        /* caller/backend ran out of static budget       */
};

/* Returns a stable, static English string for a status code. Never NULL. */
const char *xit_status_name(int status);

#ifdef __cplusplus
}
#endif

#endif /* XIT_CONFIG_H */
