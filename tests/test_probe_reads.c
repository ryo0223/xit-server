/* test_probe_reads.c - PROBE-READS: the read command, the labelled reads, the
 * 0xF424 watch intervals/transitions, and the core hook placement.
 *
 * The runner-level dry-run cases in tests/CMakeLists.txt prove the CLI wiring and
 * the frame order; this file proves two things a constant scripted payload cannot
 * show: that a changing 0xF424 value is logged as transitions with the block-write
 * interval marked, and that the core calls the hook pair immediately around the
 * one 18-byte 0x03c0 write (and nowhere else).
 */
#include "test.h"

#include "xit/xit_checksum.h"
#include "xit/xit_config.h"
#include "xit/xit_device.h"
#include "xit/xit_commands.h"
#include "xit/xit_frame.h"
#include "xit/xit_protocol.h"
#include "xit/xit_tune.h"
#include "posix_time.h"
#include "probe_reads.h"
#include "probe_stream.h"
#include "xit_fake.h"

/* --- a transport that answers from the OUT frame's address ------------------ */

struct stub {
    uint8_t last_out[XIT_FRAME_MAX];
    size_t last_len;
    uint8_t f424[16];
    size_t f424_len;
    size_t f424_pos;
};

static int stub_out(void *ctx, uint8_t ep, const void *data, size_t len,
                    uint32_t timeout_ms)
{
    struct stub *s = (struct stub *)ctx;

    (void)ep;
    (void)timeout_ms;
    if (len > sizeof(s->last_out)) {
        return XIT_ERR_LENGTH;
    }
    (void)memcpy(s->last_out, data, len);
    s->last_len = len;
    return XIT_OK;
}

static uint32_t frame_addr32(const uint8_t *frame)
{
    return ((uint32_t)frame[6] << 24) | ((uint32_t)frame[7] << 16) |
           ((uint32_t)frame[8] << 8) | (uint32_t)frame[9];
}

static int stub_in(void *ctx, uint8_t ep, void *data, size_t cap, size_t *actual,
                   uint32_t timeout_ms)
{
    struct stub *s = (struct stub *)ctx;
    uint8_t *d = (uint8_t *)data;
    uint8_t value = 0x03u;
    uint16_t cs;

    (void)ep;
    (void)timeout_ms;
    if (cap < 6u) {
        return XIT_ERR_SPACE;
    }
    if (s->last_out[XIT_OUT_OFF_CMD] == (uint8_t)XIT_CMD_READ_MEM &&
        s->last_len >= 10u) {
        uint32_t addr = frame_addr32(s->last_out);

        if (addr == XIT_PROBE_ADDR_CHIPID) {
            value = 0x01u;
        } else if (addr == XIT_PROBE_ADDR_DEMODID) {
            value = 0x30u;
        } else if (addr == XIT_PROBE_ADDR_GATE) {
            value = 0x01u;
        } else if (addr == XIT_PROBE_ADDR_F424) {
            value = (s->f424_pos < s->f424_len) ? s->f424[s->f424_pos] : 0x03u;
            if (s->f424_pos < s->f424_len) {
                s->f424_pos++;
            }
        }
    }
    d[0] = 5u; /* len = total - 1 */
    d[1] = s->last_out[XIT_OUT_OFF_SEQ];
    d[2] = 0u; /* status */
    d[3] = value;
    cs = xit_checksum(d, 6u);
    d[4] = (uint8_t)(cs >> 8);
    d[5] = (uint8_t)(cs & 0xFFu);
    *actual = 6u;
    return XIT_OK;
}

static struct xit_cmd_transport g_stub_io;

static void stub_up(struct stub *s, struct xit_device *dev)
{
    (void)memset(s, 0, sizeof(*s));
    (void)memset(&g_stub_io, 0, sizeof(g_stub_io));
    g_stub_io.ctx = s;
    g_stub_io.bulk_out = stub_out;
    g_stub_io.bulk_in = stub_in;
    XIT_CHECK_INT(xit_device_init(dev, &g_stub_io, NULL), XIT_OK);
}

/* --- the watch: interval 0 marked, transitions logged ---------------------- */

static void probe_watch_transitions(void)
{
    struct stub stub;
    struct xit_device dev;
    struct xit_probe_reads probe;
    struct xit_tune_probe hooks;
    FILE *log;
    char text[4096];
    size_t got;

    TEST_BEGIN("probe_watch_transitions");
    stub_up(&stub, &dev);
    /* POST-INIT's 0xF424 read, then PRE=00, POST=00, then 01 01 00 01: three
     * transitions over four polls. */
    stub.f424[0] = 0x00u;
    stub.f424[1] = 0x00u;
    stub.f424[2] = 0x00u;
    stub.f424[3] = 0x01u;
    stub.f424[4] = 0x01u;
    stub.f424[5] = 0x00u;
    stub.f424[6] = 0x01u;
    stub.f424_len = 7u;

    log = tmpfile();
    XIT_CHECK(log != NULL);
    if (log == NULL) {
        xit_device_fini(&dev);
        return;
    }

    xit_probe_reads_init(&probe, &dev, log, 4u);
    XIT_CHECK_INT(xit_probe_post_init(&probe), XIT_OK);
    XIT_CHECK_INT(probe.post_init_chipid, 0x01);
    XIT_CHECK_INT(probe.post_init_demodid, 0x30);
    XIT_CHECK_INT(probe.post_init_gate, 0x01);
    XIT_CHECK_INT(probe.post_init_f424, 0x00);

    /* The probe's read is READ_MEM (0x00), one byte, XDATA space 0x02, at the
     * 32-bit address - the vendor init trace's 0x49xx form, not a 0x03xx
     * register-window access. */
    XIT_CHECK_INT(stub.last_out[XIT_OUT_OFF_CMD], XIT_CMD_READ_MEM);
    XIT_CHECK_INT(stub.last_out[4], 1u);
    XIT_CHECK_INT(stub.last_out[5], XIT_MEM_SPACE);
    XIT_CHECK_INT(frame_addr32(stub.last_out), XIT_PROBE_ADDR_F424);

    hooks.before_tune_write = xit_probe_before_tune_write;
    hooks.after_tune_write = xit_probe_after_tune_write;
    hooks.ctx = &probe;
    hooks.before_tune_write(&probe, &dev);
    /* Stand-in for the core's 18-byte write: it consumes one sequence byte. */
    dev.next_seq = (uint8_t)(dev.next_seq + 1u);
    hooks.after_tune_write(&probe, &dev);

    XIT_CHECK_INT(probe.have_pre_tune, 1);
    XIT_CHECK_INT(probe.pre_tune_f424, 0x00);
    XIT_CHECK_INT(probe.have_post_tune, 1);
    XIT_CHECK_INT(probe.post_tune_f424, 0x00);
    XIT_CHECK_INT(probe.polls, 4u);
    XIT_CHECK_INT(probe.transitions, 3u);
    XIT_CHECK_INT(probe.last_value, 0x01);
    XIT_CHECK_INT(probe.cap_reached, 1);
    XIT_CHECK_INT(probe.aborted, 0);
    XIT_CHECK_INT(probe.error, XIT_OK);

    (void)fflush(log);
    (void)rewind(log);
    got = fread(text, 1u, sizeof(text) - 1u, log);
    text[got] = '\0';
    XIT_CHECK(strstr(text, "contains-block-write=YES") != NULL);
    XIT_CHECK(strstr(text, "F424-WATCH poll 1") != NULL);
    XIT_CHECK(strstr(text, "transition") != NULL);
    XIT_CHECK(strstr(text, "F424-WATCH end  4 poll(s), 5 interval(s)") != NULL);
    XIT_CHECK(strstr(text, "PROBE PRE-TUNE    0xF424 = 0x00") != NULL);
    XIT_CHECK(strstr(text, "PROBE POST-TUNE   0xF424 = 0x00") != NULL);

    (void)fclose(log);
    xit_device_fini(&dev);
}

