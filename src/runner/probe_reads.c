/* probe_reads.c - PROBE-READS: post-init XDATA reads + the 0xF424 watch.
 *
 * See probe_reads.h for the design. Every observation is one READ_MEM command
 * (0x00) built by the core's own xit_cmd_read_mem(), sent through
 * xit_device_exec_raw() so the raw IN frame is retained for the log. No frame
 * layout is re-implemented here and no retry policy is invented: exec_raw sends
 * exactly the frame that was built and reports the device's own verdict.
 */
#define _POSIX_C_SOURCE 200809L

#include "probe_reads.h"

#include <string.h>

#include "posix_time.h"
#include "xit/xit_commands.h"
#include "xit/xit_frame.h"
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

/* One 1-byte READ_MEM of `addr`. On success stores the byte and, when asked,
 * the complete raw IN frame. Sets p->error to the first failure only. */
static int probe_read(struct xit_probe_reads *p, uint32_t addr, uint8_t *value,
                      uint8_t *frame, size_t frame_cap, size_t *frame_len,
                      uint64_t *t_us)
{
    uint8_t out[XIT_FRAME_MAX];
    uint8_t resp[XIT_FRAME_MAX];
    size_t out_len;
    size_t resp_len = 0u;
    struct xit_response parsed;
    int rc;

    if (value == NULL) {
        return XIT_ERR_ARG;
    }
    if (p == NULL || p->dev == NULL) {
        return XIT_ERR_ARG;
    }
    if (frame_len != NULL) {
        *frame_len = 0u;
    }
    out_len = xit_cmd_read_mem(out, sizeof(out), p->dev->next_seq, 1u, addr);
    if (out_len == 0u) {
        if (p->error == XIT_OK) {
            p->error = XIT_ERR_ARG;
        }
        return XIT_ERR_ARG;
    }
    rc = xit_device_exec_raw(p->dev, out, out_len, resp, sizeof(resp), &resp_len);
    if (t_us != NULL) {
        *t_us = xit_posix_now_us();
    }
    p->reads++;
    if (rc != XIT_OK) {
        if (p->error == XIT_OK) {
            p->error = rc;
        }
        return rc;
    }
    /* A 1-byte read must answer with exactly one payload byte; a short or long
     * answer is refused rather than read as data. */
    if (xit_response_parse(resp, resp_len, &parsed) != XIT_OK ||
        parsed.data_len != 1u) {
        if (p->error == XIT_OK) {
            p->error = XIT_ERR_LENGTH;
        }
        return XIT_ERR_LENGTH;
    }
    *value = parsed.data[0];
    if (frame != NULL && frame_len != NULL && resp_len <= frame_cap) {
        (void)memcpy(frame, resp, resp_len);
        *frame_len = resp_len;
    }
    return XIT_OK;
}

/* One labelled read: prints "LABEL 0xADDR = 0xVV  in <raw frame>". On failure it
 * prints the status and, when the device refused, the raw refusal frame. */
static int probe_read_named(struct xit_probe_reads *p, const char *label,
                            uint32_t addr, uint8_t *value, uint64_t *t_us)
{
    uint8_t frame[XIT_FRAME_MAX];
    size_t frame_len = 0u;
    int rc;

    rc = probe_read(p, addr, value, frame, sizeof(frame), &frame_len, t_us);
    if (rc == XIT_OK) {
        (void)fprintf(p->out, "%-17s 0x%04X = 0x%02X  in ", label, addr,
                      (unsigned)*value);
        print_hex(p->out, frame, frame_len);
        (void)fputc('\n', p->out);
    } else {
        const uint8_t *bad;
        size_t bad_len = 0u;

        bad = xit_device_last_response(p->dev, &bad_len);
        (void)fprintf(p->out, "%-17s 0x%04X read failed: %s", label, addr,
                      xit_status_name(rc));
        if (bad != NULL) {
            (void)fputs("  in ", p->out);
            print_hex(p->out, bad, bad_len);
        }
        (void)fputc('\n', p->out);
    }
    return rc;
}

void xit_probe_reads_init(struct xit_probe_reads *p, struct xit_device *dev,
                          FILE *out, uint32_t max_polls)
{
    if (p == NULL) {
        return;
    }
    (void)memset(p, 0, sizeof(*p));
    p->dev = dev;
    p->out = (out != NULL) ? out : stdout;
    p->watch_ms = XIT_PROBE_WATCH_MS;
    p->watch_addr = XIT_PROBE_ADDR_F424;
    p->max_polls = (max_polls != 0u) ? max_polls : XIT_PROBE_REAL_MAX_POLLS;
    p->status_interval_ms = XIT_PROBE_STATUS_INTERVAL_MS;
    p->last_value = -1;
    p->error = XIT_OK;
}

