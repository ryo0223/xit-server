/* log_stderr.c - formats core log events for a human. Formatting lives here, not
 * in the core, which is why the core only passes two integers. */
#include "log_stderr.h"

#include <stdio.h>

#include "xit/xit_config.h"
#include "xit/xit_log.h"
#include "xit/xit_tune_tsid.h"

static int g_verbose;

static void on_event(void *ctx, int event, int a, int b)
{
    (void)ctx;

    switch (event) {
    case XIT_LOG_CMD:
        if (g_verbose) {
            (void)fprintf(stderr, "  cmd 0x%02x attempt %d\n", a, b);
        }
        break;
    case XIT_LOG_RETRY:
        (void)fprintf(stderr, "  retry after %s, next sequence 0x%02x\n",
                      xit_status_name(a), b);
        break;
    case XIT_LOG_REPLAY:
        if (g_verbose && (a % 50) == 0) {
            (void)fprintf(stderr, "  replay step %d (cmd 0x%02x)\n", a, b);
        }
        break;
    case XIT_LOG_STREAM:
        if (g_verbose) {
            (void)fprintf(stderr, "  stream event %d value %d\n", a, b);
        }
        break;
    case XIT_LOG_ERROR:
        /* [FIX5] The satellite cold tune's unknown-TSID note (CCP-25 D7) is a
         * diagnostic, not a failure: a scan walks transponders the five-row
         * table does not know and the cold path keeps the generated
         * placeholder. Print it only in verbose mode; every other error keeps
         * the historical line. */
        if (b == (int)XIT_TSID_LOG_TAG) {
            if (g_verbose) {
                (void)fprintf(stderr,
                              "  note: satellite field %d has no record-proven "
                              "TSID; the cold path keeps the generated "
                              "placeholder\n",
                              a);
            }
            break;
        }
        (void)fprintf(stderr, "  error: %s (context %d)\n", xit_status_name(a),
                      b);
        break;
    default:
        if (g_verbose) {
            (void)fprintf(stderr, "  event %d: %d %d\n", event, a, b);
        }
        break;
    }
}

void xit_log_stderr_install(int verbose)
{
    g_verbose = verbose;
    xit_log_set(on_event, NULL);
}