/* --- [PROBE2] watch configuration bounds and the derived poll cap --------- */

static void probe_watch_config(void)
{
    struct stub stub;
    struct xit_device dev;
    struct xit_probe_reads probe;

    TEST_BEGIN("probe_watch_config");
    stub_up(&stub, &dev);
    xit_probe_reads_init(&probe, &dev, stdout, xit_probe_poll_cap(300u));
    /* v1 defaults when no new flag is given. */
    XIT_CHECK_INT(probe.watch_ms, 300u);
    XIT_CHECK_INT(probe.watch_addr, XIT_PROBE_ADDR_F424);

    /* The brief's range: 0.3..30 s, and a 16-bit XDATA address. */
    XIT_CHECK_INT(xit_probe_reads_set_watch(&probe, 2000u, 0x1234u), XIT_OK);
    XIT_CHECK_INT(probe.watch_ms, 2000u);
    XIT_CHECK_INT(probe.watch_addr, 0x1234u);
    XIT_CHECK_INT(xit_probe_reads_set_watch(&probe, 300u, 0x0000u), XIT_OK);
    XIT_CHECK_INT(xit_probe_reads_set_watch(&probe, 30000u, 0xFFFFu), XIT_OK);

    /* Refused values leave the accepted settings in place. */
    XIT_CHECK_INT(xit_probe_reads_set_watch(&probe, 299u, 0x1234u),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(xit_probe_reads_set_watch(&probe, 30001u, 0x1234u),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(xit_probe_reads_set_watch(&probe, 300u, 0x10000u),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(probe.watch_ms, 30000u);
    XIT_CHECK_INT(probe.watch_addr, 0xFFFFu);

    /* The cap is derived from the duration: enough 10 ms slots for the window
     * plus slack for the status blocks, and monotone in the duration. */
    XIT_CHECK_INT(xit_probe_poll_cap(300u), 124u);
    XIT_CHECK(xit_probe_poll_cap(30000u) > xit_probe_poll_cap(2000u));
    XIT_CHECK(xit_probe_poll_cap(0u) >= 124u);

    xit_device_fini(&dev);
}

/* --- [PROBE3] the three scheduling controls ------------------------------- */

static size_t count_substr(const char *hay, const char *needle)
{
    size_t n = 0u;
    size_t len = strlen(needle);
    const char *p = hay;

    while (len != 0u && (p = strstr(p, needle)) != NULL) {
        n++;
        p += len;
    }
    return n;
}

/* The setter's ranges and the insert/silence conflict; a refused call leaves
 * the accepted schedule untouched. */
static void probe_schedule_config(void)
{
    struct stub stub;
    struct xit_device dev;
    struct xit_probe_reads probe;

    TEST_BEGIN("probe_schedule_config");
    stub_up(&stub, &dev);
    xit_probe_reads_init(&probe, &dev, stdout, xit_probe_poll_cap(1000u));
    XIT_CHECK_INT(probe.status_interval_ms, XIT_PROBE_STATUS_INTERVAL_MS);
    XIT_CHECK_INT(probe.insert_status, 0);
    XIT_CHECK_INT(probe.silent_after, 0);
    XIT_CHECK_INT(xit_probe_schedule_nondefault(&probe), 0);

    XIT_CHECK_INT(xit_probe_reads_set_watch(&probe, 1000u, XIT_PROBE_ADDR_F424),
                  XIT_OK);
    /* The interval range is 0..10000, and 0 is a valid endpoint-only value. */
    XIT_CHECK_INT(xit_probe_reads_set_schedule(&probe, 10001u, 0, 0u, 0, 0u),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(probe.status_interval_ms, XIT_PROBE_STATUS_INTERVAL_MS);
    XIT_CHECK_INT(xit_probe_reads_set_schedule(&probe, 0u, 0, 0u, 0, 0u),
                  XIT_OK);
    XIT_CHECK_INT(probe.status_interval_ms, 0u);
    XIT_CHECK_INT(xit_probe_schedule_nondefault(&probe), 1);
    XIT_CHECK_INT(xit_probe_reads_set_schedule(&probe, 10000u, 0, 0u, 0, 0u),
                  XIT_OK);

    /* Insert/silence are watch-relative: 1000 ms here. */
    XIT_CHECK_INT(xit_probe_reads_set_schedule(&probe, 250u, 1, 1001u, 0, 0u),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(xit_probe_reads_set_schedule(&probe, 250u, 0, 0u, 1, 1001u),
                  XIT_ERR_ARG);
    /* An insert at or after the silence boundary can never fire. */
    XIT_CHECK_INT(xit_probe_reads_set_schedule(&probe, 250u, 1, 500u, 1, 500u),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(xit_probe_reads_set_schedule(&probe, 250u, 1, 501u, 1, 500u),
                  XIT_ERR_ARG);
    /* The refused calls left the previous schedule in place. */
    XIT_CHECK_INT(probe.status_interval_ms, 10000u);
    XIT_CHECK_INT(probe.insert_status, 0);
    XIT_CHECK_INT(probe.silent_after, 0);

    XIT_CHECK_INT(xit_probe_reads_set_schedule(&probe, 250u, 1, 499u, 1, 500u),
                  XIT_OK);
    XIT_CHECK_INT(probe.insert_status, 1);
    XIT_CHECK_INT(probe.insert_status_ms, 499u);
    XIT_CHECK_INT(probe.silent_after, 1);
    XIT_CHECK_INT(probe.silent_after_ms, 500u);
    XIT_CHECK_INT(xit_probe_reads_set_schedule(&probe, 250u, 1, 1000u, 0, 0u),
                  XIT_OK);
    XIT_CHECK_INT(probe.insert_status_ms, 1000u);
    XIT_CHECK_INT(xit_probe_reads_set_schedule(&probe, 250u, 0, 0u, 1, 1000u),
                  XIT_OK);
    XIT_CHECK_INT(probe.silent_after_ms, 1000u);

    xit_device_fini(&dev);
}

/* Endpoint-only: --status-interval-ms 0 must issue no STATUS-WATCH at all, and
 * the one FINAL status block must still be the only status read of the run. */
static void probe_endpoint_only(void)
{
    struct stub stub;
    struct xit_device dev;
    struct xit_probe_reads probe;
    struct xit_tune_probe hooks;
    struct xit_lock_status st;
    FILE *log;
    char text[32768];
    size_t got;

    TEST_BEGIN("probe_endpoint_only");
    stub_up(&stub, &dev);
    log = tmpfile();
    XIT_CHECK(log != NULL);
    if (log == NULL) {
        xit_device_fini(&dev);
        return;
    }

    xit_probe_reads_init(&probe, &dev, log, xit_probe_poll_cap(400u));
    XIT_CHECK_INT(xit_probe_reads_set_watch(&probe, 400u, XIT_PROBE_ADDR_F424),
                  XIT_OK);
    XIT_CHECK_INT(xit_probe_reads_set_schedule(&probe, 0u, 0, 0u, 0, 0u),
                  XIT_OK);
    hooks.before_tune_write = xit_probe_before_tune_write;
    hooks.after_tune_write = xit_probe_after_tune_write;
    hooks.ctx = &probe;
    hooks.before_tune_write(&probe, &dev);
    dev.next_seq = (uint8_t)(dev.next_seq + 1u);
    hooks.after_tune_write(&probe, &dev);

    /* 40 slots, every one a poll; no status block before FINAL. */
    XIT_CHECK_INT(probe.polls, 40u);
    XIT_CHECK_INT(probe.status_samples, 0u);
    XIT_CHECK_INT(probe.status_errors, 0u);
    XIT_CHECK_INT(probe.inserts, 0u);
    XIT_CHECK_INT(probe.status_blocks, 0u);
    XIT_CHECK_INT(probe.aborted, 0);
    XIT_CHECK(probe.t_watch_end_us - probe.t_anchor_us >= 400000u);

    /* FINAL is still exactly one status block (and three labelled reads). */
    (void)memset(&st, 0, sizeof(st));
    XIT_CHECK_INT(xit_probe_final(&probe, &st), XIT_OK);
    XIT_CHECK_INT(probe.status_blocks, 1u);
    XIT_CHECK_INT(st.lock_byte, 0x03u);
    XIT_CHECK_INT(st.status_page[2], 0x03u);

    (void)fflush(log);
    (void)rewind(log);
    got = fread(text, 1u, sizeof(text) - 1u, log);
    text[got] = '\0';
    XIT_CHECK(strstr(text, "WATCH-CONFIG") != NULL);
    XIT_CHECK(strstr(text, "status-interval-ms 0 (endpoint-only)") != NULL);
    XIT_CHECK(strstr(text, "STATUS-WATCH") == NULL);
    XIT_CHECK(strstr(text, "STATUS-INSERT") == NULL);
    XIT_CHECK(strstr(text, "status-samples=0, status-inserts=0") != NULL);
    XIT_CHECK(strstr(text, "PROBE FINAL       0x49E8") != NULL);

    (void)fclose(log);
    xit_device_fini(&dev);
}

/* One insert at the first slot at/after +21 ms: exactly one STATUS-INSERT, no
 * scheduled STATUS-WATCH (endpoint-only), and the insert replaces one poll. */
static void probe_insert_once(void)
{
    struct stub stub;
    struct xit_device dev;
    struct xit_probe_reads probe;
    struct xit_tune_probe hooks;
    FILE *log;
    char text[32768];
    size_t got;

    TEST_BEGIN("probe_insert_once");
    stub_up(&stub, &dev);
    log = tmpfile();
    XIT_CHECK(log != NULL);
    if (log == NULL) {
        xit_device_fini(&dev);
        return;
    }

    xit_probe_reads_init(&probe, &dev, log, xit_probe_poll_cap(300u));
    XIT_CHECK_INT(xit_probe_reads_set_watch(&probe, 300u, XIT_PROBE_ADDR_F424),
                  XIT_OK);
    XIT_CHECK_INT(xit_probe_reads_set_schedule(&probe, 0u, 1, 21u, 0, 0u),
                  XIT_OK);
    hooks.before_tune_write = xit_probe_before_tune_write;
    hooks.after_tune_write = xit_probe_after_tune_write;
    hooks.ctx = &probe;
    hooks.before_tune_write(&probe, &dev);
    dev.next_seq = (uint8_t)(dev.next_seq + 1u);
    hooks.after_tune_write(&probe, &dev);

    /* 30 slots; slot 3 (t=30 ms, the first at/after 21 ms) is the insert, so
     * 29 polls and exactly one insert. */
    XIT_CHECK_INT(probe.polls, 29u);
    XIT_CHECK_INT(probe.inserts, 1u);
    XIT_CHECK_INT(probe.insert_done, 1);
    XIT_CHECK_INT(probe.status_samples, 0u);
    XIT_CHECK_INT(probe.status_blocks, 1u);
    XIT_CHECK_INT(probe.status_errors, 0u);
    XIT_CHECK_INT(probe.aborted, 0);

    (void)fflush(log);
    (void)rewind(log);
    got = fread(text, 1u, sizeof(text) - 1u, log);
    text[got] = '\0';
    XIT_CHECK_INT(count_substr(text, "STATUS-INSERT 1  t="), 1u);
    XIT_CHECK(strstr(text, "STATUS-INSERT 1  t=+3") != NULL);
    XIT_CHECK(strstr(text, "STATUS-WATCH") == NULL);
    XIT_CHECK(strstr(text, "status-samples=0, status-inserts=1") != NULL);

    (void)fclose(log);
    xit_device_fini(&dev);
}

/* --silent-after-ms: no device command at all after the boundary. The fake
 * transport's OUT-frame count is the direct evidence: PRE + POST + 10 polls
 * (slots 0..90 ms) = 12 frames for a 400 ms watch with silence at 100 ms. */
static void probe_silence_stops_polls(void)
{
    struct xit_fake fake;
    struct xit_device dev;
    struct xit_probe_reads probe;
    struct xit_tune_probe hooks;
    FILE *log;
    char text[16384];
    size_t got;

    TEST_BEGIN("probe_silence_stops_polls");
    xit_fake_init(&fake);
    xit_fake_set_payload(&fake, (const uint8_t *)"\x03", 1u);
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);
    log = tmpfile();
    XIT_CHECK(log != NULL);
    if (log == NULL) {
        xit_device_fini(&dev);
        return;
    }

    xit_probe_reads_init(&probe, &dev, log, xit_probe_poll_cap(400u));
    XIT_CHECK_INT(xit_probe_reads_set_watch(&probe, 400u, XIT_PROBE_ADDR_F424),
                  XIT_OK);
    XIT_CHECK_INT(xit_probe_reads_set_schedule(&probe, 0u, 0, 0u, 1, 100u),
                  XIT_OK);
    hooks.before_tune_write = xit_probe_before_tune_write;
    hooks.after_tune_write = xit_probe_after_tune_write;
    hooks.ctx = &probe;
    hooks.before_tune_write(&probe, &dev);
    dev.next_seq = (uint8_t)(dev.next_seq + 1u);
    hooks.after_tune_write(&probe, &dev);

    XIT_CHECK_INT(probe.polls, 10u);
    XIT_CHECK_INT(probe.silence_started, 1);
    XIT_CHECK_INT(probe.status_samples, 0u);
    XIT_CHECK_INT(probe.status_blocks, 0u);
    XIT_CHECK_INT(probe.aborted, 0);
    /* The fake recorded exactly the two bracketing reads and the 10 polls. */
    XIT_CHECK_INT(xit_fake_out_count(&fake), 12u);
    XIT_CHECK(probe.t_watch_end_us - probe.t_anchor_us >= 400000u);

    (void)fflush(log);
    (void)rewind(log);
    got = fread(text, 1u, sizeof(text) - 1u, log);
    text[got] = '\0';
    XIT_CHECK(strstr(text, "WATCH-SILENCE") != NULL);
    XIT_CHECK(strstr(text, "poll(s) 10") != NULL);
    XIT_CHECK(strstr(text, "STATUS-WATCH") == NULL);
    XIT_CHECK(strstr(text, "10 poll(s), 11 interval(s)") != NULL);
    XIT_CHECK(strstr(text, "silent=yes") != NULL);

    (void)fclose(log);
    xit_device_fini(&dev);
}

/* Silence at +0 ms: not even the first poll may be issued. */
static void probe_silence_at_zero(void)
{
    struct xit_fake fake;
    struct xit_device dev;
    struct xit_probe_reads probe;
    struct xit_tune_probe hooks;
    FILE *log;

    TEST_BEGIN("probe_silence_at_zero");
    xit_fake_init(&fake);
    xit_fake_set_payload(&fake, (const uint8_t *)"\x03", 1u);
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);
    log = tmpfile();
    XIT_CHECK(log != NULL);
    if (log == NULL) {
        xit_device_fini(&dev);
        return;
    }

    xit_probe_reads_init(&probe, &dev, log, xit_probe_poll_cap(300u));
    XIT_CHECK_INT(xit_probe_reads_set_watch(&probe, 300u, XIT_PROBE_ADDR_F424),
                  XIT_OK);
    XIT_CHECK_INT(xit_probe_reads_set_schedule(&probe, 250u, 0, 0u, 1, 0u),
                  XIT_OK);
    hooks.before_tune_write = xit_probe_before_tune_write;
    hooks.after_tune_write = xit_probe_after_tune_write;
    hooks.ctx = &probe;
    hooks.before_tune_write(&probe, &dev);
    dev.next_seq = (uint8_t)(dev.next_seq + 1u);
    hooks.after_tune_write(&probe, &dev);

    XIT_CHECK_INT(probe.polls, 0u);
    XIT_CHECK_INT(probe.status_samples, 0u);
    XIT_CHECK_INT(probe.silence_started, 1);
    XIT_CHECK_INT(xit_fake_out_count(&fake), 2u); /* PRE + POST only */
    XIT_CHECK(probe.t_watch_end_us - probe.t_anchor_us >= 300000u);

    (void)fclose(log);
    xit_device_fini(&dev);
}

/* A non-zero interval schedules samples at the first slot at/after each
 * deadline: 320 ms at 100 ms is t=0,100,200,300 (four samples), and each later
 * sample takes its slot from the poll stream (32 slots - 3 = 29 polls). */
static void probe_status_interval_schedule(void)
{
    struct stub stub;
    struct xit_device dev;
    struct xit_probe_reads probe;
    struct xit_tune_probe hooks;
    FILE *log;
    char text[32768];
    size_t got;

    TEST_BEGIN("probe_status_interval_schedule");
    stub_up(&stub, &dev);
    log = tmpfile();
    XIT_CHECK(log != NULL);
    if (log == NULL) {
        xit_device_fini(&dev);
        return;
    }

    xit_probe_reads_init(&probe, &dev, log, xit_probe_poll_cap(320u));
    XIT_CHECK_INT(xit_probe_reads_set_watch(&probe, 320u, XIT_PROBE_ADDR_F424),
                  XIT_OK);
    XIT_CHECK_INT(xit_probe_reads_set_schedule(&probe, 100u, 0, 0u, 0, 0u),
                  XIT_OK);
    hooks.before_tune_write = xit_probe_before_tune_write;
    hooks.after_tune_write = xit_probe_after_tune_write;
    hooks.ctx = &probe;
    hooks.before_tune_write(&probe, &dev);
    dev.next_seq = (uint8_t)(dev.next_seq + 1u);
    hooks.after_tune_write(&probe, &dev);

    XIT_CHECK_INT(probe.status_samples, 4u);
    XIT_CHECK_INT(probe.inserts, 0u);
    XIT_CHECK_INT(probe.status_blocks, 4u);
    XIT_CHECK_INT(probe.polls, 29u);
    XIT_CHECK_INT(probe.status_errors, 0u);

    (void)fflush(log);
    (void)rewind(log);
    got = fread(text, 1u, sizeof(text) - 1u, log);
    text[got] = '\0';
    XIT_CHECK_INT(count_substr(text, "STATUS-WATCH "), 4u);
    XIT_CHECK(strstr(text, "STATUS-WATCH 2  t=+10") != NULL);
    XIT_CHECK(strstr(text, "STATUS-WATCH 3  t=+20") != NULL);
    XIT_CHECK(strstr(text, "STATUS-WATCH 4  t=+30") != NULL);
    XIT_CHECK(strstr(text, "status-samples=4, status-inserts=0") != NULL);

    (void)fclose(log);
    xit_device_fini(&dev);
}

/* --- [PROBE2] STATUS-WATCH samples and the real watch duration ------------- */

static void probe_status_watch(void)
{
    struct stub stub;
    struct xit_device dev;
    struct xit_probe_reads probe;
    struct xit_tune_probe hooks;
    FILE *log;
    char text[16384];
    size_t got;

    TEST_BEGIN("probe_status_watch");
    stub_up(&stub, &dev);
    log = tmpfile();
    XIT_CHECK(log != NULL);
    if (log == NULL) {
        xit_device_fini(&dev);
        return;
    }

    xit_probe_reads_init(&probe, &dev, log, xit_probe_poll_cap(300u));
    XIT_CHECK_INT(xit_probe_reads_set_watch(&probe, 300u, XIT_PROBE_ADDR_F424),
                  XIT_OK);
    hooks.before_tune_write = xit_probe_before_tune_write;
    hooks.after_tune_write = xit_probe_after_tune_write;
    hooks.ctx = &probe;
    hooks.before_tune_write(&probe, &dev);
    dev.next_seq = (uint8_t)(dev.next_seq + 1u);
    hooks.after_tune_write(&probe, &dev);

    /* The stub answers every read with 0x03, so the established status block
     * reports lock 0x03 (locked), AGC 0x03 and the page 03 x5. Sample 1 is at
     * t~0; sample 2 crosses the 250 ms cadence inside the 300 ms window. */
    XIT_CHECK_INT(probe.status_samples, 2u);
    XIT_CHECK_INT(probe.status_errors, 0u);
    XIT_CHECK_INT(probe.have_last_status, 1);
    XIT_CHECK_INT(probe.last_status.lock_byte, 0x03u);
    XIT_CHECK_INT(probe.last_status.status_page[2], 0x03u);
    XIT_CHECK_INT(probe.aborted, 0);
    XIT_CHECK_INT(probe.cap_reached, 0);
    XIT_CHECK_INT(probe.error, XIT_OK);
    /* The loop is paced, so the requested 300 ms window is a real duration. */
    XIT_CHECK(probe.t_watch_end_us - probe.t_anchor_us >= 300000u);
    XIT_CHECK(probe.polls >= 20u);

    (void)fflush(log);
    (void)rewind(log);
    got = fread(text, 1u, sizeof(text) - 1u, log);
    text[got] = '\0';
    XIT_CHECK(strstr(text, "STATUS-WATCH 1  t=+") != NULL);
    XIT_CHECK(strstr(text, "STATUS-WATCH 2  t=+") != NULL);
    XIT_CHECK(strstr(text,
                     "lock 0x03 locked  agc 0x03  page 03 03 03 03 03") != NULL);
    XIT_CHECK(strstr(text, "F424-WATCH end  ") != NULL);

    (void)fclose(log);
    xit_device_fini(&dev);
}

/* --- [PROBE2] the neutral address really goes on the wire ------------------ */

/* The control is only meaningful if the watch's READ_MEM carries 0x1234 while
 * the PRE/POST bracket still carries 0xF424. The stub records the last OUT
 * frame, and f424_pos counts only READ_MEM accesses of 0xF424, so the two
 * facts are directly observable. */
static void probe_watch_addr_wire(void)
{
    struct stub stub;
    struct xit_device dev;
    struct xit_probe_reads probe;
    struct xit_tune_probe hooks;
    FILE *log;

    TEST_BEGIN("probe_watch_addr_wire");
    stub_up(&stub, &dev);
    log = tmpfile();
    XIT_CHECK(log != NULL);
    if (log == NULL) {
        xit_device_fini(&dev);
        return;
    }

    /* Two scripted 0xF424 values: exactly the PRE and POST reads consume them. */
    stub.f424[0] = 0x03u;
    stub.f424[1] = 0x03u;
    stub.f424_len = 2u;
    xit_probe_reads_init(&probe, &dev, log, 2u);
    XIT_CHECK_INT(xit_probe_reads_set_watch(&probe, 300u, 0x1234u), XIT_OK);
    hooks.before_tune_write = xit_probe_before_tune_write;
    hooks.after_tune_write = xit_probe_after_tune_write;
    hooks.ctx = &probe;
    hooks.before_tune_write(&probe, &dev);
    dev.next_seq = (uint8_t)(dev.next_seq + 1u);
    hooks.after_tune_write(&probe, &dev);

    /* Two polls at 0x1234: the last OUT frame is that READ_MEM. */
    XIT_CHECK_INT(probe.polls, 2u);
    XIT_CHECK_INT(stub.last_out[XIT_OUT_OFF_CMD], XIT_CMD_READ_MEM);
    XIT_CHECK_INT(frame_addr32(stub.last_out), 0x1234u);
    /* Only PRE and POST read 0xF424; the watch never did. */
    XIT_CHECK_INT(stub.f424_pos, 2u);
    XIT_CHECK_INT(probe.pre_tune_f424, 0x03u);
    XIT_CHECK_INT(probe.post_tune_f424, 0x03u);

    (void)fclose(log);
    xit_device_fini(&dev);
}

/* --- [PROBE2] the fake's response echo survives recorder overflow ---------- */

/* A long watch emits far more frames than XIT_FAKE_MAX_FRAMES. Before PROBE2
 * the automatic response was built from the last recorded ring entry, so once
 * the ring filled the echoed sequence byte was stale and the run died with
 * XIT_ERR_SEQ (exactly what a >5 s watch hit). The response now echoes the
 * frame just sent, while recording stays capped. */
static void fake_recorder_overflow(void)
{
    struct xit_fake fake;
    struct xit_device dev;
    uint8_t out[XIT_FRAME_MAX];
    uint8_t resp[XIT_FRAME_MAX];
    size_t resp_len = 0u;
    int i;

    TEST_BEGIN("fake_recorder_overflow");
    xit_fake_init(&fake);
    xit_fake_set_payload(&fake, (const uint8_t *)"\x03", 1u);
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);

    for (i = 0; i < 3000; i++) {
        size_t out_len = xit_cmd_read_mem(out, sizeof(out), dev.next_seq, 1u,
                                          XIT_PROBE_ADDR_F424);

        XIT_CHECK(out_len > 0u);
        resp_len = 0u;
        XIT_CHECK_INT(xit_device_exec_raw(&dev, out, out_len, resp,
                                          sizeof(resp), &resp_len),
                      XIT_OK);
        XIT_CHECK_INT(resp_len, 6u);
    }
    /* The diagnostic recorder is capped, the behaviour is not. */
    XIT_CHECK_INT(fake.out_count, XIT_FAKE_MAX_FRAMES);
    XIT_CHECK(fake.out_dropped > 0u);

    xit_device_fini(&dev);
}

/* --- the core hook sits immediately around the 18-byte write --------------- */

static int g_before_calls;
static int g_after_calls;
static uint32_t g_commands_before;
static uint32_t g_commands_after;

static void hook_before(void *ctx, struct xit_device *dev)
{
    (void)ctx;
    g_before_calls++;
    g_commands_before = dev->commands;
}

static void hook_after(void *ctx, struct xit_device *dev)
{
    (void)ctx;
    g_after_calls++;
    g_commands_after = dev->commands;
}

static void probe_hook_placement(void)
{
    struct xit_fake fake;
    struct xit_device dev;
    struct xit_tune_probe hooks;
    size_t count;
    size_t idx = 0u;
    size_t found = 0u;
    size_t i;

    TEST_BEGIN("probe_hook_placement");
    xit_fake_init(&fake);
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);

    g_before_calls = 0;
    g_after_calls = 0;
    g_commands_before = 0u;
    g_commands_after = 0u;
    hooks.before_tune_write = hook_before;
    hooks.after_tune_write = hook_after;
    hooks.ctx = NULL;
    XIT_CHECK_INT(xit_device_set_tune_probe(&dev, &hooks), XIT_OK);

    XIT_CHECK_INT(xit_tune_terrestrial(&dev, 473142000ull), XIT_OK);
    XIT_CHECK_INT(g_before_calls, 1);
    XIT_CHECK_INT(g_after_calls, 1);

    /* Locate the one 18-byte 0x2b write to 0x03c0 and check that the hooks fired
     * with exactly that many completed commands before it and one after it. */
    count = xit_fake_out_count(&fake);
    for (i = 0u; i < count; i++) {
        size_t len = 0u;
        const uint8_t *frame = xit_fake_out_frame(&fake, i, &len);

        if (frame == NULL || len < 7u) {
            continue;
        }
        if (frame[XIT_OUT_OFF_CMD] == (uint8_t)XIT_CMD_REG_WRITE &&
            frame[4] == 18u && frame[5] == 0x03u && frame[6] == 0xC0u) {
            idx = i;
            found++;
        }
    }
    XIT_CHECK_INT(found, 1u);
    XIT_CHECK_INT(g_commands_before, (uint32_t)idx);
    XIT_CHECK_INT(g_commands_after, (uint32_t)(idx + 1u));

    /* Clearing the hook restores the no-probe path: no further calls. */
    XIT_CHECK_INT(xit_device_set_tune_probe(&dev, NULL), XIT_OK);
    XIT_CHECK_INT(xit_tune_terrestrial(&dev, 473142000ull), XIT_OK);
    XIT_CHECK_INT(g_before_calls, 1);
    XIT_CHECK_INT(g_after_calls, 1);

    xit_device_fini(&dev);
}


/* --- [PROBE4] the raw stream analysis ------------------------------------- */

/* The sink is the measurement: every byte is counted on the continuous
 * 188-byte grid, both sync markers are kept apart (0x17 is not corruption),
 * and only the first 64 bytes are copied. */
static void probe_stream_analysis(void)
{
    struct xit_probe_stream ps;
    uint8_t buf[2u * 188u];
    uint8_t zeros[376];

    TEST_BEGIN("probe_stream_analysis");
    xit_probe_stream_init(&ps, stdout);
    XIT_CHECK_STR(xit_probe_stream_verdict(&ps), "STREAM-EMPTY");

    /* One 376-byte buffer: grid positions 0 and 188. */
    (void)memset(buf, 0xAA, sizeof(buf));
    buf[0] = 0x47u;
    buf[188] = 0x17u;
    XIT_CHECK_INT(xit_probe_stream_sink(&ps, buf, sizeof(buf), 0u),
                  XIT_SINK_OK);
    XIT_CHECK_INT(ps.bytes, 376u);
    XIT_CHECK_INT(ps.transfers, 1u);
    XIT_CHECK_INT(ps.grid, 2u);
    XIT_CHECK_INT(ps.sync47, 1u);
    XIT_CHECK_INT(ps.sync17, 1u);
    XIT_CHECK_INT(ps.other, 0u);
    XIT_CHECK_INT(ps.first_len, 64u);
    XIT_CHECK_MEM(ps.first, buf, 64u);
    XIT_CHECK_STR(xit_probe_stream_verdict(&ps), "STREAM-FLOWING");

    /* The grid continues across buffers: global 376 is a grid position, so the
     * 0x47 at the START of the second buffer IS counted; global 564 is the
     * other grid position and holds 0x00. */
    (void)memset(buf, 0x00, sizeof(buf));
    buf[0] = 0x47u;
    XIT_CHECK_INT(xit_probe_stream_sink(&ps, buf, sizeof(buf), 0u),
                  XIT_SINK_OK);
    XIT_CHECK_INT(ps.bytes, 752u);
    XIT_CHECK_INT(ps.transfers, 2u);
    XIT_CHECK_INT(ps.grid, 4u);
    XIT_CHECK_INT(ps.sync47, 2u);
    XIT_CHECK_INT(ps.sync17, 1u);
    XIT_CHECK_INT(ps.other, 1u);
    XIT_CHECK_INT(ps.first_len, 64u);

    /* A short first buffer shifts the second one off the grid: global 100 is
     * not a grid position, global 188 is. */
    xit_probe_stream_init(&ps, stdout);
    (void)memset(zeros, 0x00, 100u);
    zeros[0] = 0x47u;
    XIT_CHECK_INT(xit_probe_stream_sink(&ps, zeros, 100u, 0u), XIT_SINK_OK);
    (void)memset(zeros, 0x00, 100u);
    zeros[0] = 0x47u;   /* global 100: off-grid, must not be counted */
    zeros[88] = 0x47u;  /* global 188: on-grid */
    XIT_CHECK_INT(xit_probe_stream_sink(&ps, zeros, 100u, 0u), XIT_SINK_OK);
    XIT_CHECK_INT(ps.grid, 2u);
    XIT_CHECK_INT(ps.sync47, 2u);
    XIT_CHECK_INT(ps.other, 0u);

    /* No sync marker at all: bytes but no plausible pattern. */
    xit_probe_stream_init(&ps, stdout);
    (void)memset(zeros, 0x00, sizeof(zeros));
    XIT_CHECK_INT(xit_probe_stream_sink(&ps, zeros, sizeof(zeros), 0u),
                  XIT_SINK_OK);
    XIT_CHECK_INT(ps.grid, 2u);
    XIT_CHECK_INT(ps.other, 2u);
    XIT_CHECK_STR(xit_probe_stream_verdict(&ps), "STREAM-GARBAGE");

    /* The first 64 bytes are copied across a buffer boundary. */
    xit_probe_stream_init(&ps, stdout);
    (void)memset(zeros, 0x5A, sizeof(zeros));
    XIT_CHECK_INT(xit_probe_stream_sink(&ps, zeros, 40u, 0u), XIT_SINK_OK);
    XIT_CHECK_INT(xit_probe_stream_sink(&ps, &zeros[40], 40u, 0u),
                  XIT_SINK_OK);
    XIT_CHECK_INT(ps.first_len, 64u);
    XIT_CHECK_INT(ps.first[0], 0x5Au);
    XIT_CHECK_INT(ps.first[63], 0x5Au);
}

/* The schedule proof the brief asks for, on the fake transport's recorded
 * frames: after the watch ends, starting the stream issues no command frame at
 * all, so no status block and no READ_MEM can sit between the two. */
static void probe_stream_no_command_between_watch_and_start(void)
{
    struct xit_fake fake;
    struct xit_fake_stream fstream;
    struct xit_device dev;
    struct xit_probe_reads probe;
    struct xit_tune_probe hooks;
    struct xit_probe_stream ps;
    struct xit_stream_config cfg;
    const struct xit_stream_transport *io;
    uint8_t stream_buf[2u * 188u];
    const uint8_t *last;
    size_t last_len = 0u;
    size_t before;
    FILE *log;

    TEST_BEGIN("probe_stream_no_command_between_watch_and_start");
    xit_fake_init(&fake);
    xit_fake_set_payload(&fake, (const uint8_t *)"\x03", 1u);
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);
    log = tmpfile();
    XIT_CHECK(log != NULL);
    if (log == NULL) {
        xit_device_fini(&dev);
        return;
    }

    /* Endpoint-only 300 ms watch: PRE + POST + 30 polls, no status block. */
    xit_probe_reads_init(&probe, &dev, log, xit_probe_poll_cap(300u));
    XIT_CHECK_INT(xit_probe_reads_set_watch(&probe, 300u, XIT_PROBE_ADDR_F424),
                  XIT_OK);
    XIT_CHECK_INT(xit_probe_reads_set_schedule(&probe, 0u, 0, 0u, 0, 0u),
                  XIT_OK);
    hooks.before_tune_write = xit_probe_before_tune_write;
    hooks.after_tune_write = xit_probe_after_tune_write;
    hooks.ctx = &probe;
    hooks.before_tune_write(&probe, &dev);
    dev.next_seq = (uint8_t)(dev.next_seq + 1u);
    hooks.after_tune_write(&probe, &dev);

    before = xit_fake_out_count(&fake);
    XIT_CHECK_INT(before, 32u);
    last = xit_fake_out_frame(&fake, before - 1u, &last_len);
    XIT_CHECK(last != NULL && last_len >= 10u);
    if (last != NULL && last_len >= 10u) {
        /* The last watch transaction is a poll (READ_MEM), not a status block. */
        XIT_CHECK_INT(last[XIT_OUT_OFF_CMD], XIT_CMD_READ_MEM);
        XIT_CHECK_INT(frame_addr32(last), XIT_PROBE_ADDR_F424);
    }

    /* Start the stream exactly as the runner does: no FINAL call in between. */
    xit_probe_stream_init(&ps, log);
    xit_fake_stream_init(&fstream, stream_buf, sizeof(stream_buf));
    io = xit_fake_stream_transport(&fstream);
    cfg.urb_count = 1u;
    cfg.urb_size = (uint32_t)sizeof(stream_buf);
    cfg.stop_timeout_ms = 100u;
    XIT_CHECK_INT(io->start(io->ctx, xit_probe_stream_sink, &ps, &cfg), XIT_OK);
    /* The decisive assertion: the fake's recorded OUT-frame sequence has not
     * grown by even one frame. */
    XIT_CHECK_INT(xit_fake_out_count(&fake), before);
    XIT_CHECK_INT(xit_fake_stream_pump(&fstream, 2u, sizeof(stream_buf),
                                       XIT_TS_SYNC_WIRE),
                  2);
    XIT_CHECK_INT(xit_fake_out_count(&fake), before);
    XIT_CHECK_INT(io->stop(io->ctx, cfg.stop_timeout_ms), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&fake), before);

    /* The synthetic stream is continuous: 2 x 376 bytes = 4 grid positions,
     * every one the 0x17 wire marker. */
    XIT_CHECK_INT(ps.bytes, 752u);
    XIT_CHECK_INT(ps.transfers, 2u);
    XIT_CHECK_INT(ps.grid, 4u);
    XIT_CHECK_INT(ps.sync17, 4u);
    XIT_CHECK_INT(ps.sync47, 0u);
    XIT_CHECK_INT(ps.other, 0u);
    XIT_CHECK_STR(xit_probe_stream_verdict(&ps), "STREAM-FLOWING");

    (void)fclose(log);
    xit_device_fini(&dev);
}