int xit_probe_reads_set_watch(struct xit_probe_reads *p, uint32_t watch_ms,
                              uint32_t watch_addr)
{
    if (p == NULL) {
        return XIT_ERR_ARG;
    }
    if (watch_ms < XIT_PROBE_WATCH_MS_MIN || watch_ms > XIT_PROBE_WATCH_MS_MAX) {
        return XIT_ERR_ARG;
    }
    if (watch_addr > 0xFFFFu) {
        return XIT_ERR_ARG;
    }
    p->watch_ms = watch_ms;
    p->watch_addr = watch_addr;
    return XIT_OK;
}

int xit_probe_reads_set_schedule(struct xit_probe_reads *p,
                                 uint32_t status_interval_ms,
                                 int insert_status, uint32_t insert_status_ms,
                                 int silent_after, uint32_t silent_after_ms)
{
    if (p == NULL) {
        return XIT_ERR_ARG;
    }
    if (status_interval_ms > XIT_PROBE_STATUS_INTERVAL_MS_MAX) {
        return XIT_ERR_ARG;
    }
    if (insert_status != 0 && insert_status_ms > p->watch_ms) {
        return XIT_ERR_ARG;
    }
    if (silent_after != 0 && silent_after_ms > p->watch_ms) {
        return XIT_ERR_ARG;
    }
    /* Silence starts at the boundary, so an insert at or after it can never be
     * issued. Refuse the combination instead of silently dropping the insert. */
    if (insert_status != 0 && silent_after != 0 &&
        insert_status_ms >= silent_after_ms) {
        return XIT_ERR_ARG;
    }
    p->status_interval_ms = status_interval_ms;
    p->insert_status = (insert_status != 0) ? 1 : 0;
    p->insert_status_ms = insert_status_ms;
    p->insert_done = 0;
    p->inserts = 0u;
    p->silent_after = (silent_after != 0) ? 1 : 0;
    p->silent_after_ms = silent_after_ms;
    p->silence_started = 0;
    p->t_silence_us = 0u;
    p->polls_skipped = 0u;
    p->status_blocks = 0u;
    return XIT_OK;
}

int xit_probe_schedule_nondefault(const struct xit_probe_reads *p)
{
    if (p == NULL) {
        return 0;
    }
    return (p->status_interval_ms != XIT_PROBE_STATUS_INTERVAL_MS ||
            p->insert_status != 0 || p->silent_after != 0) ? 1 : 0;
}

int xit_probe_reads_set_double_read(struct xit_probe_reads *p, int on)
{
    if (p == NULL) {
        return XIT_ERR_ARG;
    }
    p->endpoint_double_read = (on != 0) ? 1 : 0;
    return XIT_OK;
}

int xit_probe_reads_set_takeover(struct xit_probe_reads *p, int on)
{
    if (p == NULL) {
        return XIT_ERR_ARG;
    }
    p->takeover = (on != 0) ? 1 : 0;
    return XIT_OK;
}

uint32_t xit_probe_poll_cap(uint32_t watch_ms)
{
    uint32_t intervals;

    if (watch_ms == 0u) {
        watch_ms = XIT_PROBE_WATCH_MS;
    }
    /* Twice the nominal slot count plus slack: the cap is a stall guard, never
     * a duration limit, so a slow transport or a status block can never make it
     * bind before the deadline. */
    intervals = watch_ms / XIT_PROBE_POLL_INTERVAL_MS;
    return intervals * 2u + 64u;
}

/* "F424-WATCH" for the default address (the v1 label), "XDATA-WATCH" for the
 * neutral-address control. */
static const char *watch_tag(const struct xit_probe_reads *p)
{
    return (p->watch_addr == XIT_PROBE_ADDR_F424) ? "F424-WATCH" : "XDATA-WATCH";
}

/* The neutral-address control prints the address it watches; the default keeps
 * the v1 line exactly as it was. */
static void print_watch_addr(FILE *out, const struct xit_probe_reads *p)
{
    if (p->watch_addr != XIT_PROBE_ADDR_F424) {
        (void)fprintf(out, "  addr 0x%04X", (unsigned)p->watch_addr);
    }
}

