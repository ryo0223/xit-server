/* xit_log.h - optional logging hook and status names.
 *
 * The core must not use stdio (no formatting, no FILE*), so logging is an event
 * callback with two integer payloads. The host (runner, backend, FFI) formats and
 * decides where the text goes. The hook is optional: with no hook installed the
 * calls are no-ops.
 *
 * Threading: xit_log_set() is meant to be called once at start-up before any
 * device object is used. The hook may be invoked from whichever context is
 * executing the core call, which on Linux may be the libusb event thread if a
 * stream sink logs. The core takes no locks.
 */
#ifndef XIT_LOG_H
#define XIT_LOG_H

#ifdef __cplusplus
extern "C" {
#endif

enum xit_log_event {
    XIT_LOG_NONE = 0,
    XIT_LOG_CMD = 1,    /* a: command code       b: attempt number (0-based)   */
    XIT_LOG_RETRY = 2,  /* a: reason status      b: new sequence byte           */
    XIT_LOG_REPLAY = 3, /* a: step index         b: command code                */
    XIT_LOG_STREAM = 4, /* a: event id           b: byte count / flags          */
    XIT_LOG_ERROR = 5   /* a: status code        b: context tag                 */
};

typedef void (*xit_log_fn)(void *ctx, int event, int a, int b);

/* Installs (or clears, with NULL) the process-wide log hook. */
void xit_log_set(xit_log_fn fn, void *ctx);

/* Emits one event. Safe when no hook is installed. */
void xit_log_event(int event, int a, int b);

#ifdef __cplusplus
}
#endif

#endif /* XIT_LOG_H */