/* The whole phase function on the fake transport: it starts the stream, pumps
 * two transfers, hits a scripted pump error and stops. The fake's command-frame
 * count must be identical before and after, and the report must carry the
 * schedule proof and the actual verdict. */
struct probe4_stop_pump {
    struct xit_fake_stream *stream;
    size_t urb_size;
    int calls;
};

static int probe4_stop_pump(void *ctx, uint32_t timeout_ms)
{
    struct probe4_stop_pump *sp = (struct probe4_stop_pump *)ctx;

    (void)timeout_ms;
    if (sp->calls >= 2) {
        return XIT_ERR_TIMEOUT; /* ends the phase without waiting a second */
    }
    sp->calls++;
    if (xit_fake_stream_pump(sp->stream, 1u, sp->urb_size,
                             XIT_TS_SYNC_WIRE) < 0) {
        return XIT_ERR_IO;
    }
    return XIT_OK;
}

static void probe_stream_phase_no_command_frames(void)
{
    struct xit_fake fake;
    struct xit_fake_stream fstream;
    struct xit_device dev;
    struct xit_probe_stream ps;
    struct xit_stream_config cfg;
    struct probe4_stop_pump sp;
    const struct xit_stream_transport *io;
    uint8_t stream_buf[2u * 188u];
    uint64_t now;
    size_t before;
    FILE *log;
    char text[65536];
    size_t got;

    TEST_BEGIN("probe_stream_phase_no_command_frames");
    xit_fake_init(&fake);
    xit_fake_set_payload(&fake, (const uint8_t *)"\x03", 1u);
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);
    log = tmpfile();
    XIT_CHECK(log != NULL);
    if (log == NULL) {
        xit_device_fini(&dev);
        return;
    }

    before = xit_fake_out_count(&fake);
    xit_probe_stream_init(&ps, log);
    xit_fake_stream_init(&fstream, stream_buf, sizeof(stream_buf));
    io = xit_fake_stream_transport(&fstream);
    cfg.urb_count = 1u;
    cfg.urb_size = (uint32_t)sizeof(stream_buf);
    cfg.stop_timeout_ms = 100u;
    (void)cfg;
    sp.stream = &fstream;
    sp.urb_size = sizeof(stream_buf);
    sp.calls = 0;
    now = xit_posix_now_us();

    /* The range is refused before the transport is touched. */
    XIT_CHECK_INT(xit_probe_stream_after_watch(&ps, &dev, io, 0u,
                                               (uint32_t)sizeof(stream_buf),
                                               now, now, dev.commands,
                                               probe4_stop_pump, &sp),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(xit_probe_stream_after_watch(&ps, &dev, io, 61u,
                                               (uint32_t)sizeof(stream_buf),
                                               now, now, dev.commands,
                                               probe4_stop_pump, &sp),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(fstream.started, 0);

    XIT_CHECK_INT(xit_probe_stream_after_watch(&ps, &dev, io, 1u,
                                               (uint32_t)sizeof(stream_buf),
                                               now, now, dev.commands,
                                               probe4_stop_pump, &sp),
                  XIT_ERR_TIMEOUT);
    XIT_CHECK_INT(xit_fake_out_count(&fake), before);
    XIT_CHECK_INT(ps.bytes, 2u * sizeof(stream_buf));
    XIT_CHECK_INT(ps.transfers, 2u);
    XIT_CHECK_INT(ps.grid, 4u);
    XIT_CHECK_INT(ps.sync17, 4u);
    XIT_CHECK_STR(xit_probe_stream_verdict(&ps), "STREAM-FLOWING");

    (void)fflush(log);
    (void)rewind(log);
    got = fread(text, 1u, sizeof(text) - 1u, log);
    text[got] = '\0';
    XIT_CHECK(strstr(text, "0 command frame(s) between watch end and stream "
                           "start") != NULL);
    XIT_CHECK(strstr(text, "stream verdict    STREAM-FLOWING") != NULL);
    XIT_CHECK(strstr(text, "STREAM-AFTER-WATCH pump failed: transport "
                           "timeout") != NULL);

    (void)fclose(log);
    xit_device_fini(&dev);
}

/* --- [TAKEOVER] the POST-TAKEOVER label ----------------------------------- */

/* The handover mode reuses the four-read set unchanged: same READ_MEM frames,
 * same addresses, same order, same return value. Only the label differs, and
 * the default (no --takeover) stays POST-INIT. */
static void probe_takeover_label(void)
{
    static const uint32_t addrs[4] = {
        XIT_PROBE_ADDR_CHIPID, XIT_PROBE_ADDR_DEMODID, XIT_PROBE_ADDR_GATE,
        XIT_PROBE_ADDR_F424
    };
    struct xit_fake fake;
    struct xit_device dev;
    struct xit_probe_reads probe;
    FILE *log;
    char text[8192];
    size_t got;
    size_t i;

    TEST_BEGIN("probe_takeover_label");
    xit_fake_init(&fake);
    xit_fake_set_payload(&fake, (const uint8_t *)"\x03", 1u);
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);
    log = tmpfile();
    XIT_CHECK(log != NULL);
    if (log == NULL) {
        xit_device_fini(&dev);
        return;
    }

    xit_probe_reads_init(&probe, &dev, log, 4u);
    XIT_CHECK_INT(probe.takeover, 0);
    XIT_CHECK_INT(xit_probe_reads_set_takeover(&probe, 1), XIT_OK);
    XIT_CHECK_INT(probe.takeover, 1);
    XIT_CHECK_INT(xit_probe_post_init(&probe), XIT_OK);
    XIT_CHECK_INT(probe.reads, 4u);
    XIT_CHECK_INT(xit_fake_out_count(&fake), 4u);
    for (i = 0u; i < 4u; i++) {
        size_t len = 0u;
        const uint8_t *f = xit_fake_out_frame(&fake, i, &len);
        uint32_t addr;

        XIT_CHECK(f != NULL);
        if (f == NULL || len < 10u) {
            continue;
        }
        XIT_CHECK_INT(f[XIT_OUT_OFF_CMD], XIT_CMD_READ_MEM);
        addr = ((uint32_t)f[6] << 24) | ((uint32_t)f[7] << 16) |
               ((uint32_t)f[8] << 8) | (uint32_t)f[9];
        XIT_CHECK_INT(addr, addrs[i]);
    }
    (void)fflush(log);
    (void)rewind(log);
    got = fread(text, 1u, sizeof(text) - 1u, log);
    text[got] = '\0';
    XIT_CHECK_INT(count_substr(text, "PROBE POST-TAKEOVER "), 4u);
    XIT_CHECK(strstr(text, "PROBE POST-INIT") == NULL);

    /* Default: the same call, the original label, four reads. */
    (void)fclose(log);
    log = tmpfile();
    XIT_CHECK(log != NULL);
    if (log != NULL) {
        xit_probe_reads_init(&probe, &dev, log, 4u);
        XIT_CHECK_INT(probe.takeover, 0);
        XIT_CHECK_INT(xit_probe_post_init(&probe), XIT_OK);
        XIT_CHECK_INT(probe.reads, 4u);
        (void)fflush(log);
        (void)rewind(log);
        got = fread(text, 1u, sizeof(text) - 1u, log);
        text[got] = '\0';
        XIT_CHECK_INT(count_substr(text, "PROBE POST-INIT "), 4u);
        XIT_CHECK(strstr(text, "POST-TAKEOVER") == NULL);
        (void)fclose(log);
    }

    xit_device_fini(&dev);
}