static const char *lock_state_name(enum xit_lock_state state)
{
    switch (state) {
    case XIT_LOCKSTATE_ACQUIRING:
        return "acquiring";
    case XIT_LOCKSTATE_SYNC:
        return "sync";
    case XIT_LOCKSTATE_LOCKED:
        return "locked";
    case XIT_LOCKSTATE_NO_SIGNAL:
        return "no-signal";
    default:
        return "unknown";
    }
}

/* [PROBE2/PROBE3] One status-block sample: the established post-lock status
 * block (five-frame lock poll + the canonical five-byte 0x03c0 page walk). It is
 * 37 frames and it is itself traffic - the brief accepts that, and the block's
 * own f424=01/00 brackets are part of what the neutral-address control measures.
 * `label` is STATUS-WATCH for a scheduled sample and STATUS-INSERT for the
 * one-shot extra read; the line carries the actual completion timestamp so the
 * schedule is auditable. A failure is logged, counted and remembered, but the
 * poll watch continues: one refused status read does not invalidate the 0xF424
 * timeline. */
static void probe_status_sample(struct xit_probe_reads *p, const char *label,
                                uint32_t seq, int is_insert)
{
    struct xit_lock_status st;
    uint64_t t_read;
    int rc;

    (void)memset(&st, 0, sizeof(st));
    p->status_blocks++;
    rc = xit_lock_status_block(p->dev, &st);
    t_read = xit_posix_now_us();
    if (rc != XIT_OK) {
        p->status_errors++;
        if (p->error == XIT_OK) {
            p->error = rc;
        }
        (void)fprintf(p->out, "%s %u  t=", label, (unsigned)seq);
        print_relative_us(p->out, t_read - p->t_anchor_us);
        (void)fprintf(p->out, "  failed: %s\n", xit_status_name(rc));
        return;
    }
    if (is_insert == 0) {
        p->status_samples++;
    }
    p->last_status = st;
    p->have_last_status = 1;
    (void)fprintf(p->out, "%s %u  t=", label, (unsigned)seq);
    print_relative_us(p->out, t_read - p->t_anchor_us);
    (void)fprintf(p->out, "  lock 0x%02X %s  agc 0x%02X  page %02x %02x %02x "
                         "%02x %02x\n",
                  (unsigned)st.lock_byte, lock_state_name(st.lock_state),
                  (unsigned)st.status_page[XIT_STATUS_PAGE_AGC_INDEX],
                  (unsigned)st.status_page[0], (unsigned)st.status_page[1],
                  (unsigned)st.status_page[2], (unsigned)st.status_page[3],
                  (unsigned)st.status_page[4]);
}

/* Sleeps until an absolute monotonic deadline, in ceil-ms chunks. Absolute
 * deadlines are what keep the poll grid deterministic: an over-long block
 * delays one slot, it never shifts every later slot. */
static void sleep_until_us(uint64_t deadline_us)
{
    for (;;) {
        uint64_t now = xit_posix_now_us();
        uint64_t left;
        uint32_t ms;

        if (now >= deadline_us) {
            return;
        }
        left = deadline_us - now;
        ms = (uint32_t)((left + 999ull) / 1000ull);
        if (ms == 0u) {
            return;
        }
        xit_posix_sleep_ms(ms);
    }
}

/* [PROBE3] The schedule is printed only when it differs from the v2 default, so
 * a default log stays byte-identical. Every time here is relative to the watch
 * anchor and matches the t= field of the lines it governs. */
static void print_watch_config(const struct xit_probe_reads *p)
{
    if (xit_probe_schedule_nondefault(p) == 0) {
        return;
    }
    (void)fprintf(p->out, "WATCH-CONFIG  watch %u ms  poll-interval-ms %u  "
                         "status-interval-ms %u",
                  (unsigned)p->watch_ms,
                  (unsigned)XIT_PROBE_POLL_INTERVAL_MS,
                  (unsigned)p->status_interval_ms);
    if (p->status_interval_ms == 0u) {
        (void)fputs(" (endpoint-only)", p->out);
    }
    (void)fputs("  insert-status-at-ms ", p->out);
    if (p->insert_status != 0) {
        (void)fprintf(p->out, "%u", (unsigned)p->insert_status_ms);
    } else {
        (void)fputs("off", p->out);
    }
    (void)fputs("  silent-after-ms ", p->out);
    if (p->silent_after != 0) {
        (void)fprintf(p->out, "%u", (unsigned)p->silent_after_ms);
    } else {
        (void)fputs("off", p->out);
    }
    (void)fputc('\n', p->out);
}

