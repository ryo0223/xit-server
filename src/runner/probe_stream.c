/* probe_stream.c - PROBE4: the raw TS observation after the watch.
 *
 * See probe_stream.h. No command frame is built or sent here: the module only
 * starts the already-constructed stream transport, collects the backend's raw
 * buffers and stops it. That is what makes the observation independent of the
 * demod status path the brief calls stateful.
 */
#define _POSIX_C_SOURCE 200809L

#include "probe_stream.h"

#include <string.h>

#include "posix_time.h"
#include "xit/xit_config.h"
#include "xit/xit_protocol.h"

static void print_hex(FILE *out, const uint8_t *data, size_t len)
{
    size_t i;

    for (i = 0u; i < len; i++) {
        (void)fprintf(out, "%02x%s", (unsigned)data[i],
                      (i + 1u < len) ? " " : "");
    }
}

/* "+SS.mmm ms", relative to the watch anchor. */
static void print_relative_us(FILE *out, uint64_t us)
{
    (void)fprintf(out, "+%llu.%03llu ms", (unsigned long long)(us / 1000u),
                  (unsigned long long)(us % 1000u));
}

void xit_probe_stream_init(struct xit_probe_stream *ps, FILE *out)
{
    if (ps == NULL) {
        return;
    }
    (void)memset(ps, 0, sizeof(*ps));
    ps->out = (out != NULL) ? out : stdout;
}

int xit_probe_stream_sink(void *ctx, uint8_t *data, size_t len, uint32_t flags)
{
    struct xit_probe_stream *ps = (struct xit_probe_stream *)ctx;
    uint64_t base;
    size_t i;

    (void)flags;
    if (ps == NULL || data == NULL) {
        return XIT_SINK_DROP;
    }

    base = ps->bytes;
    for (i = 0u; i < len; i++) {
        uint64_t position = base + (uint64_t)i;

        if ((position % (uint64_t)XIT_PROBE_STREAM_GRID) == 0u) {
            ps->grid++;
            if (data[i] == XIT_TS_SYNC_STD) {
                ps->sync47++;
            } else if (data[i] == XIT_TS_SYNC_WIRE) {
                ps->sync17++;
            } else {
                ps->other++;
            }
        }
    }
    /* The first 64 bytes of the stream, in arrival order. */
    if (ps->first_len < XIT_PROBE_STREAM_FIRST_BYTES) {
        size_t room = XIT_PROBE_STREAM_FIRST_BYTES - ps->first_len;
        size_t take = (len < room) ? len : room;

        (void)memcpy(&ps->first[ps->first_len], data, take);
        ps->first_len += take;
    }
    ps->bytes += (uint64_t)len;
    ps->transfers++;
    return XIT_SINK_OK;
}

const char *xit_probe_stream_verdict(const struct xit_probe_stream *ps)
{
    uint64_t sync;

    if (ps == NULL || ps->bytes == 0u) {
        return "STREAM-EMPTY";
    }
    if (ps->grid == 0u) {
        return "STREAM-GARBAGE"; /* fewer than 188 bytes: no grid position */
    }
    sync = ps->sync47 + ps->sync17;
    if (sync * 100u >= ps->grid * (uint64_t)XIT_PROBE_STREAM_SYNC_MIN_PCT) {
        return "STREAM-FLOWING";
    }
    return "STREAM-GARBAGE";
}