/* --- [PROBE4] the endpoint double-read ------------------------------------ */

/* Two status blocks, start-to-start at least 100 ms apart, both printed as
 * FINAL-STATUS-1/2 with the agreement line. Default off is checked separately
 * by probe_endpoint_only (one block) and probe_double_read_default_off. */
static void probe_endpoint_double_read(void)
{
    struct xit_fake fake;
    struct xit_device dev;
    struct xit_probe_reads probe;
    struct xit_lock_status st;
    FILE *log;
    char text[131072];
    size_t got;
    uint64_t t0;
    uint64_t t1;
    int rc;

    TEST_BEGIN("probe_endpoint_double_read");
    xit_fake_init(&fake);
    xit_fake_set_payload(&fake, (const uint8_t *)"\x03", 1u);
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);
    log = tmpfile();
    XIT_CHECK(log != NULL);
    if (log == NULL) {
        xit_device_fini(&dev);
        return;
    }

    xit_probe_reads_init(&probe, &dev, log, 4u);
    probe.t_anchor_us = xit_posix_now_us();
    XIT_CHECK_INT(xit_probe_reads_set_double_read(&probe, 1), XIT_OK);
    XIT_CHECK_INT(probe.endpoint_double_read, 1);

    (void)memset(&st, 0, sizeof(st));
    t0 = xit_posix_now_us();
    rc = xit_probe_final(&probe, &st);
    t1 = xit_posix_now_us();
    XIT_CHECK_INT(rc, XIT_OK);
    XIT_CHECK_INT(probe.status_blocks, 2u);
    XIT_CHECK_INT(probe.have_final_status1, 1);
    XIT_CHECK_INT(probe.have_final_status2, 1);
    XIT_CHECK_INT(st.lock_byte, 0x03u);
    XIT_CHECK_INT(st.status_page[2], 0x03u);
    /* Start-to-start spacing: at least the requested 100 ms, and not a wild
     * multiple of it on the instant fake transport. */
    XIT_CHECK(probe.t_final_status2_us >= probe.t_final_status1_us);
    XIT_CHECK(probe.t_final_status2_us - probe.t_final_status1_us >= 100000u);
    XIT_CHECK(probe.t_final_status2_us - probe.t_final_status1_us < 2000000u);
    XIT_CHECK(t1 - t0 >= 100000u);

    (void)fflush(log);
    (void)rewind(log);
    got = fread(text, 1u, sizeof(text) - 1u, log);
    text[got] = '\0';
    XIT_CHECK_INT(count_substr(text, "FINAL-STATUS-1  t="), 1u);
    XIT_CHECK_INT(count_substr(text, "FINAL-STATUS-2  t="), 1u);
    XIT_CHECK_INT(count_substr(text, "lock 0x03 locked  agc 0x03  "
                                      "page 03 03 03 03 03"), 2u);
    XIT_CHECK(strstr(text, "FINAL-STATUS-AGREE  yes") != NULL);

    (void)fclose(log);
    xit_device_fini(&dev);
}