/* [PROBE3] The silence boundary: log it with the actual timestamp and the poll
 * count reached, then issue nothing until the watch ends. */
static void probe_begin_silence(struct xit_probe_reads *p)
{
    uint64_t now = xit_posix_now_us();

    p->silence_started = 1;
    p->t_silence_us = now;
    (void)fputs("WATCH-SILENCE", p->out);
    print_watch_addr(p->out, p);
    (void)fputs("  t=", p->out);
    print_relative_us(p->out, now - p->t_anchor_us);
    (void)fprintf(p->out, "  poll(s) %u\n", (unsigned)p->polls);
}


int xit_probe_post_init(struct xit_probe_reads *p)
{
    const char *label;
    int first = XIT_OK;
    int rc;

    if (p == NULL) {
        return XIT_ERR_ARG;
    }
    /* [TAKEOVER] Same four reads, same order; only the label changes, because
     * under --takeover they observe the vendor session rather than our init. */
    label = (p->takeover != 0) ? "PROBE POST-TAKEOVER" : "PROBE POST-INIT";
    rc = probe_read_named(p, label, XIT_PROBE_ADDR_CHIPID,
                          &p->post_init_chipid, NULL);
    if (rc != XIT_OK && first == XIT_OK) {
        first = rc;
    }
    rc = probe_read_named(p, label, XIT_PROBE_ADDR_DEMODID,
                          &p->post_init_demodid, NULL);
    if (rc != XIT_OK && first == XIT_OK) {
        first = rc;
    }
    rc = probe_read_named(p, label, XIT_PROBE_ADDR_GATE,
                          &p->post_init_gate, NULL);
    if (rc != XIT_OK && first == XIT_OK) {
        first = rc;
    }
    rc = probe_read_named(p, label, XIT_PROBE_ADDR_F424,
                          &p->post_init_f424, NULL);
    if (rc != XIT_OK && first == XIT_OK) {
        first = rc;
    }
    if (first == XIT_OK) {
        p->have_post_init = 1;
    }
    return first;
}

void xit_probe_before_tune_write(void *ctx, struct xit_device *dev)
{
    struct xit_probe_reads *p = (struct xit_probe_reads *)ctx;
    uint8_t value = 0u;
    int rc;

    if (p == NULL || dev == NULL) {
        return;
    }
    p->dev = dev;
    /* t = 0: the PRE read starts here and the 18-byte write follows it. */
    p->t_anchor_us = xit_posix_now_us();
    p->last_value = -1;
    rc = probe_read_named(p, "PROBE PRE-TUNE", XIT_PROBE_ADDR_F424, &value,
                          NULL);
    if (rc == XIT_OK) {
        p->pre_tune_f424 = value;
        p->have_pre_tune = 1;
        p->last_value = (int)value;
    }
}

