/* xit_log.c - optional log hook and status names. No stdio, no allocation. */
#include "xit/xit_log.h"

#include <stddef.h>

#include "xit/xit_config.h"

static xit_log_fn g_log_fn;
static void *g_log_ctx;

void xit_log_set(xit_log_fn fn, void *ctx)
{
    g_log_fn = fn;
    g_log_ctx = ctx;
}

void xit_log_event(int event, int a, int b)
{
    if (g_log_fn != NULL) {
        g_log_fn(g_log_ctx, event, a, b);
    }
}

const char *xit_status_name(int status)
{
    switch (status) {
    case XIT_OK:
        return "ok";
    case XIT_ERR_ARG:
        return "invalid argument";
    case XIT_ERR_SPACE:
        return "output buffer too small";
    case XIT_ERR_IO:
        return "transport I/O error";
    case XIT_ERR_TIMEOUT:
        return "transport timeout";
    case XIT_ERR_SHORT:
        return "response too short";
    case XIT_ERR_LENGTH:
        return "bad frame length byte";
    case XIT_ERR_CHECKSUM:
        return "bad checksum";
    case XIT_ERR_SEQ:
        return "unexpected sequence byte";
    case XIT_ERR_STATUS:
        return "device reported non-zero status";
    case XIT_ERR_RANGE:
        return "value out of wire range";
    case XIT_ERR_UNSUPPORTED:
        return "unsupported operation";
    case XIT_ERR_CANCELLED:
        return "cancelled";
    case XIT_ERR_DISCONNECTED:
        return "device disconnected";
    case XIT_ERR_BUSY:
        return "object busy";
    case XIT_ERR_NOMEM:
        return "out of memory";
    default:
        return "unknown status";
    }
}