int xit_probe_stream_after_watch(struct xit_probe_stream *ps,
                                 struct xit_device *dev,
                                 const struct xit_stream_transport *io,
                                 uint32_t secs, uint32_t urb_size,
                                 uint64_t t_anchor_us, uint64_t t_watch_end_us,
                                 uint32_t commands_at_watch_end,
                                 xit_probe_stream_pump_fn pump, void *pump_ctx)
{
    struct xit_stream_config cfg;
    uint64_t deadline;
    uint64_t iterations = 0u;
    uint64_t max_iterations;
    uint32_t cmds_after;
    uint32_t frames_between;
    int rc;
    int stop_rc;

    if (ps == NULL || io == NULL || io->start == NULL || io->stop == NULL ||
        pump == NULL) {
        return XIT_ERR_ARG;
    }
    if (secs < XIT_PROBE_STREAM_SECS_MIN || secs > XIT_PROBE_STREAM_SECS_MAX) {
        return XIT_ERR_ARG;
    }

    cfg.urb_count = 4u;
    cfg.urb_size = (urb_size != 0u) ? urb_size : XIT_STREAM_NOMINAL_URB;
    cfg.stop_timeout_ms = 2000u;

    /* The count is the runtime proof for the schedule claim: the caller
     * captured dev->commands when the watch ended, the stream start builds no
     * command frame, and the two must be equal. FINAL would have added three
     * READ_MEM frames plus a 37-frame status block. */
    ps->t_start_us = xit_posix_now_us();

    (void)fprintf(ps->out,
                  "STREAM-AFTER-WATCH  %u s, urb %u B, 4 in flight; no status "
                  "block read and no READ_MEM between watch end and stream "
                  "start\n",
                  (unsigned)secs, (unsigned)cfg.urb_size);

    rc = io->start(io->ctx, xit_probe_stream_sink, ps, &cfg);
    cmds_after = (dev != NULL) ? dev->commands : 0u;
    if (rc != XIT_OK) {
        (void)fprintf(ps->out, "STREAM-AFTER-WATCH start failed: %s\n",
                      xit_status_name(rc));
        ps->error = rc;
        return rc;
    }
    ps->started = 1;
    frames_between = (cmds_after >= commands_at_watch_end)
                         ? (cmds_after - commands_at_watch_end)
                         : 0u;

    (void)fputs("STREAM-AFTER-WATCH start  t=", ps->out);
    print_relative_us(ps->out, ps->t_start_us - t_anchor_us);
    (void)fputs("  watch-end t=", ps->out);
    print_relative_us(ps->out, t_watch_end_us - t_anchor_us);
    (void)fprintf(ps->out, "  %u command frame(s) between watch end and stream "
                           "start\n",
                  (unsigned)frames_between);

    deadline = ps->t_start_us + (uint64_t)secs * 1000000ull;
    /* The deadline binds. The cap only guards a clock that stalls or a pump
     * adapter that never blocks; it is far above the 10 ms cadence. */
    max_iterations = (uint64_t)secs * 10000ull + 1000ull;
    while (xit_posix_now_us() < deadline) {
        if (iterations >= max_iterations) {
            break;
        }
        rc = pump(pump_ctx, 100u);
        iterations++;
        if (rc != XIT_OK) {
            break;
        }
    }

    stop_rc = io->stop(io->ctx, cfg.stop_timeout_ms);
    ps->t_stop_us = xit_posix_now_us();
    ps->started = 0;

    (void)fputs("STREAM-AFTER-WATCH stop   t=", ps->out);
    print_relative_us(ps->out, ps->t_stop_us - t_anchor_us);
    (void)fprintf(ps->out, "  %llu.%03llu s  %llu transfer(s)\n",
                  (unsigned long long)((ps->t_stop_us - ps->t_start_us) /
                                       1000000ull),
                  (unsigned long long)(((ps->t_stop_us - ps->t_start_us) / 1000ull) %
                                       1000ull),
                  (unsigned long long)ps->transfers);

    (void)fprintf(ps->out, "stream bytes      %llu\n",
                  (unsigned long long)ps->bytes);
    (void)fprintf(ps->out,
                  "stream sync       %llu grid position(s): 0x47 %llu "
                  "(%.6f), 0x17 %llu (%.6f), other %llu (%.6f)\n",
                  (unsigned long long)ps->grid,
                  (unsigned long long)ps->sync47,
                  (ps->grid != 0u) ? (double)ps->sync47 / (double)ps->grid
                                   : 0.0,
                  (unsigned long long)ps->sync17,
                  (ps->grid != 0u) ? (double)ps->sync17 / (double)ps->grid
                                   : 0.0,
                  (unsigned long long)ps->other,
                  (ps->grid != 0u) ? (double)ps->other / (double)ps->grid : 0.0);
    (void)fputs("stream first64    ", ps->out);
    if (ps->first_len == 0u) {
        (void)fputs("(none)", ps->out);
    } else {
        print_hex(ps->out, ps->first, ps->first_len);
    }
    (void)fputc('\n', ps->out);
    (void)fprintf(ps->out, "stream verdict    %s\n",
                  xit_probe_stream_verdict(ps));

    if (rc != XIT_OK) {
        (void)fprintf(ps->out, "STREAM-AFTER-WATCH pump failed: %s\n",
                      xit_status_name(rc));
        ps->error = rc;
    }
    if (stop_rc != XIT_OK) {
        (void)fprintf(ps->out, "STREAM-AFTER-WATCH stop failed: %s\n",
                      xit_status_name(stop_rc));
        if (ps->error == XIT_OK) {
            ps->error = stop_rc;
        }
    }
    return (rc != XIT_OK) ? rc : stop_rc;
}