void xit_probe_after_tune_write(void *ctx, struct xit_device *dev)
{
    struct xit_probe_reads *p = (struct xit_probe_reads *)ctx;
    uint8_t value = 0u;
    uint64_t t_post = 0u;
    int rc;

    if (p == NULL || dev == NULL) {
        return;
    }
    p->dev = dev;
    rc = probe_read_named(p, "PROBE POST-TUNE", XIT_PROBE_ADDR_F424, &value,
                          &t_post);
    if (rc == XIT_OK) {
        p->post_tune_f424 = value;
        p->have_post_tune = 1;
    }

    /* Interval 0 is the only interval that contains the 18-byte write: it
     * starts at the PRE read (t=0) and ends at the POST read. */
    (void)fprintf(p->out, "%s interval 0", watch_tag(p));
    print_watch_addr(p->out, p);
    (void)fputs("  t=", p->out);
    print_relative_us(p->out, 0u);
    (void)fputs("..", p->out);
    print_relative_us(p->out, t_post - p->t_anchor_us);
    if (p->have_pre_tune != 0 && p->have_post_tune != 0) {
        (void)fprintf(p->out, "  value 0x%02X -> 0x%02X",
                      (unsigned)p->pre_tune_f424,
                      (unsigned)p->post_tune_f424);
        if (p->pre_tune_f424 != p->post_tune_f424) {
            p->transitions++;
            (void)fputs("  transition", p->out);
        }
    } else {
        (void)fputs("  value unknown", p->out);
    }
    (void)fputs("  contains-block-write=YES\n", p->out);

    if (rc != XIT_OK) {
        p->aborted = 1;
        p->t_watch_end_us = xit_posix_now_us();
        xit_probe_print_summary(p);
        return;
    }
    p->last_value = (int)value;

    /* [PROBE3] The schedule the watch will run, printed only when it is not the
     * v2 default. It sits before the first status line so the log reads in
     * chronological order. */
    print_watch_config(p);

    /* [PROBE3] With no scheduling flag the v2 loop runs verbatim: a status
     * sample at t~0, then a poll whose 10 ms slot is measured from the poll's
     * own start, and a due sample taken before the poll without consuming a
     * slot. That is the established default behaviour, and it must not move.
     * The deterministic slot scheduler below is used only when one of the new
     * flags is in effect (including the endpoint-only 0 interval). */
    if (xit_probe_schedule_nondefault(p) == 0) {
        probe_status_sample(p, "STATUS-WATCH", 1u, 0);
        p->t_next_status_us =
            p->t_anchor_us +
            (uint64_t)XIT_PROBE_STATUS_INTERVAL_MS * 1000ull;

        while (p->polls < p->max_polls) {
            uint8_t frame[XIT_FRAME_MAX];
            size_t frame_len = 0u;
            uint64_t now = xit_posix_now_us();
            uint64_t t_start = now;
            uint64_t t_read = 0u;
            uint8_t polled = 0u;
            int prc;

            if (now - p->t_anchor_us >= (uint64_t)p->watch_ms * 1000ull) {
                break;
            }
            /* A due status sample goes first, so the log stays in time order. */
            if (now >= p->t_next_status_us) {
                probe_status_sample(
                    p, "STATUS-WATCH",
                    p->status_samples + p->status_errors + 1u, 0);
                now = xit_posix_now_us();
                /* Anchor the cadence on the previous deadline (not on
                 * completion), so 250 ms means 250 ms and not 250 ms plus the
                 * block's own time. If the block overran the next deadline,
                 * restart from now instead of emitting a catch-up burst. */
                p->t_next_status_us +=
                    (uint64_t)XIT_PROBE_STATUS_INTERVAL_MS * 1000ull;
                if (p->t_next_status_us < now) {
                    p->t_next_status_us =
                        now +
                        (uint64_t)XIT_PROBE_STATUS_INTERVAL_MS * 1000ull;
                }
                continue;
            }
            prc = probe_read(p, p->watch_addr, &polled, frame, sizeof(frame),
                             &frame_len, &t_read);
            if (prc != XIT_OK) {
                const uint8_t *bad;
                size_t bad_len = 0u;

                bad = xit_device_last_response(p->dev, &bad_len);
                (void)fprintf(p->out, "%s poll %u failed: %s", watch_tag(p),
                              (unsigned)(p->polls + 1u), xit_status_name(prc));
                if (bad != NULL) {
                    (void)fputs("  in ", p->out);
                    print_hex(p->out, bad, bad_len);
                }
                (void)fputc('\n', p->out);
                p->aborted = 1;
                break;
            }
            p->polls++;
            (void)fprintf(p->out, "%s poll %u", watch_tag(p),
                          (unsigned)p->polls);
            print_watch_addr(p->out, p);
            (void)fputs("  t=", p->out);
            print_relative_us(p->out, t_read - p->t_anchor_us);
            if ((int)polled != p->last_value) {
                p->transitions++;
                (void)fprintf(p->out, "  value 0x%02X  transition  in ",
                              (unsigned)polled);
                p->last_value = (int)polled;
            } else {
                (void)fprintf(p->out, "  value 0x%02X  in ",
                              (unsigned)polled);
            }
            print_hex(p->out, frame, frame_len);
            (void)fputc('\n', p->out);

            /* Pace the loop: sleep off what is left of the poll interval. */
            now = xit_posix_now_us();
            if (now - t_start <
                (uint64_t)XIT_PROBE_POLL_INTERVAL_MS * 1000ull) {
                uint64_t left_us =
                    (uint64_t)XIT_PROBE_POLL_INTERVAL_MS * 1000ull -
                    (now - t_start);

                if (left_us >= 1000ull) {
                    xit_posix_sleep_ms(
                        (uint32_t)((left_us + 999ull) / 1000ull));
                }
            }
        }
        if (p->polls >= p->max_polls) {
            uint64_t now = xit_posix_now_us();

            if (now - p->t_anchor_us < (uint64_t)p->watch_ms * 1000ull) {
                p->cap_reached = 1;
            }
        }
        p->t_watch_end_us = xit_posix_now_us();
        xit_probe_print_summary(p);
        return;
    }

    /* [PROBE2] The status page at t~0: the state the tune left behind, before
     * the first poll. [PROBE3] Endpoint-only (status_interval_ms == 0) has no
     * such sample: the FINAL block is the only status read of that arm. A
     * silence boundary at +0 ms also suppresses it: silence starts at t=0, so
     * there is no mid-watch status read at all. */
    if (p->status_interval_ms > 0u &&
        !(p->silent_after != 0 && p->silent_after_ms == 0u)) {
        probe_status_sample(p, "STATUS-WATCH", 1u, 0);
        p->t_next_status_us = p->t_anchor_us +
                              (uint64_t)p->status_interval_ms * 1000ull;
    } else {
        p->t_next_status_us = p->t_anchor_us;
    }

    /* One synchronous command in flight, no thread. The watch is a sequence of
     * 10 ms slots anchored at t=0. A slot holds exactly one transaction: a poll,
     * a due status sample, or the one-shot insert. Absolute slot deadlines keep
     * the grid deterministic, so two runs that differ only by the insert have
     * the same poll timestamps (the insert replaces the poll in its slot). */
    {
        const uint64_t watch_us = (uint64_t)p->watch_ms * 1000ull;
        const uint64_t poll_us = (uint64_t)XIT_PROBE_POLL_INTERVAL_MS * 1000ull;
        const uint64_t t_end = p->t_anchor_us + watch_us;
        const uint64_t t_insert =
            p->t_anchor_us + (uint64_t)p->insert_status_ms * 1000ull;
        const uint64_t t_silence =
            p->t_anchor_us + (uint64_t)p->silent_after_ms * 1000ull;
        uint64_t t_slot = p->t_anchor_us;
        int stopped = 0;

        while (t_slot < t_end) {
            uint8_t frame[XIT_FRAME_MAX];
            size_t frame_len = 0u;
            uint64_t now;
            uint64_t t_read = 0u;
            uint8_t polled = 0u;
            int prc;

            /* A silence boundary that falls between slots is its own wake-up:
             * no later slot may issue a command, and the line must carry the
             * boundary time rather than the next slot's time. */
            if (p->silent_after != 0 && t_silence < t_slot) {
                sleep_until_us(t_silence);
                probe_begin_silence(p);
                stopped = 1;
                break;
            }

            /* Wake on the slot boundary first: the silence line must carry the
             * boundary time, not the time the previous transaction finished. */
            sleep_until_us(t_slot);

            /* A slow status block can overrun its slot. Skip the missed slots
             * instead of emitting a catch-up burst; the grid is preserved. */
            now = xit_posix_now_us();
            if (now >= t_slot + poll_us) {
                uint64_t skip = (now - t_slot) / poll_us;

                p->polls_skipped += (uint32_t)skip;
                t_slot += skip * poll_us;
                if (t_slot < now) {
                    t_slot += poll_us;
                }
                continue;
            }

            /* [PROBE3] The silence boundary: no command at or after it. */
            if (p->silent_after != 0 && t_slot >= t_silence) {
                probe_begin_silence(p);
                stopped = 1;
                break;
            }

            /* [PROBE3] The one-shot insert: first slot at/after its deadline,
             * replacing that slot's poll. */
            if (p->insert_status != 0 && p->insert_done == 0 &&
                t_slot >= t_insert) {
                p->insert_done = 1;
                p->inserts++;
                probe_status_sample(p, "STATUS-INSERT", p->inserts, 1);
                t_slot += poll_us;
                continue;
            }

            /* A due status sample takes this slot instead of a poll, exactly as
             * in v2. The next deadline advances past this slot, so a block that
             * overruns cannot cause a catch-up burst. */
            if (p->status_interval_ms > 0u &&
                t_slot >= p->t_next_status_us) {
                probe_status_sample(p, "STATUS-WATCH",
                                    p->status_samples + p->status_errors + 1u,
                                    0);
                do {
                    p->t_next_status_us +=
                        (uint64_t)p->status_interval_ms * 1000ull;
                } while (p->t_next_status_us <= t_slot);
                t_slot += poll_us;
                continue;
            }

            if (p->polls >= p->max_polls) {
                break;
            }
            prc = probe_read(p, p->watch_addr, &polled, frame, sizeof(frame),
                             &frame_len, &t_read);
            if (prc != XIT_OK) {
                const uint8_t *bad;
                size_t bad_len = 0u;

                bad = xit_device_last_response(p->dev, &bad_len);
                (void)fprintf(p->out, "%s poll %u failed: %s", watch_tag(p),
                              (unsigned)(p->polls + 1u), xit_status_name(prc));
                if (bad != NULL) {
                    (void)fputs("  in ", p->out);
                    print_hex(p->out, bad, bad_len);
                }
                (void)fputc('\n', p->out);
                p->aborted = 1;
                break;
            }
            p->polls++;
            (void)fprintf(p->out, "%s poll %u", watch_tag(p),
                          (unsigned)p->polls);
            print_watch_addr(p->out, p);
            (void)fputs("  t=", p->out);
            print_relative_us(p->out, t_read - p->t_anchor_us);
            if ((int)polled != p->last_value) {
                p->transitions++;
                (void)fprintf(p->out, "  value 0x%02X  transition  in ",
                              (unsigned)polled);
                p->last_value = (int)polled;
            } else {
                (void)fprintf(p->out, "  value 0x%02X  in ", (unsigned)polled);
            }
            print_hex(p->out, frame, frame_len);
            (void)fputc('\n', p->out);
            t_slot += poll_us;
        }

        if (p->polls >= p->max_polls) {
            uint64_t now = xit_posix_now_us();

            if (now - p->t_anchor_us < watch_us) {
                p->cap_reached = 1;
            }
        }

        /* Hold the watch open to its full requested duration: the last slot
         * starts before t_end, so the final few ms are a sleep, exactly as v2's
         * deadline check made them. This is also the silence remainder: after
         * WATCH-SILENCE no device command is issued until t_end. An aborted or
         * cap-reached watch returns immediately, as before. */
        if (p->aborted == 0 && p->cap_reached == 0) {
            sleep_until_us(t_end);
        }

        /* Edge cases at the inclusive end of the range. An insert at exactly
         * the watch duration has no slot inside the watch, so it is performed
         * once at the watch-end opportunity (after the deadline sleep); a
         * silence boundary at exactly the watch duration is logged with a
         * zero-length remainder. */
        if (stopped == 0 && p->silence_started == 0 && p->aborted == 0 &&
            p->cap_reached == 0 && p->insert_status != 0 &&
            p->insert_done == 0 && p->insert_status_ms >= p->watch_ms) {
            p->insert_done = 1;
            p->inserts++;
            probe_status_sample(p, "STATUS-INSERT", p->inserts, 1);
        }
        if (stopped == 0 && p->silence_started == 0 && p->aborted == 0 &&
            p->cap_reached == 0 && p->silent_after != 0 &&
            p->silent_after_ms >= p->watch_ms) {
            probe_begin_silence(p);
        }
    }
    p->t_watch_end_us = xit_posix_now_us();
    xit_probe_print_summary(p);
}