/* Default off: exactly the one status block PROBE3 had, no FINAL-STATUS lines. */
static void probe_double_read_default_off(void)
{
    struct xit_fake fake;
    struct xit_device dev;
    struct xit_probe_reads probe;
    struct xit_lock_status st;
    FILE *log;
    char text[32768];
    size_t got;

    TEST_BEGIN("probe_double_read_default_off");
    xit_fake_init(&fake);
    xit_fake_set_payload(&fake, (const uint8_t *)"\x03", 1u);
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);
    log = tmpfile();
    XIT_CHECK(log != NULL);
    if (log == NULL) {
        xit_device_fini(&dev);
        return;
    }

    xit_probe_reads_init(&probe, &dev, log, 4u);
    XIT_CHECK_INT(probe.endpoint_double_read, 0);
    XIT_CHECK_INT(xit_probe_final(&probe, &st), XIT_OK);
    XIT_CHECK_INT(probe.status_blocks, 1u);
    XIT_CHECK_INT(probe.have_final_status1, 1);
    XIT_CHECK_INT(probe.have_final_status2, 0);

    (void)fflush(log);
    (void)rewind(log);
    got = fread(text, 1u, sizeof(text) - 1u, log);
    text[got] = '\0';
    XIT_CHECK(strstr(text, "FINAL-STATUS") == NULL);

    (void)fclose(log);
    xit_device_fini(&dev);
}

TEST_MAIN_BEGIN()
    RUN(probe_watch_transitions);
    RUN(probe_watch_config);
    RUN(probe_schedule_config);
    RUN(probe_endpoint_only);
    RUN(probe_insert_once);
    RUN(probe_silence_stops_polls);
    RUN(probe_silence_at_zero);
    RUN(probe_status_interval_schedule);
    RUN(probe_status_watch);
    RUN(probe_watch_addr_wire);
    RUN(fake_recorder_overflow);
    RUN(probe_hook_placement);
    RUN(probe_stream_analysis);
    RUN(probe_stream_no_command_between_watch_and_start);
    RUN(probe_stream_phase_no_command_frames);
    RUN(probe_takeover_label);
    RUN(probe_endpoint_double_read);
    RUN(probe_double_read_default_off);
TEST_MAIN_END()