/* [PROBE4] One endpoint status line. t_us is the block's start time, relative
 * to the watch anchor; the same t= form the watch lines use. */
static void print_final_status(const struct xit_probe_reads *p, const char *label,
                               const struct xit_lock_status *st, uint64_t t_us,
                               int rc)
{
    (void)fprintf(p->out, "%s  t=", label);
    print_relative_us(p->out, t_us - p->t_anchor_us);
    if (rc != XIT_OK) {
        (void)fprintf(p->out, "  failed: %s\n", xit_status_name(rc));
        return;
    }
    (void)fprintf(p->out, "  lock 0x%02X %s  agc 0x%02X  page %02x %02x %02x "
                         "%02x %02x\n",
                  (unsigned)st->lock_byte, lock_state_name(st->lock_state),
                  (unsigned)st->status_page[XIT_STATUS_PAGE_AGC_INDEX],
                  (unsigned)st->status_page[0], (unsigned)st->status_page[1],
                  (unsigned)st->status_page[2], (unsigned)st->status_page[3],
                  (unsigned)st->status_page[4]);
}

/* [PROBE4] The double-read comparison: the raw lock byte, its mapped state and
 * the complete five-byte page. */
static int status_same(const struct xit_lock_status *a,
                       const struct xit_lock_status *b)
{
    return (a->lock_byte == b->lock_byte && a->lock_state == b->lock_state &&
            memcmp(a->status_page, b->status_page, sizeof(a->status_page)) == 0)
               ? 1
               : 0;
}

int xit_probe_final(struct xit_probe_reads *p, struct xit_lock_status *st)
{
    int first = XIT_OK;
    int rc;

    p->have_final_status1 = 0;
    p->have_final_status2 = 0;
    rc = probe_read_named(p, "PROBE FINAL", XIT_PROBE_ADDR_DEMODID,
                          &p->final_demodid, NULL);
    if (rc != XIT_OK && first == XIT_OK) {
        first = rc;
    }
    rc = probe_read_named(p, "PROBE FINAL", XIT_PROBE_ADDR_GATE,
                          &p->final_gate, NULL);
    if (rc != XIT_OK && first == XIT_OK) {
        first = rc;
    }
    rc = probe_read_named(p, "PROBE FINAL", XIT_PROBE_ADDR_F424,
                          &p->final_f424, NULL);
    if (rc != XIT_OK && first == XIT_OK) {
        first = rc;
    }
    if (first == XIT_OK) {
        p->have_final = 1;
    }
    /* The established post-lock status sequence: five-frame lock poll plus the
     * five-byte 0x03c0 status page. Its own frames are not re-logged here; the
     * block's returned values are what the caller prints. [PROBE3] It is the
     * one status-block read the endpoint-only arm keeps.
     * [PROBE4] With --endpoint-double-read it is read twice, 100 ms apart
     * (start-to-start), and both results are printed here. */
    {
        uint64_t t1 = xit_posix_now_us();

        p->t_final_status1_us = t1;
        p->status_blocks++;
        rc = xit_lock_status_block(p->dev, &p->final_status1);
        if (rc == XIT_OK) {
            p->have_final_status1 = 1;
        }
        if (rc != XIT_OK && first == XIT_OK) {
            first = rc;
        }
        if (p->endpoint_double_read == 0) {
            *st = p->final_status1;
            return first;
        }

        print_final_status(p, "FINAL-STATUS-1", &p->final_status1, t1, rc);

        /* Start-to-start spacing: if the first block already took longer than
         * the gap, the second starts immediately and the t= fields show the
         * actual spacing. */
        sleep_until_us(t1 +
                       (uint64_t)XIT_PROBE_DOUBLE_READ_GAP_MS * 1000ull);
        {
            uint64_t t2 = xit_posix_now_us();
            int rc2;

            p->t_final_status2_us = t2;
            p->status_blocks++;
            rc2 = xit_lock_status_block(p->dev, &p->final_status2);
            if (rc2 == XIT_OK) {
                p->have_final_status2 = 1;
            }
            if (rc2 != XIT_OK && first == XIT_OK) {
                first = rc2;
            }
            print_final_status(p, "FINAL-STATUS-2", &p->final_status2, t2, rc2);
            if (p->have_final_status1 != 0 && p->have_final_status2 != 0) {
                (void)fprintf(p->out, "FINAL-STATUS-AGREE  %s\n",
                              (status_same(&p->final_status1,
                                           &p->final_status2) != 0)
                                  ? "yes"
                                  : "no");
            } else {
                (void)fputs("FINAL-STATUS-AGREE  unknown (a read failed)\n",
                            p->out);
            }
        }
    }
    *st = p->final_status1;
    return first;
}

void xit_probe_print_summary(const struct xit_probe_reads *p)
{
    uint64_t span;

    if (p == NULL) {
        return;
    }
    span = (p->t_watch_end_us >= p->t_anchor_us)
               ? (p->t_watch_end_us - p->t_anchor_us)
               : 0u;
    (void)fprintf(p->out, "%s end", watch_tag(p));
    print_watch_addr(p->out, p);
    (void)fprintf(p->out,
                  "  %u poll(s), %u interval(s), %llu.%03llu ms, "
                  "%u transition(s), final ",
                  (unsigned)p->polls, (unsigned)(p->polls + 1u),
                  (unsigned long long)(span / 1000u),
                  (unsigned long long)(span % 1000u),
                  (unsigned)p->transitions);
    if (p->last_value >= 0) {
        (void)fprintf(p->out, "0x%02X", (unsigned)p->last_value);
    } else {
        (void)fputs("unknown", p->out);
    }
    (void)fprintf(p->out, ", cap-reached=%s, aborted=%s",
                  (p->cap_reached != 0) ? "yes" : "no",
                  (p->aborted != 0) ? "yes" : "no");
    /* [PROBE3] The scheduling counters appear only when the schedule is not the
     * v2 default, so a default run's end line is byte-identical to v2. */
    if (xit_probe_schedule_nondefault(p) != 0) {
        (void)fprintf(p->out,
                      ", status-samples=%u, status-inserts=%u, "
                      "watch-status-blocks=%u, polls-skipped=%u, silent=%s",
                      (unsigned)p->status_samples, (unsigned)p->inserts,
                      (unsigned)p->status_blocks, (unsigned)p->polls_skipped,
                      (p->silence_started != 0) ? "yes" : "no");
    }
    (void)fputc('\n', p->out);
}
