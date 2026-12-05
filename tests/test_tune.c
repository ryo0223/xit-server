/* test_tune.c - tune formulas, tune procedures, band select, the pre-tune demod
 * block (BRIEF-CCP3), lock status, and the CCP-20/CCP-25 warm retune
 * compositions plus the CCP-25 satellite TSID table.
 *
 * The whole tune procedure runs against the fake transport, so the frames that a
 * real device would receive are inspected byte for byte without any hardware.
 */
#include <stdlib.h>

#include "test.h"

#include "xit/xit_config.h"
#include "xit/xit_checksum.h"
#include "xit/xit_device.h"
#include "xit/xit_frame.h"
#include "xit/xit_log.h" /* [CCP-25] the unknown-TSID fallback note */
#include "xit/xit_protocol.h"
#include "xit/xit_tune.h"
#include "xit/xit_tune_retune.h"
#include "xit/xit_tune_tsid.h" /* [CCP-25] the curated satellite TSID table */
#include "xit_fake.h"
#include "xit_generated.h" /* [CCP-25] xit_sat_pretune_table / xit_terr_pretune_table */

/* Large (about 70 KiB): static, never on the stack. */
static struct xit_fake g_fake;
static struct xit_device g_dev;

static void device_up(void)
{
    xit_fake_init(&g_fake);
    XIT_CHECK_INT(xit_device_init(&g_dev, xit_fake_transport(&g_fake), NULL),
                  XIT_OK);
}

/* [CCP-5] Device whose running sequence starts at `seq`. Used so a tune that
 * skips a seven-frame preamble can be compared frame for frame (sequence byte and
 * checksum included) with the same tune run after that preamble. */
static void device_up_at(uint8_t seq)
{
    struct xit_device_config cfg;

    cfg.initial_seq = seq;
    cfg.max_retries = (uint8_t)XIT_DEFAULT_MAX_RETRIES;
    cfg.command_timeout_ms = 0u;
    xit_fake_init(&g_fake);
    XIT_CHECK_INT(xit_device_init(&g_dev, xit_fake_transport(&g_fake), &cfg),
                  XIT_OK);
}

static void device_down(void)
{
    xit_device_fini(&g_dev);
}

/* [CCP-24] The offline transport used by the once-per-session history cases.
 *
 * The plain fake backend cannot carry a CCP-13 live conversation: its automatic
 * response has one fixed payload length for every command, while the live driver
 * reads the 0xd8e6 doorbell (1 byte) and the 0x4956 fill counter (2 bytes) and
 * refuses a short or over-long answer. This transport therefore answers every
 * READ_MEM at exactly the requested length, big-endian 0x00ff (255, a value that
 * passes both fill gates), status 0; every other command gets an empty status-0
 * response, exactly as the fake's automatic responder does. It also records the
 * OUT frames, so a case can census the 0x33/0x34 conversation block in the span
 * of one tune. */
#define LIVE_IO_MAX_FRAMES 1024u

struct live_io {
    struct xit_cmd_transport io;
    uint8_t last_seq;
    uint8_t last_cmd;
    size_t last_read_n;
    uint8_t out_frame[LIVE_IO_MAX_FRAMES][XIT_FRAME_MAX];
    size_t out_len[LIVE_IO_MAX_FRAMES];
    size_t out_count;
};

static struct live_io g_live_io;

static int live_io_out(void *ctx, uint8_t ep, const void *data, size_t len,
                       uint32_t timeout_ms)
{
    struct live_io *io = (struct live_io *)ctx;
    const uint8_t *out = (const uint8_t *)data;

    (void)timeout_ms;
    if (io == NULL || out == NULL || ep != XIT_EP_CMD_OUT ||
        len < (size_t)(XIT_FRAME_HDR + XIT_FRAME_CS)) {
        return XIT_ERR_ARG;
    }
    io->last_seq = out[XIT_OUT_OFF_SEQ];
    io->last_cmd = out[XIT_OUT_OFF_CMD];
    io->last_read_n = 0u;
    if (io->last_cmd == XIT_CMD_READ_MEM && len > XIT_OUT_OFF_ARGS) {
        io->last_read_n = out[XIT_OUT_OFF_ARGS];
    }
    if (io->out_count < LIVE_IO_MAX_FRAMES) {
        (void)memcpy(io->out_frame[io->out_count], out, len);
        io->out_len[io->out_count] = len;
        io->out_count++;
    }
    return XIT_OK;
}

static int live_io_in(void *ctx, uint8_t ep, void *data, size_t cap,
                      size_t *actual, uint32_t timeout_ms)
{
    struct live_io *io = (struct live_io *)ctx;
    uint8_t *in = (uint8_t *)data;
    size_t n;
    size_t total;
    uint16_t cs;
    size_t i;

    (void)timeout_ms;
    if (io == NULL || in == NULL || actual == NULL ||
        ep != XIT_EP_CMD_IN) {
        return XIT_ERR_ARG;
    }
    n = (io->last_cmd == XIT_CMD_READ_MEM) ? io->last_read_n : 0u;
    total = 3u + n + XIT_FRAME_CS; /* len + seq + status + data + cs */
    if (cap < total) {
        return XIT_ERR_SPACE;
    }
    in[0] = (uint8_t)(total - 1u);
    in[XIT_IN_OFF_SEQ] = io->last_seq;
    in[XIT_IN_OFF_STATUS] = 0u;
    for (i = 0u; i < n; i++) {
        in[XIT_IN_OFF_DATA + i] = (i + 1u == n) ? 0xFFu : 0x00u;
    }
    cs = xit_checksum(in, total);
    in[total - 2u] = (uint8_t)(cs >> 8);
    in[total - 1u] = (uint8_t)(cs & 0xFFu);
    *actual = total;
    io->last_read_n = 0u;
    return XIT_OK;
}

static void live_io_up(void)
{
    (void)memset(&g_live_io, 0, sizeof(g_live_io));
    g_live_io.io.ctx = &g_live_io;
    g_live_io.io.bulk_out = live_io_out;
    g_live_io.io.bulk_in = live_io_in;
    XIT_CHECK_INT(xit_device_init(&g_dev, &g_live_io.io, NULL), XIT_OK);
}

static void live_io_down(void)
{
    xit_device_fini(&g_dev);
}

/* Counts the card conversation block (0x33 CARD_READ / 0x34 CARD_WRITE) in the
 * OUT-frame span [from, to). The cold composition itself contains none. */
static size_t live_io_conv_frames(size_t from, size_t to)
{
    size_t i;
    size_t n = 0u;

    if (to > g_live_io.out_count) {
        to = g_live_io.out_count;
    }
    for (i = from; i < to; i++) {
        if (g_live_io.out_len[i] < 3u) {
            continue;
        }
        if (g_live_io.out_frame[i][2] == XIT_CMD_CARD_READ ||
            g_live_io.out_frame[i][2] == XIT_CMD_CARD_WRITE) {
            n++;
        }
    }
    return n;
}

/* [CCP-24] The zero history is the reset state: this mirrors tune_history_reset()
 * in the FFI job layer, which clears these four fields on init and on open. */
static void history_clear(struct xit_tune_history *history)
{
    history->completed = 0u;
    history->last_band = 0u;
    history->last_band_valid = 0u;
    history->terr_conv_done = 0u;
}

/* [CCP-25] The warm state T-COMP/T-HIST set up directly: one completed tune of
 * `band` since init/open. The composition cases do not need a real previous
 * tune; the selector only reads these fields. */
static void history_set_warm(struct xit_tune_history *history,
                             enum xit_band band)
{
    history_clear(history);
    history->completed = 1u;
    history->last_band = (uint8_t)band;
    history->last_band_valid = 1u;
}

/* [CCP-25] One tune through the exact entry point job_tune calls, with the FFI's
 * skip_preamble = 1. Keeps the history plumbing identical in every case. */
static int run_tune_history(enum xit_band band, uint64_t freq_hz,
                            enum xit_tune_conv conv,
                            enum xit_pretune_delays delays,
                            struct xit_tune_history *history)
{
    struct xit_tune_params params;

    params.freq_hz = freq_hz;
    params.skip_preamble = 1u;
    return xit_tune_params_conv_delays_history(&g_dev, band, &params, conv,
                                               delays, history);
}

/* [CCP-24] The job layer's libusb terrestrial selection, kept in one place so the
 * cases exercise the same expression job_tune uses. */
static enum xit_tune_conv history_terr_selection(
    const struct xit_tune_history *history)
{
    return (history->terr_conv_done != 0u) ? XIT_TUNE_CONV_OFF
                                           : XIT_TUNE_CONV_LIVE_TERR;
}

/* BRIEF-CCP2 §B: the fixed 14-command XDATA/0x03c8 run-up before every tune. */
#define RUNUP_STEPS 14u

/* BRIEF-CCP3 §1: d8c5=01 then d8c4=01 precede the CCP-2 five-write band
 * select, so band select emits seven frames and still no delay. */
#define BAND_SELECT_STEPS 7u

/* BRIEF-CCP3 §2: the per-band pre-tune demod block lengths, taken from the
 * artifact line counts (artifacts/ccp3-pretune-terrestrial.txt 184 events,
 * artifacts/ccp3-pretune-satellite.txt 157 events). The constants are
 * deliberately literal: the test checks the emitted frames against the
 * artifacts, not against the generated table's own count macro. */
#define PRETUNE_TERR_STEPS 184u
#define PRETUNE_SAT_STEPS 157u

/* BRIEF-CCP10 §5: the fixed satellite postamble that follows the 17-step
 * script — 6 register writes, 2 one-byte XDATA toggles and 1 discarded read,
 * in the order both BS captures carry after the script's last step. Literal,
 * like the counts above: the frame checks below do not take it from the
 * generated table's own macro. */
#define SAT_POST_STEPS 9u

/* BRIEF-CCP11: the terrestrial tune path is 233 frames (184 pre-tune + 14
 * run-up + 22 preamble + 1 tune + 12 postamble). The pre-CCP-11 count was 231;
 * the two one-byte XDATA toggles bracketing the postamble's A9 write are the
 * only addition. Literal, like the counts above. */
#define TERR_TUNE_FRAMES 233u

/* [CCP-25] The warm same-band satellite composition: 9-op prefix + 17-row
 * script + 9-row postamble (DESIGN-CCP25 sections 1.7 and Appendix C). */
#define WARM_SAT_FRAMES 35u

/* BRIEF-CCP12: the captured lock-poll cycle is five frames (two 0x03c8 writes
 * bracketing the two 0xf424 toggles, then the status read); only the first
 * write's selector byte differs by band. Literal, like the counts above. */
#define POLL_FRAMES 5u

/* The two captured poll window selectors, [A 8.3] / [A 9.2]. */
#define POLL_SELECTOR_TERRESTRIAL 0x60u
#define POLL_SELECTOR_SATELLITE 0xA0u

struct runup_expect {
    uint8_t cmd;
    uint32_t addr;
    size_t n;
    uint8_t data[2];
};

static const struct runup_expect g_runup[RUNUP_STEPS] = {
    {XIT_CMD_WRITE_MEM, 0x0000F424u, 1u, {0x01u, 0x00u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 1u, {0xA9u, 0x00u}},
    {XIT_CMD_WRITE_MEM, 0x0000F424u, 1u, {0x00u, 0x00u}},
    {XIT_CMD_REG_READ, 0x03C8u, 1u, {0x00u, 0x00u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0x00u, 0x00u}},
    {XIT_CMD_WRITE_MEM, 0x0000F424u, 1u, {0x01u, 0x00u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 1u, {0xC4u, 0x00u}},
    {XIT_CMD_WRITE_MEM, 0x0000F424u, 1u, {0x00u, 0x00u}},
    {XIT_CMD_REG_READ, 0x03C8u, 1u, {0x00u, 0x00u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0x00u, 0x00u}},
    {XIT_CMD_WRITE_MEM, 0x0000F424u, 1u, {0x01u, 0x00u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 1u, {0x81u, 0x00u}},
    {XIT_CMD_WRITE_MEM, 0x0000F424u, 1u, {0x00u, 0x00u}},
    {XIT_CMD_REG_READ, 0x03C8u, 1u, {0x00u, 0x00u}},
};

/* Asserts frames [base, base + RUNUP_STEPS) command-for-command. */
static void check_runup(size_t base)
{
    size_t i;

    for (i = 0u; i < RUNUP_STEPS; i++) {
        const struct runup_expect *e = &g_runup[i];
        const uint8_t *frame;
        size_t len = 0;
        size_t j;

        frame = xit_fake_out_frame(&g_fake, base + i, &len);
        XIT_CHECK(frame != NULL);
        if (frame == NULL) {
            continue;
        }
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
        XIT_CHECK_INT(frame[2], e->cmd);
        XIT_CHECK_INT(frame[4], e->n);
        if (e->cmd == XIT_CMD_WRITE_MEM) {
            XIT_CHECK_INT(len, 13); /* 4 header + 7 args + 2 checksum */
            XIT_CHECK_INT(frame[5], XIT_MEM_SPACE);
            XIT_CHECK_INT((uint32_t)frame[6] << 24 | (uint32_t)frame[7] << 16 |
                              (uint32_t)frame[8] << 8 | (uint32_t)frame[9],
                          e->addr);
            XIT_CHECK_INT(frame[10], e->data[0]);
        } else {
            XIT_CHECK_INT((uint32_t)frame[5] << 8 | (uint32_t)frame[6], e->addr);
            if (e->cmd == XIT_CMD_REG_WRITE) {
                XIT_CHECK_INT(len, 9 + e->n); /* 4 + 1 + 2 + n + 2 */
                for (j = 0u; j < e->n; j++) {
                    XIT_CHECK_INT(frame[7 + j], e->data[j]);
                }
            } else {
                XIT_CHECK_INT(len, 9); /* 4 + 1 + 2 + 2 */
            }
        }
    }
}

/* Asserts one pre-tune block frame: a one-byte 0x01 XDATA write. */
static void check_pretune_xdata(size_t index, uint32_t addr, uint8_t value)
{
    const uint8_t *frame;
    size_t len = 0;

    frame = xit_fake_out_frame(&g_fake, index, &len);
    XIT_CHECK(frame != NULL);
    if (frame == NULL) {
        return;
    }
    XIT_CHECK(xit_frame_checksum_ok(frame, len));
    XIT_CHECK_INT(len, 13); /* 4 header + 7 args + 2 checksum */
    XIT_CHECK_INT(frame[2], XIT_CMD_WRITE_MEM);
    XIT_CHECK_INT(frame[4], 1);
    XIT_CHECK_INT(frame[5], XIT_MEM_SPACE);
    XIT_CHECK_INT((uint32_t)frame[6] << 24 | (uint32_t)frame[7] << 16 |
                      (uint32_t)frame[8] << 8 | (uint32_t)frame[9],
                  addr);
    XIT_CHECK_INT(frame[10], value);
}

/* Asserts one pre-tune block frame: a 0x2b register write of `n` bytes. */
static void check_pretune_regw(size_t index, uint16_t addr,
                               const uint8_t *data, size_t n)
{
    const uint8_t *frame;
    size_t len = 0;
    size_t i;

    frame = xit_fake_out_frame(&g_fake, index, &len);
    XIT_CHECK(frame != NULL);
    if (frame == NULL) {
        return;
    }
    XIT_CHECK(xit_frame_checksum_ok(frame, len));
    XIT_CHECK_INT(len, 9u + n); /* 4 + 1 + 2 + n + 2 */
    XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
    XIT_CHECK_INT(frame[4], n);
    XIT_CHECK_INT((uint32_t)frame[5] << 8 | (uint32_t)frame[6], addr);
    for (i = 0u; i < n; i++) {
        XIT_CHECK_INT(frame[7 + i], data[i]);
    }
}

/* [CCP-5] Snapshot of a tune composition, for the "flag clear is byte-for-byte
 * today's sequence" check. The longest composition in this file is 240 frames
 * (7 band-select + 233 terrestrial); 256 is deliberate headroom. */
#define SNAP_FRAMES 256u

static uint8_t g_snap_frame[SNAP_FRAMES][XIT_FRAME_MAX];
static size_t g_snap_len[SNAP_FRAMES];

/* Copies every frame the fake currently holds into the snapshot and returns the
 * frame count. The fake is re-initialised between runs, so the copy must happen
 * before device_down()/device_up(). */
static size_t snapshot_frames(void)
{
    size_t count = xit_fake_out_count(&g_fake);
    size_t i;

    if (count > SNAP_FRAMES) {
        count = SNAP_FRAMES;
    }
    for (i = 0u; i < count; i++) {
        const uint8_t *frame;
        size_t len = 0u;

        frame = xit_fake_out_frame(&g_fake, i, &len);
        if (frame == NULL || len > (size_t)XIT_FRAME_MAX) {
            g_snap_len[i] = 0u;
            continue;
        }
        g_snap_len[i] = len;
        (void)memcpy(g_snap_frame[i], frame, len);
    }
    return count;
}

/* [CCP-25] A second independent frame snapshot, so a test can compare two whole
 * compositions (the pre-change baseline shape and the patched run) without
 * sharing the CCP-5 g_snap buffers. */
struct frame_log {
    uint8_t frame[SNAP_FRAMES][XIT_FRAME_MAX];
    size_t len[SNAP_FRAMES];
    size_t count;
};

static struct frame_log g_frame_log_a;
static struct frame_log g_frame_log_b;

static void frame_log_take(struct frame_log *log)
{
    size_t count = xit_fake_out_count(&g_fake);
    size_t i;

    log->count = (count > SNAP_FRAMES) ? SNAP_FRAMES : count;
    for (i = 0u; i < log->count; i++) {
        const uint8_t *frame;
        size_t len = 0u;

        frame = xit_fake_out_frame(&g_fake, i, &len);
        if (frame == NULL || len > (size_t)XIT_FRAME_MAX) {
            log->len[i] = 0u;
            continue;
        }
        log->len[i] = len;
        (void)memcpy(log->frame[i], frame, len);
    }
}

/* Returns the number of differing frames (or (size_t)-1 when the counts differ)
 * and the total number of differing payload bytes in *diff_bytes. The two
 * trailing checksum bytes are excluded: a payload change necessarily changes
 * them, and the composition claims are about the bytes the device interprets. */
static size_t frame_log_diff(const struct frame_log *a,
                             const struct frame_log *b, size_t *diff_bytes)
{
    size_t frames = 0u;
    size_t bytes = 0u;
    size_t i;
    size_t j;

    *diff_bytes = 0u;
    if (a->count != b->count) {
        return (size_t)-1;
    }
    for (i = 0u; i < a->count; i++) {
        int differs = 0;

        if (a->len[i] != b->len[i]) {
            differs = 1;
            bytes += (a->len[i] > b->len[i]) ? (a->len[i] - b->len[i])
                                             : (b->len[i] - a->len[i]);
        } else {
            for (j = 0u; j + 2u < a->len[i]; j++) {
                if (a->frame[i][j] != b->frame[i][j]) {
                    bytes++;
                    differs = 1;
                }
            }
        }
        if (differs != 0) {
            frames++;
        }
    }
    *diff_bytes = bytes;
    return frames;
}

/* [CCP-25] Captures the core's optional log hook. The unknown-field cold tune
 * must emit exactly one XIT_LOG_ERROR note with the field in `a` and the TSID
 * tag in `b` (DESIGN-CCP25 4.3). */
struct log_capture {
    size_t count;
    int event;
    int a;
    int b;
};

static struct log_capture g_log_capture;

static void capture_log_event(void *ctx, int event, int a, int b)
{
    (void)ctx;
    if (event != XIT_LOG_ERROR) {
        return; /* the device logs one XIT_LOG_CMD per frame; ignore those */
    }
    g_log_capture.count++;
    g_log_capture.event = event;
    g_log_capture.a = a;
    g_log_capture.b = b;
}

static void capture_log_reset(void)
{
    g_log_capture.count = 0u;
    g_log_capture.event = XIT_LOG_NONE;
    g_log_capture.a = 0;
    g_log_capture.b = 0;
}

/* True for a CCP-2 preamble frame: a one-byte XDATA write to d8c5/d8c4/d8c3/
 * d8b0/d8b1/d8af. */
static int frame_is_band_select_write(const uint8_t *frame, size_t len)
{
    uint32_t addr;

    /* 4 header + n + space + addr32 + 1 data byte + 2 checksum. */
    if (frame == NULL || len < 13u) {
        return 0;
    }
    if (frame[2] != XIT_CMD_WRITE_MEM) {
        return 0;
    }
    if (frame[4] != 1u || frame[5] != XIT_MEM_SPACE) {
        return 0;
    }
    addr = ((uint32_t)frame[6] << 24) | ((uint32_t)frame[7] << 16) |
           ((uint32_t)frame[8] << 8) | (uint32_t)frame[9];
    return addr == 0x0000D8C5u || addr == 0x0000D8C4u || addr == 0x0000D8C3u ||
           addr == 0x0000D8B0u || addr == 0x0000D8B1u || addr == 0x0000D8AFu;
}

/* [CCP-5] Checks one band's parameter-struct contract:
 *   1. today's composition (xit_band_select then the two-argument procedure)
 *      is the snapshot;
 *   2. skip_preamble == 0 reproduces the snapshot byte for byte;
 *   3. skip_preamble != 0 drops exactly the seven preamble frames, emits no
 *      band-select write, and its first REGW is the pre-tune block's first
 *      REGW (0x03cc <- 00 00). */
static void check_tune_params_band(enum xit_band band, uint64_t freq_hz,
                                   size_t pretune_steps, size_t tail_steps)
{
    struct xit_tune_params params;
    size_t with_preamble;
    size_t tune_only;
    size_t first_regw = 0u;
    size_t band_writes = 0u;
    int have_regw = 0;
    size_t i;
    int rc;

    device_up();
    XIT_CHECK_INT(xit_band_select(&g_dev, band), XIT_OK);
    rc = (band == XIT_BAND_ISDBS) ? xit_tune_satellite(&g_dev, freq_hz)
                                  : xit_tune_terrestrial(&g_dev, freq_hz);
    XIT_CHECK_INT(rc, XIT_OK);
    with_preamble = snapshot_frames();
    XIT_CHECK_INT(with_preamble, BAND_SELECT_STEPS + pretune_steps + RUNUP_STEPS +
                                     tail_steps);
    device_down();

    device_up();
    params.freq_hz = freq_hz;
    params.skip_preamble = 0u;
    rc = (band == XIT_BAND_ISDBS)
             ? xit_tune_satellite_params(&g_dev, &params)
             : xit_tune_terrestrial_params(&g_dev, &params);
    XIT_CHECK_INT(rc, XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), with_preamble);
    for (i = 0u; i < with_preamble; i++) {
        const uint8_t *frame;
        size_t len = 0u;

        frame = xit_fake_out_frame(&g_fake, i, &len);
        XIT_CHECK(frame != NULL);
        if (frame == NULL) {
            continue;
        }
        XIT_CHECK_INT(len, g_snap_len[i]);
        XIT_CHECK_MEM(frame, g_snap_frame[i], len);
    }
    device_down();

    device_up_at((uint8_t)BAND_SELECT_STEPS);
    params.skip_preamble = 1u;
    rc = (band == XIT_BAND_ISDBS)
             ? xit_tune_satellite_params(&g_dev, &params)
             : xit_tune_terrestrial_params(&g_dev, &params);
    XIT_CHECK_INT(rc, XIT_OK);
    tune_only = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(tune_only, with_preamble - BAND_SELECT_STEPS);
    /* The procedure begins at the block's first event: XDATA d8b7 = 00. */
    check_pretune_xdata(0u, 0xD8B7u, 0x00u);
    for (i = 0u; i < tune_only; i++) {
        const uint8_t *frame;
        size_t len = 0u;

        frame = xit_fake_out_frame(&g_fake, i, &len);
        XIT_CHECK(frame != NULL);
        if (frame == NULL) {
            continue;
        }
        /* Everything after the preamble is unchanged ... */
        XIT_CHECK_INT(len, g_snap_len[i + BAND_SELECT_STEPS]);
        XIT_CHECK_MEM(frame, g_snap_frame[i + BAND_SELECT_STEPS], len);
        /* ... and no preamble write survives anywhere. */
        if (frame_is_band_select_write(frame, len) != 0) {
            band_writes++;
        }
        if (have_regw == 0 && frame[2] == XIT_CMD_REG_WRITE) {
            first_regw = i;
            have_regw = 1;
        }
    }
    XIT_CHECK_INT(band_writes, 0u);
    XIT_CHECK_INT(have_regw, 1);
    /* The block head is four XDATA writes (d8b7/d8bb/d8b7/da5a); its first REGW
     * is 0x03cc <- 00 00 in both bands (pretune table step 4). */
    XIT_CHECK_INT(first_regw, 4u);
    {
        const uint8_t *frame;
        size_t len = 0u;

        frame = xit_fake_out_frame(&g_fake, first_regw, &len);
        XIT_CHECK(frame != NULL);
        if (frame != NULL) {
            XIT_CHECK_INT(len, 11u); /* 4 + 1 + 2 + 2 data + 2 */
            XIT_CHECK_INT(frame[XIT_OUT_OFF_CMD], XIT_CMD_REG_WRITE);
            XIT_CHECK_INT(frame[XIT_OUT_OFF_ARGS], 2u);
            XIT_CHECK_INT((uint32_t)frame[XIT_OUT_OFF_ARGS + 1u] << 8 |
                              (uint32_t)frame[XIT_OUT_OFF_ARGS + 2u],
                          (uint32_t)XIT_REG_AUX);
            XIT_CHECK_INT(frame[XIT_OUT_OFF_ARGS + 3u], 0x00u);
            XIT_CHECK_INT(frame[XIT_OUT_OFF_ARGS + 4u], 0x00u);
        }
    }
    device_down();
}

/* Reads `<value> <hexbytes>` pairs; returns the number of records. */
static size_t load_pairs(const char *name, unsigned long long *values,
                         uint32_t *fields, size_t cap)
{
    char path[512];
    FILE *fh;
    char line[512];
    size_t count = 0;

    snprintf(path, sizeof(path), "%s/%s", XIT_VECTOR_DIR, name);
    fh = fopen(path, "r");
    if (fh == NULL) {
        return 0;
    }
    while (fgets(line, (int)sizeof(line), fh) != NULL) {
        unsigned long long value;
        char hex[64];
        char *p = line;

        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '#' || *p == '\0' || *p == '\n' || *p == '\r') {
            continue;
        }
        if (sscanf(p, "%llu %63s", &value, hex) != 2) {
            continue;
        }
        if (count < cap) {
            values[count] = value;
            fields[count] = (uint32_t)strtoul(hex, NULL, 16);
            count++;
        }
    }
    (void)fclose(fh);
    return count;
}

TEST_CASE(terrestrial_formula_from_vectors)
{
    unsigned long long hz[8];
    uint32_t fields[8];
    size_t count;
    size_t i;

    count = load_pairs("terr_tune_payloads.hex", hz, fields, 8);
    XIT_CHECK_INT(count, 3);
    for (i = 0; i < count; i++) {
        uint32_t khz = 0;

        XIT_CHECK_INT(xit_tune_field_terrestrial(hz[i], &khz), XIT_OK);
        XIT_CHECK_INT(khz, fields[i]);
        /* The wire bytes are the little-endian 24-bit field. */
        XIT_CHECK_INT(khz & 0xFFu, fields[i] & 0xFFu);
        XIT_CHECK_INT((khz >> 8) & 0xFFu, (fields[i] >> 8) & 0xFFu);
        XIT_CHECK_INT((khz >> 16) & 0xFFu, (fields[i] >> 16) & 0xFFu);
    }
}

TEST_CASE(satellite_formula_from_vectors)
{
    unsigned long long hz[8];
    uint32_t fields[8];
    size_t count;
    size_t i;

    count = load_pairs("sat_tune_payloads.hex", hz, fields, 8);
    XIT_CHECK_INT(count, 3);
    for (i = 0; i < count; i++) {
        uint32_t field = 0;

        XIT_CHECK_INT(xit_tune_field_satellite(hz[i], &field), XIT_OK);
        XIT_CHECK_INT(field, fields[i]);
    }
}

TEST_CASE(formula_range_errors)
{
    uint32_t value = 0;

    XIT_CHECK_INT(xit_tune_field_terrestrial(0, &value), XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_tune_field_terrestrial(1000000ull * 0x1000000ull, &value),
                  XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_tune_field_terrestrial(473142000, NULL), XIT_ERR_ARG);

    /* Below the 10.678 GHz LNB offset there is no field value. */
    XIT_CHECK_INT(xit_tune_field_satellite(10678000000ull, &value),
                  XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_tune_field_satellite(0, &value), XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_tune_field_satellite(11996000000ull, NULL), XIT_ERR_ARG);

    /* 1 kHz above the offset, the field still truncates to zero (the /4
     * division), so this is a valid zero field — the offset itself is
     * rejected by the khz <= offset guard above. */
    XIT_CHECK_INT(xit_tune_field_satellite(10678001000ull, &value), XIT_OK);
    XIT_CHECK_INT(value, 0);
}

TEST_CASE(terrestrial_tune_frames)
{
    /* BRIEF-CCP3 §2: band-constant spot checks inside the terrestrial block.
     * These are the artifact's terrestrial constants, not derived values. */
    static const uint8_t c4_final[2] = {0xC4u, 0xA2u};
    static const uint8_t d1[2] = {0xD1u, 0x02u};
    static const uint8_t d9[2] = {0xD9u, 0x10u};
    static const uint8_t reg33[2] = {0x33u, 0x00u};
    static const uint8_t last_80xx[2] = {0x80u, 0x28u};
    static const uint8_t last_pair[2] = {0x00u, 0x00u};
    const struct xit_tune_step *tune;
    size_t tune_count = 0;
    size_t pre_count = 0;
    size_t post_count = 0;
    size_t expected_frames;
    const uint8_t *frame;
    size_t len = 0;

    device_up();

    (void)xit_terr_preamble(&pre_count);
    tune = xit_terr_tune(&tune_count);
    (void)xit_terr_postamble(&post_count);
    expected_frames = PRETUNE_TERR_STEPS + RUNUP_STEPS + pre_count + tune_count +
                      post_count;
    /* [CCP-11] Pin the composition, not just the table-derived sum: 233. */
    XIT_CHECK_INT(expected_frames, TERR_TUNE_FRAMES);

    XIT_CHECK_INT(xit_tune_terrestrial(&g_dev, 473142000ull), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), expected_frames);
    /* V-CCP2-1 (GLM low): no deliberate delay anywhere in the tune path. */
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake), 0);

    /* BRIEF-CCP3 §2: the block starts with d8b7=00 for both bands and ends
     * with 0x03c8 <- 00 00; the band constants sit where the artifacts have
     * them (c4 final a2, d1 02, d9 = d1 << 3 = 10, reg 33 00, final 80 28). */
    check_pretune_xdata(0u, 0xD8B7u, 0x00u);
    check_pretune_regw(PRETUNE_TERR_STEPS - 1u, 0x03C8u, last_pair, 2u);
    check_pretune_regw(104u, 0x03C8u, c4_final, 2u);
    check_pretune_regw(109u, 0x03C8u, d1, 2u);
    check_pretune_regw(110u, 0x03C8u, d9, 2u);
    check_pretune_regw(112u, 0x03C8u, reg33, 2u);
    check_pretune_regw(182u, 0x03C8u, last_80xx, 2u);

    /* The §B run-up starts immediately after the block, then preamble step 0
     * (0x03c8 <- 81 fe). */
    check_runup(PRETUNE_TERR_STEPS);
    frame = xit_fake_out_frame(&g_fake, PRETUNE_TERR_STEPS + RUNUP_STEPS, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 11); /* 4 header + 1 + 2 + 2 data + 2 checksum */
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT(frame[4], 2);
        XIT_CHECK_INT(frame[5], 0x03);
        XIT_CHECK_INT(frame[6], 0xC8);
        XIT_CHECK_INT(frame[7], 0x81);
        XIT_CHECK_INT(frame[8], 0xFE);
    }

    /* The tune write is the frame right after the preamble. */
    frame = xit_fake_out_frame(&g_fake,
                               PRETUNE_TERR_STEPS + RUNUP_STEPS + pre_count,
                               &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        size_t i;

        XIT_CHECK_INT(len, 27); /* 4 header + 1 n + 2 addr + 18 data + 2 cs */
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT(frame[4], 18);
        XIT_CHECK_INT(frame[5], 0x03);
        XIT_CHECK_INT(frame[6], 0xC0);
        /* The documented 18-byte payload with UHF 13 (473142 kHz). */
        XIT_CHECK_INT(frame[7], tune[0].data[0]);
        XIT_CHECK_INT(frame[7 + 9], 0x36);
        XIT_CHECK_INT(frame[7 + 10], 0x38);
        XIT_CHECK_INT(frame[7 + 11], 0x07);
        for (i = 0; i < 9; i++) {
            XIT_CHECK_INT(frame[7 + i], tune[0].data[i]);
        }
        for (i = 12; i < 18; i++) {
            XIT_CHECK_INT(frame[7 + i], tune[0].data[i]);
        }
    }

    /* Every emitted frame must be a valid frame with a contiguous sequence. */
    {
        size_t i;

        for (i = 0; i < xit_fake_out_count(&g_fake); i++) {
            const uint8_t *f = xit_fake_out_frame(&g_fake, i, &len);

            XIT_CHECK(f != NULL);
            if (f != NULL) {
                XIT_CHECK(xit_frame_checksum_ok(f, len));
                XIT_CHECK_INT(f[3], (uint8_t)i);
            }
        }
    }

    device_down();
}

/* [CCP-9] The three corrected preamble steps of a fake terrestrial tune:
 * pre:16 is the capture's single 7-byte 0x2b write, while pre:17 and pre:19 are
 * one-byte 0x01 WRITE_MEM frames to 0xf424, not 0x2b register writes. The
 * capture's frame for pre:17 is 0c00014b01020000f424018e08 (args
 * 01 02 00 00 f4 24 01); the register form of the same write is what the CCP-8
 * hardware run refused with status 0x15 (CCP8-RESULTS.md). */
TEST_CASE(terrestrial_preamble_xdata_steps)
{
    static const uint8_t pre16[7] = {0x61u, 0x66u, 0x01u, 0x38u,
                                     0x1Eu, 0x02u, 0x24u};
    const struct xit_tune_step *preamble;
    size_t pre_count = 0u;
    size_t base;
    const uint8_t *frame;
    size_t len = 0u;
    size_t i;
    size_t reg_writes_to_f424 = 0u;

    preamble = xit_terr_preamble(&pre_count);
    XIT_CHECK(preamble != NULL);
    XIT_CHECK_INT(pre_count, 22u); /* the preamble's step count is unchanged */
    if (preamble == NULL) {
        return;
    }
    XIT_CHECK_INT(preamble[16].len, 7u);
    XIT_CHECK_MEM(preamble[16].data, pre16, sizeof(pre16));

    device_up();
    XIT_CHECK_INT(xit_tune_terrestrial(&g_dev, 473142000ull), XIT_OK);

    /* The pre-tune block and the §B run-up precede the preamble, so pre:16 is
     * frame PRETUNE_TERR_STEPS + RUNUP_STEPS + 16. */
    base = PRETUNE_TERR_STEPS + RUNUP_STEPS;
    frame = xit_fake_out_frame(&g_fake, base + 16u, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 16); /* 4 header + 1 n + 2 addr + 7 data + 2 cs */
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT(frame[4], 7);
        XIT_CHECK_INT(frame[5], 0x03);
        XIT_CHECK_INT(frame[6], 0xC0);
        for (i = 0u; i < sizeof(pre16); i++) {
            XIT_CHECK_INT(frame[7 + i], pre16[i]);
        }
    }

    /* pre:17 f424 <- 01 and pre:19 f424 <- 00, as 0x01 one-byte writes. */
    check_pretune_xdata(base + 17u, 0x0000F424u, 0x01u);
    check_pretune_xdata(base + 19u, 0x0000F424u, 0x00u);

    /* No frame in the whole fake tune is a REG_WRITE addressed to 0xf424. */
    for (i = 0u; i < xit_fake_out_count(&g_fake); i++) {
        frame = xit_fake_out_frame(&g_fake, i, &len);
        XIT_CHECK(frame != NULL);
        if (frame == NULL) {
            continue;
        }
        if (frame[2] == XIT_CMD_REG_WRITE && len >= 7u &&
            (((uint32_t)frame[5] << 8) | (uint32_t)frame[6]) == 0xF424u) {
            reg_writes_to_f424++;
        }
    }
    XIT_CHECK_INT(reg_writes_to_f424, 0u);
    device_down();
}

/* [CCP-11] The capture-complete 12-step terrestrial postamble: the two 0xf424
 * toggles bracket the postamble's own A9 write, exactly as both bands' captured
 * postambles do (BRIEF-CCP11, desk-diff evidence). Steps 6 and 8 are cmd 0x01
 * one-byte WRITE_MEM frames at 0xf424 carrying 01 / 00; step 7 is the
 * 0x03c8 <- A9 write between them. The toggles are never 0x2b register writes. */
TEST_CASE(terrestrial_postamble_xdata_steps)
{
    static const uint8_t post_8800[2] = {0x88u, 0x00u};
    static const uint8_t post_8780[2] = {0x87u, 0x80u};
    static const uint8_t post_0800[2] = {0x08u, 0x00u};
    static const uint8_t last_pair[2] = {0x00u, 0x00u};
    static const uint8_t post_fe01[2] = {0xFEu, 0x01u};
    static const uint8_t post_a9[1] = {0xA9u};
    static const uint8_t post_c300[2] = {0xC3u, 0x00u};
    size_t pre_count = 0u;
    size_t tune_count = 0u;
    size_t post_count = 0u;
    size_t base;
    size_t i;
    size_t reg_writes_to_f424 = 0u;
    const uint8_t *frame;
    size_t len = 0u;

    (void)xit_terr_preamble(&pre_count);
    (void)xit_terr_tune(&tune_count);
    (void)xit_terr_postamble(&post_count);
    XIT_CHECK_INT(post_count, 12u);

    device_up();
    XIT_CHECK_INT(xit_tune_terrestrial(&g_dev, 473142000ull), XIT_OK);

    base = PRETUNE_TERR_STEPS + RUNUP_STEPS + pre_count + tune_count;
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), base + post_count);

    /* The captured order, frame for frame. */
    check_pretune_regw(base + 0u, 0x03C0u, post_8800, 2u);
    check_pretune_regw(base + 1u, 0x03C0u, post_8780, 2u);
    check_pretune_regw(base + 2u, 0x03CCu, post_0800, 2u);
    check_pretune_regw(base + 3u, 0x03C8u, last_pair, 2u);
    check_pretune_regw(base + 4u, 0x03C8u, post_fe01, 2u);
    check_pretune_regw(base + 5u, 0x03C8u, last_pair, 2u);
    check_pretune_xdata(base + 6u, 0x0000F424u, 0x01u);
    check_pretune_regw(base + 7u, 0x03C8u, post_a9, 1u);
    check_pretune_xdata(base + 8u, 0x0000F424u, 0x00u);
    frame = xit_fake_out_frame(&g_fake, base + 9u, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 9); /* 4 header + 1 n + 2 addr + 2 checksum */
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_READ);
        XIT_CHECK_INT(frame[4], 1);
        XIT_CHECK_INT(frame[5], 0x03);
        XIT_CHECK_INT(frame[6], 0xC8);
    }
    check_pretune_regw(base + 10u, 0x03C8u, last_pair, 2u);
    check_pretune_regw(base + 11u, 0x03C8u, post_c300, 2u);

    /* No frame in the whole fake tune is a REG_WRITE addressed to 0xf424. */
    for (i = 0u; i < xit_fake_out_count(&g_fake); i++) {
        frame = xit_fake_out_frame(&g_fake, i, &len);
        XIT_CHECK(frame != NULL);
        if (frame == NULL) {
            continue;
        }
        if (frame[2] == XIT_CMD_REG_WRITE && len >= 7u &&
            (((uint32_t)frame[5] << 8) | (uint32_t)frame[6]) == 0xF424u) {
            reg_writes_to_f424++;
        }
    }
    XIT_CHECK_INT(reg_writes_to_f424, 0u);
    device_down();
}

TEST_CASE(satellite_tune_frames)
{
    /* BRIEF-CCP3 §2: band-constant spot checks inside the satellite block. */
    static const uint8_t c4_final[2] = {0xC4u, 0xA1u};
    static const uint8_t d1[2] = {0xD1u, 0x01u};
    static const uint8_t d9[2] = {0xD9u, 0x08u};
    static const uint8_t reg33[2] = {0x33u, 0x01u};
    static const uint8_t last_80xx[2] = {0x80u, 0x30u};
    static const uint8_t last_pair[2] = {0x00u, 0x00u};
    /* BRIEF-CCP10: the satellite postamble's non-00/00 payloads. */
    static const uint8_t post_fe01[2] = {0xFEu, 0x01u};
    static const uint8_t post_a9[1] = {0xA9u};
    static const uint8_t post_c300[2] = {0xC3u, 0x00u};
    const struct xit_tune_step *script;
    size_t count = 0;
    size_t post_base;
    size_t i;
    size_t reg_writes_to_f424 = 0u;
    const uint8_t *frame;
    size_t len = 0;

    device_up();
    script = xit_sat_script(&count);
    XIT_CHECK_INT(count, 17);

    XIT_CHECK_INT(xit_tune_satellite(&g_dev, 11996000000ull), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake),
                  PRETUNE_SAT_STEPS + RUNUP_STEPS + 1 + 17 + SAT_POST_STEPS);
    /* [FIX8] The product satellite composition is now the vendor wait
     * placement: 11 ms after the burst + 51 ms before the 03cc 08 00 close,
     * with no post-close settle. The frame sequence is unchanged. (Pre-FIX8
     * this case pinned zero deliberate waits, the old product timing.) */
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake),
                  XIT_SAT_VENDOR_WAIT_AFTER_BURST_MS +
                      XIT_SAT_VENDOR_WAIT_BEFORE_CLOSE_MS);

    /* BRIEF-CCP3 §2: the block starts with d8b7=00 for both bands and ends
     * with 0x03c8 <- 00 00; the band constants sit where the artifacts have
     * them (c4 final a1, d1 01, d9 = d1 << 3 = 08, reg 33 01, final 80 30). */
    check_pretune_xdata(0u, 0xD8B7u, 0x00u);
    check_pretune_regw(PRETUNE_SAT_STEPS - 1u, 0x03C8u, last_pair, 2u);
    check_pretune_regw(106u, 0x03C8u, c4_final, 2u);
    check_pretune_regw(111u, 0x03C8u, d1, 2u);
    check_pretune_regw(112u, 0x03C8u, d9, 2u);
    check_pretune_regw(114u, 0x03C8u, reg33, 2u);
    check_pretune_regw(155u, 0x03C8u, last_80xx, 2u);

    /* §B: the run-up follows the block, then exactly one 0x03c8 <- 81 fe,
     * then the table. */
    check_runup(PRETUNE_SAT_STEPS);
    frame = xit_fake_out_frame(&g_fake, PRETUNE_SAT_STEPS + RUNUP_STEPS, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 11);
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT(frame[4], 2);
        XIT_CHECK_INT(frame[5], 0x03);
        XIT_CHECK_INT(frame[6], 0xC8);
        XIT_CHECK_INT(frame[7], 0x81);
        XIT_CHECK_INT(frame[8], 0xFE);
    }

    /* Table step 0 follows: 0x03cc <- 08 01. */
    frame = xit_fake_out_frame(&g_fake, PRETUNE_SAT_STEPS + RUNUP_STEPS + 1,
                               &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 9 + (size_t)script[0].len);
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT(frame[4], script[0].len);
        XIT_CHECK_INT(frame[5], 0x03);
        XIT_CHECK_INT(frame[6], 0xCC);
        XIT_CHECK_INT(frame[7], script[0].data[0]);
        XIT_CHECK_INT(frame[8], script[0].data[1]);
    }

    /* Step 13 carries the frequency: 0F 16 1C 07 05 FF 00 01 for 11.996 GHz. */
    frame = xit_fake_out_frame(&g_fake, PRETUNE_SAT_STEPS + RUNUP_STEPS + 1 + 13,
                               &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 17); /* 4 + 1 + 2 + 8 + 2 */
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT(frame[4], 8);
        XIT_CHECK_INT(frame[5], script[13].addr >> 8);
        XIT_CHECK_INT(frame[6], script[13].addr & 0xFF);
        XIT_CHECK_INT(frame[7], 0x0F);
        XIT_CHECK_INT(frame[8], 0x16);
        XIT_CHECK_INT(frame[9], 0x1C);
        XIT_CHECK_INT(frame[10], 0x07);
        XIT_CHECK_INT(frame[11], 0x05);
        XIT_CHECK_INT(frame[12], 0xFF);
        XIT_CHECK_INT(frame[13], 0x00);
        XIT_CHECK_INT(frame[14], 0x01);
    }

    /* [CCP-10] The 9-step postamble follows the script, in captured order:
     * 03c8 <- 00 00 / FE 01 / 00 00, f424 <- 01, 03c8 <- A9, f424 <- 00,
     * read 03c8 (1 byte, discarded), 03c8 <- 00 00, 03c8 <- C3 00. The two
     * f424 toggles are cmd 0x01 WRITE_MEM frames at post:3 and post:5. */
    post_base = PRETUNE_SAT_STEPS + RUNUP_STEPS + 1 + 17;
    check_pretune_regw(post_base + 0u, 0x03C8u, last_pair, 2u);
    check_pretune_regw(post_base + 1u, 0x03C8u, post_fe01, 2u);
    check_pretune_regw(post_base + 2u, 0x03C8u, last_pair, 2u);
    check_pretune_xdata(post_base + 3u, 0x0000F424u, 0x01u);
    check_pretune_regw(post_base + 4u, 0x03C8u, post_a9, 1u);
    check_pretune_xdata(post_base + 5u, 0x0000F424u, 0x00u);
    frame = xit_fake_out_frame(&g_fake, post_base + 6u, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 9); /* 4 header + 1 n + 2 addr + 2 checksum */
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_READ);
        XIT_CHECK_INT(frame[4], 1);
        XIT_CHECK_INT(frame[5], 0x03);
        XIT_CHECK_INT(frame[6], 0xC8);
    }
    check_pretune_regw(post_base + 7u, 0x03C8u, last_pair, 2u);
    check_pretune_regw(post_base + 8u, 0x03C8u, post_c300, 2u);

    /* No frame of the satellite tune is a REG_WRITE addressed to 0xf424: the
     * two toggles are XDATA writes, as the capture has them (BRIEF-CCP9). */
    for (i = 0u; i < xit_fake_out_count(&g_fake); i++) {
        frame = xit_fake_out_frame(&g_fake, i, &len);
        XIT_CHECK(frame != NULL);
        if (frame == NULL) {
            continue;
        }
        if (frame[2] == XIT_CMD_REG_WRITE && len >= 7u &&
            (((uint32_t)frame[5] << 8) | (uint32_t)frame[6]) == 0xF424u) {
            reg_writes_to_f424++;
        }
    }
    XIT_CHECK_INT(reg_writes_to_f424, 0u);

    device_down();
}

TEST_CASE(band_select_frames)
{
    /* BRIEF-CCP2 §A: one captured sequence for both bands:
     * d8c3=00, d8b0=01, d8b1=01, d8af=00, d8af=01.
     * BRIEF-CCP3 §1: d8c5=01, d8c4=01 immediately before it. */
    static const uint32_t addr[BAND_SELECT_STEPS] = {
        0xD8C5u, 0xD8C4u, 0xD8C3u, 0xD8B0u, 0xD8B1u, 0xD8AFu, 0xD8AFu};
    static const uint8_t value[BAND_SELECT_STEPS] = {0x01u, 0x01u, 0x00u, 0x01u,
                                                     0x01u, 0x00u, 0x01u};
    static const enum xit_band bands[2] = {XIT_BAND_ISDBT, XIT_BAND_ISDBS};
    const uint8_t *frame;
    size_t len = 0;
    size_t b;
    size_t i;

    for (b = 0u; b < 2u; b++) {
        device_up();
        XIT_CHECK_INT(xit_band_select(&g_dev, bands[b]), XIT_OK);
        XIT_CHECK_INT(xit_fake_out_count(&g_fake), BAND_SELECT_STEPS);
        for (i = 0u; i < BAND_SELECT_STEPS; i++) {
            frame = xit_fake_out_frame(&g_fake, i, &len);
            XIT_CHECK(frame != NULL);
            if (frame == NULL) {
                continue;
            }
            XIT_CHECK(xit_frame_checksum_ok(frame, len));
            XIT_CHECK_INT(len, 13); /* 4 header + 7 args + 2 checksum */
            XIT_CHECK_INT(frame[2], XIT_CMD_WRITE_MEM);
            XIT_CHECK_INT(frame[4], 1); /* n */
            XIT_CHECK_INT(frame[5], XIT_MEM_SPACE);
            XIT_CHECK_INT((uint32_t)frame[6] << 24 | (uint32_t)frame[7] << 16 |
                              (uint32_t)frame[8] << 8 | (uint32_t)frame[9],
                          addr[i]);
            XIT_CHECK_INT(frame[10], value[i]);
        }
        /* No deliberate delay: the captured inter-command gaps are ~0.3 ms. */
        XIT_CHECK_INT(xit_fake_delay_total(&g_fake), 0);
        device_down();
    }
}

/* Forward declaration: the satellite acquisition case below uses the captured
 * poll-cycle checker, which is defined after it. */
static void check_poll_cycle_n(size_t base, uint8_t selector, uint8_t read_len);

TEST_CASE(lock_states)
{
    XIT_CHECK_INT(xit_lock_state_from_byte(0x00), XIT_LOCKSTATE_ACQUIRING);
    XIT_CHECK_INT(xit_lock_state_from_byte(0x02), XIT_LOCKSTATE_SYNC);
    XIT_CHECK_INT(xit_lock_state_from_byte(0x03), XIT_LOCKSTATE_LOCKED);
    XIT_CHECK_INT(xit_lock_state_from_byte(0x10), XIT_LOCKSTATE_NO_SIGNAL);
    XIT_CHECK_INT(xit_lock_state_from_byte(0x55), XIT_LOCKSTATE_UNKNOWN);
}

/* [FIX8] The satellite page rule against the vendor ramp and its edges: 0x35
 * is the live status, 0x31 the acquiring one, and the level must be in the live
 * band (>= 0x70) for a lock. 35/07 is the vendor's pre-live step, not a lock. */
TEST_CASE(sat_page_mapping)
{
    static const uint8_t acquiring[3] = {0x31u, 0x00u, 0x03u};
    static const uint8_t climbing[3] = {0x31u, 0x00u, 0x07u};
    static const uint8_t live_status_low[3] = {0x35u, 0x00u, 0x07u};
    static const uint8_t live[3] = {0x35u, 0x00u, 0x7Cu};
    static const uint8_t live_at_threshold[3] = {0x35u, 0x00u, 0x70u};
    static const uint8_t below_threshold[3] = {0x35u, 0x00u, 0x6Fu};
    static const uint8_t frozen[3] = {0x10u, 0x00u, 0x03u};
    static const uint8_t other[3] = {0x77u, 0x77u, 0x00u};

    XIT_CHECK_INT(xit_lock_state_from_sat_page(acquiring),
                  XIT_LOCKSTATE_ACQUIRING);
    XIT_CHECK_INT(xit_lock_state_from_sat_page(climbing),
                  XIT_LOCKSTATE_ACQUIRING);
    XIT_CHECK_INT(xit_lock_state_from_sat_page(live_status_low),
                  XIT_LOCKSTATE_ACQUIRING);
    XIT_CHECK_INT(xit_lock_state_from_sat_page(live), XIT_LOCKSTATE_LOCKED);
    XIT_CHECK_INT(xit_lock_state_from_sat_page(live_at_threshold),
                  XIT_LOCKSTATE_LOCKED);
    XIT_CHECK_INT(xit_lock_state_from_sat_page(below_threshold),
                  XIT_LOCKSTATE_ACQUIRING);
    XIT_CHECK_INT(xit_lock_state_from_sat_page(frozen),
                  XIT_LOCKSTATE_NO_SIGNAL);
    XIT_CHECK_INT(xit_lock_state_from_sat_page(other),
                  XIT_LOCKSTATE_UNKNOWN);
    XIT_CHECK_INT(xit_lock_state_from_sat_page(NULL), XIT_LOCKSTATE_UNKNOWN);
}

/* [FIX8] The shared acquisition on an ISDB-S tune polls the vendor's 3-byte
 * page, five frames per poll, and applies the satellite rule. A live page locks
 * on the first poll; a page that never reaches the live signature spends the
 * whole window and keeps the last raw page. */
TEST_CASE(lock_acquire_satellite_uses_the_three_byte_page)
{
    static const uint8_t live[3] = {0x35u, 0x00u, 0x7Cu};
    static const uint8_t acquiring[3] = {0x31u, 0x00u, 0x03u};
    struct xit_lock_acquire_config cfg = {3000u, 10u, 0u};
    struct xit_lock_status st;
    uint32_t polls = 0u;
    size_t base;

    device_up();
    XIT_CHECK_INT(xit_tune_satellite(&g_dev, 11996000000ull), XIT_OK);
    XIT_CHECK_INT(g_dev.last_tune_band, XIT_BAND_ISDBS);
    xit_fake_set_wide_payload(&g_fake, live, sizeof(live));
    base = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(xit_lock_acquire(&g_dev, &cfg, &st, &polls), XIT_OK);
    XIT_CHECK_INT(polls, 1u);
    XIT_CHECK_INT(st.lock_state, XIT_LOCKSTATE_LOCKED);
    XIT_CHECK_INT(st.have_sat_page, 1u);
    XIT_CHECK_MEM(st.sat_page, live, sizeof(live));
    XIT_CHECK_INT(st.lock_byte, live[0]);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), base + POLL_FRAMES);
    check_poll_cycle_n(base, POLL_SELECTOR_SATELLITE, 3u);
    device_down();

    device_up();
    XIT_CHECK_INT(xit_tune_satellite(&g_dev, 11996000000ull), XIT_OK);
    xit_fake_set_wide_payload(&g_fake, acquiring, sizeof(acquiring));
    cfg.window_ms = 30u;
    cfg.interval_ms = 10u;
    base = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(xit_lock_acquire(&g_dev, &cfg, &st, &polls), XIT_OK);
    XIT_CHECK_INT(polls, 4u); /* 30/10 + 1 */
    XIT_CHECK_INT(st.lock_state, XIT_LOCKSTATE_ACQUIRING);
    XIT_CHECK_INT(st.have_sat_page, 1u);
    XIT_CHECK_MEM(st.sat_page, acquiring, sizeof(acquiring));
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), base + 4u * POLL_FRAMES);
    check_poll_cycle_n(base + 3u * POLL_FRAMES, POLL_SELECTOR_SATELLITE, 3u);
    device_down();
}

/* [CCP-12] Asserts the captured five-frame poll cycle starting at `base`:
 *   0x03c8 <- 00 <selector> ; f424 <- 01 ; 0x03c8 <- 10 ; f424 <- 00 ;
 *   read 0x03c8
 * The two 0xf424 toggles are cmd 0x01 one-byte WRITE_MEM frames at 0xf424, in
 * this order - not 0x2b register writes. */
static void check_poll_cycle_n(size_t base, uint8_t selector, uint8_t read_len)
{
    const uint8_t *frame;
    size_t len = 0;

    frame = xit_fake_out_frame(&g_fake, base + 0u, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
        XIT_CHECK_INT(len, 11); /* 4 + 1 + 2 + 2 + 2 */
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT(frame[4], 2);
        XIT_CHECK_INT(frame[5], 0x03);
        XIT_CHECK_INT(frame[6], 0xC8);
        XIT_CHECK_INT(frame[7], 0x00);
        XIT_CHECK_INT(frame[8], selector);
    }
    check_pretune_xdata(base + 1u, 0x0000F424u, 0x01u);
    frame = xit_fake_out_frame(&g_fake, base + 2u, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
        XIT_CHECK_INT(len, 10); /* 4 + 1 + 2 + 1 + 2 */
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT(frame[4], 1);
        XIT_CHECK_INT(frame[5], 0x03);
        XIT_CHECK_INT(frame[6], 0xC8);
        XIT_CHECK_INT(frame[7], 0x10);
    }
    check_pretune_xdata(base + 3u, 0x0000F424u, 0x00u);
    frame = xit_fake_out_frame(&g_fake, base + 4u, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
        XIT_CHECK_INT(len, 9); /* 4 + 1 + 2 + 2 */
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_READ);
        XIT_CHECK_INT(frame[4], read_len);
        XIT_CHECK_INT(frame[5], 0x03);
        XIT_CHECK_INT(frame[6], 0xC8);
    }
}

/* The documented five-frame poll reads one byte. */
static void check_poll_cycle(size_t base, uint8_t selector)
{
    check_poll_cycle_n(base, selector, 1u);
}

TEST_CASE(lock_read_and_poll_frames)
{
    enum xit_lock_state state = XIT_LOCKSTATE_UNKNOWN;
    static const uint8_t locked[1] = {0x03};
    const uint8_t *frame;
    size_t len = 0;
    size_t base;

    device_up();
    xit_fake_set_payload(&g_fake, locked, sizeof(locked));
    XIT_CHECK_INT(xit_lock_read(&g_dev, &state), XIT_OK);
    XIT_CHECK_INT(state, XIT_LOCKSTATE_LOCKED);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 1);
    frame = xit_fake_out_frame(&g_fake, 0, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 9);
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_READ);
        XIT_CHECK_INT(frame[4], 1);
        XIT_CHECK_INT(frame[5], 0x03);
        XIT_CHECK_INT(frame[6], 0xC8);
    }
    device_down();

    /* [CCP-12] A device that has never been tuned polls with the terrestrial
     * selector, as every build before CCP-12 did. */
    device_up();
    xit_fake_set_payload(&g_fake, locked, sizeof(locked));
    XIT_CHECK_INT(xit_lock_poll_once(&g_dev, &state), XIT_OK);
    XIT_CHECK_INT(state, XIT_LOCKSTATE_LOCKED);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), POLL_FRAMES);
    check_poll_cycle(0u, POLL_SELECTOR_TERRESTRIAL);
    device_down();

    /* [CCP-12] A poll after a terrestrial tune: selector 0x60. */
    device_up();
    XIT_CHECK_INT(xit_tune_terrestrial(&g_dev, 473142000ull), XIT_OK);
    xit_fake_set_payload(&g_fake, locked, sizeof(locked));
    base = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(xit_lock_poll_once(&g_dev, &state), XIT_OK);
    XIT_CHECK_INT(state, XIT_LOCKSTATE_LOCKED);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), base + POLL_FRAMES);
    check_poll_cycle(base, POLL_SELECTOR_TERRESTRIAL);
    device_down();

    /* [CCP-12] A poll after a satellite tune: selector 0xa0. This is the case
     * that read the wrong register window on every hardware run before CCP-12. */
    device_up();
    XIT_CHECK_INT(xit_tune_satellite(&g_dev, 11996000000ull), XIT_OK);
    xit_fake_set_payload(&g_fake, locked, sizeof(locked));
    base = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(xit_lock_poll_once(&g_dev, &state), XIT_OK);
    XIT_CHECK_INT(state, XIT_LOCKSTATE_LOCKED);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), base + POLL_FRAMES);
    check_poll_cycle(base, POLL_SELECTOR_SATELLITE);
    device_down();

    /* [CCP-12] A failing first step aborts the poll with that error, before the
     * toggles and the read are emitted (behaviour unchanged by the new frames). */
    device_up();
    xit_fake_set_status(&g_fake, 0x05u);
    XIT_CHECK_INT(xit_lock_poll_once(&g_dev, &state), XIT_ERR_STATUS);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 1);
    device_down();
}

/* [SATPROBE] The two primitives: the four-frame arm (`00 a0`, f424=1, `10`,
 * f424=0) and a bare 3-byte read. This pins their frames and lengths; the
 * per-iteration composition is satprobe2_full_cycle_per_poll below. The old
 * arm-once shape was the round-1 defect (SATDIFF 3.3). */
TEST_CASE(satprobe_arm_and_three_byte_read)
{
    static const uint8_t page3[3] = {0x35u, 0x00u, 0x7Cu};
    static const uint8_t page1[1] = {0x10u};
    uint8_t three[3] = {0u, 0u, 0u};
    uint8_t one = 0u;
    const uint8_t *frame;
    size_t len = 0;
    size_t base;

    device_up();
    XIT_CHECK_INT(xit_tune_satellite(&g_dev, 11996000000ull), XIT_OK);
    XIT_CHECK_INT(g_dev.last_tune_band, XIT_BAND_ISDBS);

    base = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(xit_lock_arm(&g_dev), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), base + 4u);

    /* Frames base..base+3 are the first four frames of the existing poll. */
    frame = xit_fake_out_frame(&g_fake, base + 0u, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 11);
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT(frame[4], 2);
        XIT_CHECK_INT(frame[5], 0x03);
        XIT_CHECK_INT(frame[6], 0xC8);
        XIT_CHECK_INT(frame[7], 0x00);
        XIT_CHECK_INT(frame[8], POLL_SELECTOR_SATELLITE);
    }
    check_pretune_xdata(base + 1u, 0x0000F424u, 0x01u);
    frame = xit_fake_out_frame(&g_fake, base + 2u, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 10);
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT(frame[4], 1);
        XIT_CHECK_INT(frame[5], 0x03);
        XIT_CHECK_INT(frame[6], 0xC8);
        XIT_CHECK_INT(frame[7], 0x10);
    }
    check_pretune_xdata(base + 3u, 0x0000F424u, 0x00u);

    /* The bare 3-byte read: 0x2a, args 03 03 c8, and the three payload bytes. */
    xit_fake_set_payload(&g_fake, page3, sizeof(page3));
    XIT_CHECK_INT(xit_lock_read_n(&g_dev, three, 3u), XIT_OK);
    XIT_CHECK_MEM(three, page3, sizeof(page3));
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), base + 5u);
    frame = xit_fake_out_frame(&g_fake, base + 4u, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 9);
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_READ);
        XIT_CHECK_INT(frame[4], 3);
        XIT_CHECK_INT(frame[5], 0x03);
        XIT_CHECK_INT(frame[6], 0xC8);
    }

    /* The classic 1-byte read is a bare n=1 0x2a, no second arm. */
    xit_fake_set_payload(&g_fake, page1, sizeof(page1));
    XIT_CHECK_INT(xit_lock_read_n(&g_dev, &one, 1u), XIT_OK);
    XIT_CHECK_INT(one, 0x10);
    frame = xit_fake_out_frame(&g_fake, base + 5u, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 9);
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_READ);
        XIT_CHECK_INT(frame[4], 1);
        XIT_CHECK_INT(frame[5], 0x03);
        XIT_CHECK_INT(frame[6], 0xC8);
    }

    /* A short payload is an explicit XIT_ERR_SHORT, not a silent zero page. */
    XIT_CHECK_INT(xit_lock_read_n(&g_dev, three, 3u), XIT_ERR_SHORT);
    XIT_CHECK_INT(three[0], 0x10);
    XIT_CHECK_INT(three[1], 0x00);
    XIT_CHECK_INT(three[2], 0x00);
    XIT_CHECK_INT(xit_lock_read_n(&g_dev, three, 0u), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_lock_read_n(&g_dev, three, 256u), XIT_ERR_ARG);
    device_down();
}

/* [SATPROBE2] The corrected cycle: the four arm frames are part of EVERY 3-byte
 * poll iteration, not a one-time prologue. Two consecutive cycles must therefore
 * emit ten frames, with the satellite selector 0xa0 and the n=3 read each time
 * (SATDIFF 3.3; the arm-once shape left the window draining like a FIFO). The
 * n=1 form is the documented five-frame poll, unchanged. */
TEST_CASE(satprobe2_full_cycle_per_poll)
{
    static const uint8_t page3[3] = {0x35u, 0x00u, 0x7Cu};
    static const uint8_t page1[1] = {0x10u};
    uint8_t three[3] = {0u, 0u, 0u};
    uint8_t one = 0u;
    size_t base;
    size_t i;

    device_up();
    XIT_CHECK_INT(xit_tune_satellite(&g_dev, 11996000000ull), XIT_OK);
    XIT_CHECK_INT(g_dev.last_tune_band, XIT_BAND_ISDBS);
    base = xit_fake_out_count(&g_fake);

    xit_fake_set_payload(&g_fake, page3, sizeof(page3));
    for (i = 0u; i < 2u; i++) {
        XIT_CHECK_INT(xit_lock_poll_cycle_n(&g_dev, three, 3u), XIT_OK);
        XIT_CHECK_MEM(three, page3, sizeof(page3));
        XIT_CHECK_INT(xit_fake_out_count(&g_fake), base + 5u * (i + 1u));
        check_poll_cycle_n(base + 5u * i, POLL_SELECTOR_SATELLITE, 3u);
    }

    /* n=1 is the same arm plus the one-byte read, byte-for-byte the documented
     * five-frame poll. */
    xit_fake_set_payload(&g_fake, page1, sizeof(page1));
    base = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(xit_lock_poll_cycle_n(&g_dev, &one, 1u), XIT_OK);
    XIT_CHECK_INT(one, 0x10);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), base + POLL_FRAMES);
    check_poll_cycle(base, POLL_SELECTOR_SATELLITE);

    /* Bad arguments send nothing: the length is validated before the arm. */
    base = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(xit_lock_poll_cycle_n(&g_dev, three, 0u), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_lock_poll_cycle_n(NULL, three, 3u), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_lock_poll_cycle_n(&g_dev, NULL, 3u), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), base);
    device_down();
}

/* [SATPROBE] The vendor wait placement is a timing-only variant: same 17 script
 * rows, same postamble, 11 ms after the burst and 51 ms before the close, and
 * no 55 ms post-close settle. Zero keeps the existing path (55 ms settle only). */
TEST_CASE(satprobe_vendor_waits_are_timing_only)
{
    size_t normal_count;
    size_t vendor_count;
    uint32_t normal_delay;
    uint32_t vendor_delay;

    /* Baseline: the normal satellite composition with the runner's 55 ms
     * postamble settle. */
    device_up();
    XIT_CHECK_INT(xit_tune_set_postamble_delay_ms(&g_dev, 55u), XIT_OK);
    XIT_CHECK_INT(xit_tune_set_sat_vendor_waits(&g_dev, 0), XIT_OK);
    XIT_CHECK_INT(xit_tune_satellite(&g_dev, 11996000000ull), XIT_OK);
    normal_count = xit_fake_out_count(&g_fake);
    normal_delay = xit_fake_delay_total(&g_fake);
    XIT_CHECK_INT(normal_delay, 55u);
    device_down();

    /* Vendor placement: the same frame count, 11 + 51 ms of script waits, and
     * the post-close settle suppressed. */
    device_up();
    XIT_CHECK_INT(xit_tune_set_postamble_delay_ms(&g_dev, 55u), XIT_OK);
    XIT_CHECK_INT(xit_tune_set_sat_vendor_waits(&g_dev, 1), XIT_OK);
    XIT_CHECK_INT(xit_tune_satellite(&g_dev, 11996000000ull), XIT_OK);
    vendor_count = xit_fake_out_count(&g_fake);
    vendor_delay = xit_fake_delay_total(&g_fake);
    XIT_CHECK_INT(vendor_count, normal_count);
    XIT_CHECK_INT(vendor_delay,
                  XIT_SAT_VENDOR_WAIT_AFTER_BURST_MS +
                      XIT_SAT_VENDOR_WAIT_BEFORE_CLOSE_MS);
    XIT_CHECK_INT(vendor_delay, 62u);
    device_down();

    XIT_CHECK_INT(xit_tune_set_sat_vendor_waits(NULL, 1), XIT_ERR_ARG);
}

/* [MINITUNE] The single post-lock status sequence: the ordinary five-frame poll
 * followed by the vendor's canonical 0x03c0 measurement block, 37 frames in all.
 * The fake answers every read with the same one-byte payload, so this pins the
 * WIRE ORDER and the assembly of the block, not the device's page values. */
TEST_CASE(lock_status_block_frames)
{
    struct xit_lock_status st;
    static const uint8_t locked[1] = {0x03};
    static const uint8_t bracket_on[2] = {0x01u, 0x00u};
    static const uint8_t latch_on[2] = {0x08u, 0x01u};
    static const uint8_t runup_a[3] = {0x87u, 0x84u, 0x41u};
    static const uint8_t runup_b[3] = {0x17u, 0x9Eu, 0x06u};
    static const uint8_t agc_prefix[3] = {0x59u, 0x05u, 0x01u};
    static const uint8_t agc_page[1] = {0x5Bu};
    static const uint8_t page1a[1] = {0x1Au};
    static const uint8_t latch_off[2] = {0x08u, 0x00u};
    static const uint8_t bracket_a[2] = {0x01u, 0x01u};
    const uint8_t *frame;
    size_t len = 0;

    device_up();
    xit_fake_set_payload(&g_fake, locked, sizeof(locked));
    XIT_CHECK_INT(xit_lock_status_block(&g_dev, &st), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 37u);
    XIT_CHECK_INT(st.lock_byte, 0x03);
    XIT_CHECK_INT(st.lock_state, XIT_LOCKSTATE_LOCKED);
    XIT_CHECK_INT(st.status_page[0], 0x03);
    XIT_CHECK_INT(st.status_page[1], 0x03);
    XIT_CHECK_INT(st.status_page[2], 0x03);
    XIT_CHECK_INT(st.status_page[3], 0x03);
    XIT_CHECK_INT(st.status_page[4], 0x03);
    XIT_CHECK_INT(XIT_STATUS_PAGE_AGC_INDEX, 2u);

    /* Frames 0..4 are the unchanged lock poll. */
    check_poll_cycle(0u, POLL_SELECTOR_TERRESTRIAL);

    /* 5..8: the four-write arm. */
    check_pretune_regw(5u, XIT_REG_STATUS, bracket_on, sizeof(bracket_on));
    check_pretune_regw(6u, XIT_REG_AUX, latch_on, sizeof(latch_on));
    check_pretune_regw(7u, XIT_REG_TUNER, runup_a, sizeof(runup_a));
    check_pretune_regw(8u, XIT_REG_TUNER, runup_b, sizeof(runup_b));

    /* 9..12: page 1a, selector inside the f424 window, then the read. */
    check_pretune_xdata(9u, 0x0000F424u, 0x01u);
    check_pretune_regw(10u, XIT_REG_TUNER, page1a, sizeof(page1a));
    check_pretune_xdata(11u, 0x0000F424u, 0x00u);
    frame = xit_fake_out_frame(&g_fake, 12u, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 9);
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_READ);
        XIT_CHECK_INT(frame[4], 1);
        XIT_CHECK_INT((uint32_t)frame[5] << 8 | frame[6], XIT_REG_TUNER);
    }
    /* 17..21: the AGC page: prefix 59 05 01, then 5b inside the window. */
    check_pretune_regw(17u, XIT_REG_TUNER, agc_prefix, sizeof(agc_prefix));
    check_pretune_xdata(18u, 0x0000F424u, 0x01u);
    check_pretune_regw(19u, XIT_REG_TUNER, agc_page, sizeof(agc_page));
    check_pretune_xdata(20u, 0x0000F424u, 0x00u);
    frame = xit_fake_out_frame(&g_fake, 21u, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_READ);
    }
    /* 34..36: release and close the bracket. */
    check_pretune_regw(34u, XIT_REG_AUX, latch_off, sizeof(latch_off));
    check_pretune_regw(35u, XIT_REG_STATUS, bracket_a, sizeof(bracket_a));
    check_pretune_regw(36u, XIT_REG_STATUS, bracket_on,
                       sizeof(bracket_on));
    device_down();

    /* A refused first step aborts before any status frame and clears the out
     * struct, so a half-filled block can never be printed as a measurement. */
    device_up();
    xit_fake_set_status(&g_fake, 0x15u);
    st.lock_byte = 0xAAu;
    XIT_CHECK_INT(xit_lock_status_block(&g_dev, &st), XIT_ERR_STATUS);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 1u);
    XIT_CHECK_INT(st.lock_byte, 0x00);
    device_down();
}

/* [FIX2B] A transport whose 0x03c8 lock read answers from a scripted byte
 * sequence, so the acquisition's 0x10 -> 0x00 -> 0x02 -> 0x03 climb and its
 * poll cap can be asserted without a device. Every other command is answered
 * status 0 with no payload; `fail_in_at` injects one refusal at a chosen IN
 * index (the release-on-error case). */
struct lock_seq_io {
    struct xit_cmd_transport io;
    const uint8_t *script;
    size_t script_len;
    size_t script_pos;
    size_t polls;
    size_t in_count;
    size_t out_count;
    size_t fail_in_at;
    int fail_status;
    uint32_t delay_total_ms;
    uint8_t last_seq;
    uint8_t last_cmd;
    int last_was_status_read;
    uint8_t out_frame[64][XIT_FRAME_MAX];
    size_t out_len[64];
};

static struct lock_seq_io g_lock_io;

static int lock_seq_out(void *ctx, uint8_t ep, const void *data, size_t len,
                        uint32_t timeout_ms)
{
    struct lock_seq_io *io = (struct lock_seq_io *)ctx;
    const uint8_t *out = (const uint8_t *)data;

    (void)timeout_ms;
    if (io == NULL || out == NULL || ep != XIT_EP_CMD_OUT ||
        len < (size_t)XIT_FRAME_MIN) {
        return XIT_ERR_ARG;
    }
    io->last_seq = out[XIT_OUT_OFF_SEQ];
    io->last_cmd = out[XIT_OUT_OFF_CMD];
    io->last_was_status_read = 0;
    if (io->last_cmd == XIT_CMD_REG_READ &&
        len >= (size_t)XIT_OUT_OFF_ARGS + 3u &&
        out[XIT_OUT_OFF_ARGS] == 1u && out[XIT_OUT_OFF_ARGS + 1u] == 0x03u &&
        out[XIT_OUT_OFF_ARGS + 2u] == 0xC8u) {
        io->last_was_status_read = 1;
    }
    if (io->out_count < 64u && len <= sizeof(io->out_frame[0])) {
        (void)memcpy(io->out_frame[io->out_count], out, len);
        io->out_len[io->out_count] = len;
    }
    io->out_count++;
    return XIT_OK;
}

static int lock_seq_in(void *ctx, uint8_t ep, void *data, size_t cap,
                       size_t *actual, uint32_t timeout_ms)
{
    struct lock_seq_io *io = (struct lock_seq_io *)ctx;
    uint8_t *in = (uint8_t *)data;
    size_t payload = 0u;
    size_t total;
    uint16_t cs;

    (void)timeout_ms;
    if (io == NULL || in == NULL || actual == NULL || ep != XIT_EP_CMD_IN) {
        return XIT_ERR_ARG;
    }
    if (io->in_count == io->fail_in_at) {
        io->in_count++;
        return io->fail_status;
    }
    if (io->last_was_status_read != 0) {
        payload = 1u;
    }
    total = (size_t)XIT_FRAME_MIN + payload;
    if (total > cap) {
        return XIT_ERR_SPACE;
    }
    in[0] = (uint8_t)(total - 1u);
    in[1] = io->last_seq;
    in[2] = 0u;
    if (payload != 0u) {
        if (io->script_pos >= io->script_len) {
            return XIT_ERR_IO;
        }
        in[XIT_IN_OFF_DATA] = io->script[io->script_pos++];
    }
    cs = xit_checksum(in, total);
    in[total - 2u] = (uint8_t)(cs >> 8);
    in[total - 1u] = (uint8_t)(cs & 0xFFu);
    *actual = total;
    io->in_count++;
    if (io->last_was_status_read != 0) {
        io->polls++;
    }
    return XIT_OK;
}

static void lock_seq_delay(void *ctx, uint32_t ms)
{
    struct lock_seq_io *io = (struct lock_seq_io *)ctx;

    if (io != NULL) {
        io->delay_total_ms += ms;
    }
}

static void lock_seq_up(const uint8_t *script, size_t len)
{
    (void)memset(&g_lock_io, 0, sizeof(g_lock_io));
    g_lock_io.io.ctx = &g_lock_io;
    g_lock_io.io.bulk_out = lock_seq_out;
    g_lock_io.io.bulk_in = lock_seq_in;
    g_lock_io.io.delay_ms = lock_seq_delay;
    g_lock_io.script = script;
    g_lock_io.script_len = len;
    g_lock_io.fail_in_at = (size_t)-1;
    XIT_CHECK_INT(xit_device_init(&g_dev, &g_lock_io.io, NULL), XIT_OK);
}

/* [FIX2B] The shared acquisition climbs 0x10 -> 0x00 -> 0x02 -> 0x03 with one
 * five-frame poll per byte, stops on 0x03, and paces with the requested
 * interval - not with the 37-frame status block. */
TEST_CASE(lock_acquire_climbs_and_stops_on_locked)
{
    static const uint8_t script[] = {0x10u, 0x00u, 0x02u, 0x03u, 0x03u};
    struct xit_lock_acquire_config cfg = {3000u, 10u, 0u};
    struct xit_lock_status st;
    uint32_t polls = 0u;

    lock_seq_up(script, sizeof(script));
    XIT_CHECK_INT(xit_lock_acquire(&g_dev, &cfg, &st, &polls), XIT_OK);
    XIT_CHECK_INT(polls, 4u);
    XIT_CHECK_INT(st.lock_byte, 0x03);
    XIT_CHECK_INT(st.lock_state, XIT_LOCKSTATE_LOCKED);
    XIT_CHECK_INT(g_lock_io.polls, 4u);
    XIT_CHECK_INT(g_lock_io.out_count, 4u * POLL_FRAMES);
    XIT_CHECK_INT(g_lock_io.delay_total_ms, 3u * 10u);
    device_down();
}

/* [FIX2B] The window/cap are the bound, not a single 0x10. A device that only
 * ever answers no-signal spends the whole window (window/interval + 1 polls)
 * and one that never locks but is capped by --lock-tries stops at the cap. */
TEST_CASE(lock_acquire_window_and_cap)
{
    static const uint8_t script[] = {0x10u, 0x10u, 0x10u, 0x10u, 0x10u,
                                     0x10u, 0x10u, 0x10u, 0x10u, 0x10u};
    struct xit_lock_acquire_config cfg = {30u, 10u, 0u};
    struct xit_lock_status st;
    uint32_t polls = 0u;

    lock_seq_up(script, sizeof(script));
    XIT_CHECK_INT(xit_lock_acquire(&g_dev, &cfg, &st, &polls), XIT_OK);
    XIT_CHECK_INT(polls, 4u); /* 30/10 + 1 */
    XIT_CHECK_INT(st.lock_byte, 0x10u);
    XIT_CHECK_INT(st.lock_state, XIT_LOCKSTATE_NO_SIGNAL);
    XIT_CHECK_INT(g_lock_io.delay_total_ms, 3u * 10u);
    device_down();

    cfg.max_polls = 2u;
    lock_seq_up(script, sizeof(script));
    XIT_CHECK_INT(xit_lock_acquire(&g_dev, &cfg, &st, &polls), XIT_OK);
    XIT_CHECK_INT(polls, 2u);
    XIT_CHECK_INT(g_lock_io.delay_total_ms, 1u * 10u);
    device_down();
}

/* [FIX2B] A refused page select must still release the measurement window:
 * the three release frames are emitted after the failure, so the device is not
 * left with 0x03cc latched. The first failure is what the call returns. */
TEST_CASE(lock_status_block_releases_after_a_refused_page)
{
    static const uint8_t locked[1] = {0x03};
    static const uint8_t latch_off[2] = {0x08u, 0x00u};
    static const uint8_t bracket_a[2] = {0x01u, 0x01u};
    static const uint8_t bracket_on[2] = {0x01u, 0x00u};
    struct xit_lock_status st;
    const uint8_t *frame;
    size_t len = 0;

    lock_seq_up(locked, sizeof(locked));
    /* IN 10 is the page-1a select write: 5 poll + 4 arm + f424=1. */
    g_lock_io.fail_in_at = 10u;
    g_lock_io.fail_status = XIT_ERR_STATUS;
    XIT_CHECK_INT(xit_lock_status_block(&g_dev, &st), XIT_ERR_STATUS);
    /* 11 frames up to the refusal, then the three release writes. */
    XIT_CHECK_INT(g_lock_io.out_count, 14u);
    len = g_lock_io.out_len[11];
    frame = g_lock_io.out_frame[11];
    XIT_CHECK(frame != NULL);
    XIT_CHECK_INT(len, 11u);
    if (frame != NULL) {
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT((uint32_t)frame[5] << 8 | frame[6], XIT_REG_AUX);
        XIT_CHECK_INT(frame[7], latch_off[0]);
        XIT_CHECK_INT(frame[8], latch_off[1]);
    }
    len = g_lock_io.out_len[12];
    frame = g_lock_io.out_frame[12];
    XIT_CHECK(frame != NULL);
    XIT_CHECK_INT(len, 11u);
    if (frame != NULL) {
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT((uint32_t)frame[5] << 8 | frame[6], XIT_REG_STATUS);
        XIT_CHECK_INT(frame[7], bracket_a[0]);
        XIT_CHECK_INT(frame[8], bracket_a[1]);
    }
    len = g_lock_io.out_len[13];
    frame = g_lock_io.out_frame[13];
    XIT_CHECK(frame != NULL);
    XIT_CHECK_INT(len, 11u);
    if (frame != NULL) {
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT((uint32_t)frame[5] << 8 | frame[6], XIT_REG_STATUS);
        XIT_CHECK_INT(frame[7], bracket_on[0]);
        XIT_CHECK_INT(frame[8], bracket_on[1]);
    }
    device_down();
}

TEST_CASE(tune_rejects_out_of_range_frequency)
{
    device_up();
    XIT_CHECK_INT(xit_tune_terrestrial(&g_dev, 0ull), XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 0);
    XIT_CHECK_INT(xit_tune_satellite(&g_dev, 10678000000ull), XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 0);
    device_down();
}

/* [CCP-5] Parameter-struct form, terrestrial: flag clear is today's runner
 * composition (240 frames), flag set starts at the block (233 frames, no
 * d8c5/d8c4/band-select write). [CCP-11] both counts grew by the postamble's
 * two f424 toggles (+2). */
TEST_CASE(tune_params_skip_preamble_terrestrial)
{
    check_tune_params_band(XIT_BAND_ISDBT, 473142000ull, PRETUNE_TERR_STEPS,
                           22u + 1u + 12u);
}

/* [CCP-5] Parameter-struct form, satellite: with the preamble the tune emits
 * 7 + 157 + 14 + 1 + 17 + 9 = 205 frames, without it 198, same block bytes.
 * [CCP-10] the tune path gained the 9-step satellite postamble (189 -> 198). */
TEST_CASE(tune_params_skip_preamble_satellite)
{
    check_tune_params_band(XIT_BAND_ISDBS, 11996000000ull, PRETUNE_SAT_STEPS,
                           1u + 17u + SAT_POST_STEPS);
}

/* [CCP-5] Argument and range behaviour of the parameter-struct form. */
TEST_CASE(tune_params_reject_and_range)
{
    struct xit_tune_params params;

    device_up();
    params.freq_hz = 473142000ull;
    params.skip_preamble = 0u;
    XIT_CHECK_INT(xit_tune_terrestrial_params(NULL, &params), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_tune_terrestrial_params(&g_dev, NULL), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_tune_satellite_params(NULL, &params), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_tune_satellite_params(&g_dev, NULL), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 0);

    /* With the flag set an out-of-range frequency emits nothing at all. */
    params.freq_hz = 0u;
    params.skip_preamble = 1u;
    XIT_CHECK_INT(xit_tune_terrestrial_params(&g_dev, &params), XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 0);
    XIT_CHECK_INT(xit_tune_satellite_params(&g_dev, &params), XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 0);

    /* With the flag clear the preamble runs first, exactly as the pre-CCP-5
     * runner did (band select, then the procedure rejects the frequency). */
    params.skip_preamble = 0u;
    XIT_CHECK_INT(xit_tune_terrestrial_params(&g_dev, &params), XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), BAND_SELECT_STEPS);
    XIT_CHECK_INT(xit_tune_satellite_params(&g_dev, &params), XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 2u * BAND_SELECT_STEPS);
    device_down();
}

/* [CCP-20] The vendor's warm same-band terrestrial retune, from
 * AUDIT-CCP19-A1 section 3 (sample gap #1 records 3149-3214; identical in all
 * 142 terrestrial fast gaps). These are literal expectations, like the counts
 * above: a table regeneration that changes any of these bytes fails here rather
 * than silently redefining the composition. The ten tail rows are also
 * xit_terr_pretune_table[167..176]; the duplication is deliberate in the test
 * (it must not pass by reading the same table the implementation reads). */
#define WARM_RETUNE_PREFIX_STEPS 17u
#define WARM_RETUNE_FRAMES 51u

struct retune_expect {
    uint8_t cmd;
    uint32_t addr;
    size_t n;
    uint8_t data[15];
};

static const struct retune_expect g_warm_prefix[WARM_RETUNE_PREFIX_STEPS] = {
    /* 1. status bracket (6 ops) */
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0x00u, 0x00u}},
    {XIT_CMD_WRITE_MEM, 0x0000F424u, 1u, {0x01u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 1u, {0xA9u}},
    {XIT_CMD_WRITE_MEM, 0x0000F424u, 1u, {0x00u}},
    {XIT_CMD_REG_READ, 0x03C8u, 1u, {0x00u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0x00u, 0x00u}},
    /* 2. demod stop */
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0xC3u, 0x01u}},
    /* 3. reduced tail = xit_terr_pretune_table[167..176] */
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0x00u, 0x10u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 6u, {0x9Fu, 0x17u, 0xA0u, 0x00u, 0x00u, 0x00u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 15u,
     {0xA6u, 0x31u, 0xA8u, 0x29u, 0x9Bu, 0x27u, 0x9Cu, 0x28u, 0x9Eu, 0x29u,
      0xA4u, 0x29u, 0xA2u, 0x29u, 0xA8u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 4u, {0xB6u, 0x12u, 0xEEu, 0xEFu}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0xD7u, 0x04u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 3u, {0xD9u, 0x1Fu, 0x79u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0x00u, 0x12u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0x71u, 0x07u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0x00u, 0x15u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0xBEu, 0x02u}},
};

/* Asserts the 17-op prefix at `base` command for command, byte for byte. */
static void check_warm_retune_prefix(size_t base)
{
    size_t i;

    for (i = 0u; i < WARM_RETUNE_PREFIX_STEPS; i++) {
        const struct retune_expect *e = &g_warm_prefix[i];
        const uint8_t *frame;
        size_t len = 0u;
        size_t j;

        frame = xit_fake_out_frame(&g_fake, base + i, &len);
        XIT_CHECK(frame != NULL);
        if (frame == NULL) {
            continue;
        }
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
        XIT_CHECK_INT(frame[XIT_OUT_OFF_CMD], e->cmd);
        if (e->cmd == XIT_CMD_WRITE_MEM) {
            XIT_CHECK_INT(len, 13); /* 4 header + 7 args + 2 checksum */
            XIT_CHECK_INT(frame[4], 1);
            XIT_CHECK_INT(frame[5], XIT_MEM_SPACE);
            XIT_CHECK_INT((uint32_t)frame[6] << 24 |
                              (uint32_t)frame[7] << 16 |
                              (uint32_t)frame[8] << 8 | (uint32_t)frame[9],
                          e->addr);
            XIT_CHECK_INT(frame[10], e->data[0]);
        } else {
            XIT_CHECK_INT((uint32_t)frame[5] << 8 | (uint32_t)frame[6], e->addr);
            XIT_CHECK_INT(frame[4], e->n);
            if (e->cmd == XIT_CMD_REG_WRITE) {
                XIT_CHECK_INT(len, 9u + e->n); /* 4 + 1 + 2 + n + 2 */
                for (j = 0u; j < e->n; j++) {
                    XIT_CHECK_INT(frame[7 + j], e->data[j]);
                }
            } else {
                XIT_CHECK_INT(len, 9); /* 4 + 1 + 2 + 2 */
            }
        }
    }
}

/* [CCP-20] The warm composition itself: the brief's exact 51-frame sequence,
 * with no card conversation, no full pre-tune block, no run-up, no band select
 * and no 81 FE. A regression that re-inserts any of them changes the frame
 * count and fails here. */
TEST_CASE(warm_terrestrial_retune_frames)
{
    static const uint8_t pre_first[2] = {0x08u, 0x01u};
    static const uint8_t pre_last[2] = {0x67u, 0x00u};
    static const uint8_t post_first[2] = {0x88u, 0x00u};
    static const uint8_t post_last[2] = {0xC3u, 0x00u};
    const struct xit_tune_step *tune;
    size_t tune_count = 0u;
    size_t pre_count = 0u;
    size_t post_count = 0u;
    size_t expected;
    size_t preamble_base;
    size_t tune_base;
    size_t post_base;
    size_t i;
    size_t band_writes = 0u;
    size_t conv_frames = 0u;
    size_t bus_setup = 0u;
    const uint8_t *frame;
    size_t len = 0u;

    device_up();

    (void)xit_terr_preamble(&pre_count);
    tune = xit_terr_tune(&tune_count);
    (void)xit_terr_postamble(&post_count);
    expected = WARM_RETUNE_PREFIX_STEPS + (pre_count - 1u) + tune_count +
               post_count;
    /* Pin the literal composition as well as the table-derived sum: 51. */
    XIT_CHECK_INT(expected, WARM_RETUNE_FRAMES);
    XIT_CHECK_INT(WARM_RETUNE_FRAMES, 51u);

    XIT_CHECK_INT(xit_tune_terrestrial_retune(&g_dev, 473142000ull,
                                              XIT_PRETUNE_DELAYS_ON),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), expected);
    /* The generated profile's only non-zero wait in 167..176 is 1 ms at 170:
     * the warm path invents no delay of its own. */
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake), 1u);

    check_warm_retune_prefix(0u);

    preamble_base = WARM_RETUNE_PREFIX_STEPS;
    tune_base = preamble_base + (pre_count - 1u);
    post_base = tune_base + tune_count;

    /* 4. The shortened preamble starts at pre[1], the 03cc <- 08 01 step, and
     * ends at the table's last 03c0 <- 67 00; the 81 FE pre[0] is absent. */
    frame = xit_fake_out_frame(&g_fake, preamble_base, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 11);
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT(frame[4], 2);
        XIT_CHECK_INT((uint32_t)frame[5] << 8 | (uint32_t)frame[6], 0x03CCu);
        XIT_CHECK_INT(frame[7], pre_first[0]);
        XIT_CHECK_INT(frame[8], pre_first[1]);
    }
    frame = xit_fake_out_frame(&g_fake, tune_base - 1u, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT((uint32_t)frame[5] << 8 | (uint32_t)frame[6], 0x03C0u);
        XIT_CHECK_INT(frame[7], pre_last[0]);
        XIT_CHECK_INT(frame[8], pre_last[1]);
    }

    /* 5. The tune burst carries the requested frequency (473142 kHz =
     * 0x073836, LE 36 38 07 at data offset 9). */
    frame = xit_fake_out_frame(&g_fake, tune_base, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 27); /* 4 + 1 + 2 + 18 + 2 */
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT(frame[4], 18);
        XIT_CHECK_INT((uint32_t)frame[5] << 8 | (uint32_t)frame[6], 0x03C0u);
        XIT_CHECK_INT(frame[7 + 9], 0x36);
        XIT_CHECK_INT(frame[7 + 10], 0x38);
        XIT_CHECK_INT(frame[7 + 11], 0x07);
        for (i = 0u; i < 9u; i++) {
            XIT_CHECK_INT(frame[7 + i], tune[0].data[i]);
        }
        for (i = 12u; i < 18u; i++) {
            XIT_CHECK_INT(frame[7 + i], tune[0].data[i]);
        }
    }

    /* 6. The unchanged 12-step postamble: 88 00 first, c3 00 (the start) last. */
    frame = xit_fake_out_frame(&g_fake, post_base, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT((uint32_t)frame[5] << 8 | (uint32_t)frame[6], 0x03C0u);
        XIT_CHECK_INT(frame[7], post_first[0]);
        XIT_CHECK_INT(frame[8], post_first[1]);
    }
    frame = xit_fake_out_frame(&g_fake, expected - 1u, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
        XIT_CHECK_INT((uint32_t)frame[5] << 8 | (uint32_t)frame[6], 0x03C8u);
        XIT_CHECK_INT(frame[7], post_last[0]);
        XIT_CHECK_INT(frame[8], post_last[1]);
    }

    /* The whole sequence: valid contiguous frames, no band-select write, no
     * card/control conversation frame, no XDATA read (the live conversation's
     * 0x4956 fill gate and d8e6 doorbell are READ_MEM) and no 81 FE step. */
    for (i = 0u; i < expected; i++) {
        uint32_t addr;

        frame = xit_fake_out_frame(&g_fake, i, &len);
        XIT_CHECK(frame != NULL);
        if (frame == NULL) {
            continue;
        }
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
        XIT_CHECK_INT(frame[XIT_OUT_OFF_SEQ], (uint8_t)i);
        if (frame_is_band_select_write(frame, len) != 0) {
            band_writes++;
        }
        if (frame[2] == XIT_CMD_CARD_READ || frame[2] == XIT_CMD_CARD_WRITE ||
            frame[2] == XIT_CMD_CTRL35 || frame[2] == XIT_CMD_READ_MEM) {
            conv_frames++;
        }
        if (frame[2] != XIT_CMD_REG_WRITE || frame[4] != 2u) {
            continue;
        }
        addr = (uint32_t)frame[5] << 8 | (uint32_t)frame[6];
        if (addr == 0x03C8u && frame[7] == 0x81u && frame[8] == 0xFEu) {
            bus_setup++;
        }
    }
    XIT_CHECK_INT(band_writes, 0u);
    XIT_CHECK_INT(conv_frames, 0u);
    XIT_CHECK_INT(bus_setup, 0u);

    device_down();

    /* XIT_PRETUNE_DELAYS_OFF is the same composition with no delay call. */
    device_up();
    XIT_CHECK_INT(xit_tune_terrestrial_retune(&g_dev, 473142000ull,
                                              XIT_PRETUNE_DELAYS_OFF),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), expected);
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake), 0u);
    check_warm_retune_prefix(0u);
    device_down();
}

/* [FIX1] The optional settle between the 18-byte tune write and the postamble.
 *
 * The fake transport's delay hook records milliseconds instead of sleeping, so
 * the case can assert the exact wait without any wall-clock cost:
 *   - default/zero: no delay call at all (the pre-FIX1 path), 233 cold frames
 *     or 51 warm frames unchanged;
 *   - 55 ms on the cold body: exactly 55 ms and the same 233 frames;
 *   - 55 ms on the warm body: exactly 55 ms and the same 51 frames.
 * The setter/getter contract (NULL is an argument error, zero reads back as
 * zero) is checked here too. */
TEST_CASE(postamble_delay_cold_and_warm)
{
    XIT_CHECK_INT(xit_tune_set_postamble_delay_ms(NULL, 55u), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_tune_postamble_delay_ms(NULL), 0u);

    device_up();
    XIT_CHECK_INT(xit_tune_postamble_delay_ms(&g_dev), 0u);
    XIT_CHECK_INT(xit_tune_terrestrial(&g_dev, 473142000ull), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), TERR_TUNE_FRAMES);
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake), 0u);
    device_down();

    device_up();
    XIT_CHECK_INT(xit_tune_set_postamble_delay_ms(&g_dev, 55u), XIT_OK);
    XIT_CHECK_INT(xit_tune_postamble_delay_ms(&g_dev), 55u);
    XIT_CHECK_INT(xit_tune_terrestrial(&g_dev, 473142000ull), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), TERR_TUNE_FRAMES);
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake), 55u);
    device_down();

    device_up();
    XIT_CHECK_INT(xit_tune_set_postamble_delay_ms(&g_dev, 55u), XIT_OK);
    XIT_CHECK_INT(xit_tune_terrestrial_retune(&g_dev, 473142000ull,
                                              XIT_PRETUNE_DELAYS_OFF),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), WARM_RETUNE_FRAMES);
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake), 55u);
    device_down();

    /* [FIX8] The satellite bodies no longer take the post-close settle: their
     * product timing is the vendor's in-script placement (11 + 51 ms), so a
     * stored 55 ms is deliberately not applied. Same 198/51 frames. */
    device_up();
    XIT_CHECK_INT(xit_tune_set_postamble_delay_ms(&g_dev, 55u), XIT_OK);
    XIT_CHECK_INT(xit_tune_satellite(&g_dev, 11996000000ull), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 198u);
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake),
                  XIT_SAT_VENDOR_WAIT_AFTER_BURST_MS +
                      XIT_SAT_VENDOR_WAIT_BEFORE_CLOSE_MS);
    device_down();

    device_up();
    XIT_CHECK_INT(xit_tune_set_postamble_delay_ms(&g_dev, 55u), XIT_OK);
    XIT_CHECK_INT(xit_tune_satellite_retune(&g_dev, 11996000000ull, 0x40F1u,
                                            XIT_PRETUNE_DELAYS_OFF),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), WARM_SAT_FRAMES);
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake),
                  XIT_SAT_VENDOR_WAIT_AFTER_BURST_MS +
                      XIT_SAT_VENDOR_WAIT_BEFORE_CLOSE_MS);
    device_down();

    /* Explicit zero is the same no-call path as the initial value. */
    device_up();
    XIT_CHECK_INT(xit_tune_set_postamble_delay_ms(&g_dev, 0u), XIT_OK);
    XIT_CHECK_INT(xit_tune_postamble_delay_ms(&g_dev), 0u);
    XIT_CHECK_INT(xit_tune_terrestrial(&g_dev, 473142000ull), XIT_OK);
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake), 0u);
    device_down();
}

/* [FIX2C] The shared post-lock retune helper: ISDB-T selects the CCP-20 warm
 * body (51 frames, the same settle), ISDB-S is explicitly unsupported rather
 * than silently reusing the terrestrial composition. */
TEST_CASE(retune_after_lock_helper)
{
    XIT_CHECK_INT(xit_tune_retune_after_lock(NULL, XIT_BAND_ISDBT, 473142000ull),
                  XIT_ERR_ARG);

    device_up();
    XIT_CHECK_INT(xit_tune_set_postamble_delay_ms(&g_dev, 55u), XIT_OK);
    XIT_CHECK_INT(xit_tune_retune_after_lock(&g_dev, XIT_BAND_ISDBT,
                                             473142000ull),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), WARM_RETUNE_FRAMES);
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake), 55u);
    device_down();

    device_up();
    XIT_CHECK_INT(xit_tune_retune_after_lock(&g_dev, XIT_BAND_ISDBS,
                                             11996000000ull),
                  XIT_ERR_UNSUPPORTED);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 0u);
    device_down();
}

/* [FIX2C] The vendor's pre-stream heartbeat triple is shared by the runner and
 * the server through xit_stream_start(). This case pins the three frames and the
 * d8e6 read value on the fake transport. */
TEST_CASE(stream_heartbeat_frames)
{
    uint8_t value = 0u;
    uint8_t one = 0x01u;

    XIT_CHECK_INT(xit_stream_heartbeat(NULL, &value), XIT_ERR_ARG);

    device_up();
    xit_fake_set_payload(&g_fake, &one, 1u);
    XIT_CHECK_INT(xit_stream_heartbeat(&g_dev, &value), XIT_OK);
    XIT_CHECK_INT(value, 0x01u);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 3u);
    {
        const uint8_t *frame;
        size_t len = 0u;

        frame = xit_fake_out_frame(&g_fake, 0u, &len);
        XIT_CHECK(frame != NULL && len >= 11u);
        if (frame != NULL && len >= 11u) {
            XIT_CHECK_INT(frame[2], XIT_CMD_WRITE_MEM);
            XIT_CHECK_INT(frame[4], 0x01u); /* one data byte */
            XIT_CHECK_INT(frame[5], 0x02u); /* XDATA space */
            XIT_CHECK_INT(frame[8], 0xD8u);
            XIT_CHECK_INT(frame[9], 0xE9u);
            XIT_CHECK_INT(frame[10], 0x01u);
        }
        frame = xit_fake_out_frame(&g_fake, 1u, &len);
        XIT_CHECK(frame != NULL && len >= 11u);
        if (frame != NULL && len >= 11u) {
            XIT_CHECK_INT(frame[2], XIT_CMD_WRITE_MEM);
            XIT_CHECK_INT(frame[8], 0xD8u);
            XIT_CHECK_INT(frame[9], 0xE8u);
            XIT_CHECK_INT(frame[10], 0x00u);
        }
        frame = xit_fake_out_frame(&g_fake, 2u, &len);
        XIT_CHECK(frame != NULL && len >= 10u);
        if (frame != NULL && len >= 10u) {
            XIT_CHECK_INT(frame[2], XIT_CMD_READ_MEM);
            XIT_CHECK_INT(frame[8], 0xD8u);
            XIT_CHECK_INT(frame[9], 0xE6u);
        }
    }
    device_down();
}

/* [CCP-20/CCP-25] The selection rule and the history: the first tune of a
 * session is cold (233 frames), a later same-band terrestrial tune is warm
 * (51 frames), a cross-band satellite tune is cold (198), and a later same-band
 * satellite tune to a known field is the CCP-25 warm path (35). Only a
 * completed tune moves the history. The warm terrestrial call passes LIVE_TERR
 * - the libusb job's own policy - which on the fake cannot run at all; success
 * and the 51-frame count prove the warm path inserts no conversation. */
TEST_CASE(warm_retune_selection_and_history)
{
    struct xit_tune_history history;
    struct xit_tune_params params;
    size_t sat_script_count = 0u;
    size_t sat_frames;
    size_t before;

    (void)xit_sat_script(&sat_script_count);
    sat_frames = PRETUNE_SAT_STEPS + RUNUP_STEPS + 1u + sat_script_count +
                 SAT_POST_STEPS;
    XIT_CHECK_INT(sat_script_count, 17u);
    XIT_CHECK_INT(sat_frames, 198u);

    params.freq_hz = 473142000ull;
    params.skip_preamble = 1u;
    history.completed = 0u;
    history.last_band = 0u;
    history.last_band_valid = 0u;

    device_up();

    /* A caller without its history fails loudly and emits nothing. */
    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBT, &params, XIT_TUNE_CONV_OFF,
                      XIT_PRETUNE_DELAYS_ON, NULL),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 0u);

    /* 1. First tune of the session: exactly the cold CCP-15 composition. */
    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBT, &params, XIT_TUNE_CONV_OFF,
                      XIT_PRETUNE_DELAYS_ON, &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), TERR_TUNE_FRAMES);
    XIT_CHECK_INT(history.completed, 1u);
    XIT_CHECK_INT(history.last_band, XIT_BAND_ISDBT);
    XIT_CHECK_INT(history.last_band_valid, 1u);

    /* 2. Same band again: the warm composition, even with LIVE_TERR. */
    before = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBT, &params,
                      XIT_TUNE_CONV_LIVE_TERR, XIT_PRETUNE_DELAYS_ON, &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake) - before, WARM_RETUNE_FRAMES);
    XIT_CHECK_INT(history.completed, 2u);
    XIT_CHECK_INT(history.last_band, XIT_BAND_ISDBT);

    /* A satellite conversation on the terrestrial band is refused, emits
     * nothing and leaves the history alone. */
    before = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBT, &params, XIT_TUNE_CONV_LIVE_BS,
                      XIT_PRETUNE_DELAYS_ON, &history),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), before);
    XIT_CHECK_INT(history.completed, 2u);

    /* 3. Satellite after terrestrial: cross-band is out of scope -> cold. */
    params.freq_hz = 11996000000ull;
    before = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBS, &params, XIT_TUNE_CONV_OFF,
                      XIT_PRETUNE_DELAYS_ON, &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake) - before, sat_frames);
    XIT_CHECK_INT(history.completed, 3u);
    XIT_CHECK_INT(history.last_band, XIT_BAND_ISDBS);

    /* 4. Satellite again: same band and a known target (11996000 kHz is field
     * 329500), so this is the CCP-25 35-frame warm path, not the cold 198. */
    before = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBS, &params, XIT_TUNE_CONV_OFF,
                      XIT_PRETUNE_DELAYS_ON, &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake) - before, WARM_SAT_FRAMES);
    XIT_CHECK_INT(history.completed, 4u);

    /* 5. Terrestrial after satellite: previous band differs -> cold. */
    params.freq_hz = 473142000ull;
    before = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBT, &params, XIT_TUNE_CONV_OFF,
                      XIT_PRETUNE_DELAYS_ON, &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake) - before, TERR_TUNE_FRAMES);
    XIT_CHECK_INT(history.completed, 5u);
    XIT_CHECK_INT(history.last_band, XIT_BAND_ISDBT);

    /* 6. A rejected frequency changes nothing: the next same-band call is still
     * warm because only completed tunes move the history. */
    params.freq_hz = 0u;
    before = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBT, &params, XIT_TUNE_CONV_OFF,
                      XIT_PRETUNE_DELAYS_ON, &history),
                  XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), before);
    XIT_CHECK_INT(history.completed, 5u);

    device_down();
}

/* [CCP-24] T1 (BRIEF-CCP24): the first terrestrial tune of a device session runs
 * the live conversation through the cold path and records that it has done so.
 * F3b (CCP-19 A2) says the conversation completes once per session; the flag is
 * the session bookkeeping that keeps later tunes from attempting it again. */
TEST_CASE(terr_cold_live_records_conversation_done)
{
    struct xit_tune_history history;
    struct xit_tune_params params;
    size_t before;
    size_t frames;

    history_clear(&history);
    params.freq_hz = 473142000ull;
    params.skip_preamble = 1u;
    live_io_up();

    XIT_CHECK_INT(history.terr_conv_done, 0u);

    /* A failed tune must not set the flag: the conversation did not complete. */
    params.freq_hz = 0u;
    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBT, &params,
                      XIT_TUNE_CONV_LIVE_TERR, XIT_PRETUNE_DELAYS_ON, &history),
                  XIT_ERR_RANGE);
    XIT_CHECK_INT(history.terr_conv_done, 0u);
    XIT_CHECK_INT(history.completed, 0u);

    params.freq_hz = 473142000ull;
    before = g_live_io.out_count;
    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBT, &params,
                      XIT_TUNE_CONV_LIVE_TERR, XIT_PRETUNE_DELAYS_ON, &history),
                  XIT_OK);
    frames = g_live_io.out_count - before;
    XIT_CHECK(frames > TERR_TUNE_FRAMES); /* cold 233 + the conversation */
    XIT_CHECK(live_io_conv_frames(before, g_live_io.out_count) > 0u);
    XIT_CHECK_INT(history.terr_conv_done, 1u);
    XIT_CHECK_INT(history.completed, 1u);
    XIT_CHECK_INT(history.last_band, XIT_BAND_ISDBT);

    live_io_down();
}

/* [CCP-24] T2: a satellite tune first leaves terr_conv_done clear, so the
 * following terrestrial tune is still a first-for-the-session conversation even
 * though it is a cross-band return and therefore cold. It must actually emit the
 * 0x33/0x34 block, not merely complete. */
TEST_CASE(sat_then_terr_still_runs_live_conversation)
{
    struct xit_tune_history history;
    struct xit_tune_params params;
    size_t before;

    history_clear(&history);
    params.skip_preamble = 1u;
    live_io_up();

    params.freq_hz = 11996000000ull;
    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBS, &params, XIT_TUNE_CONV_OFF,
                      XIT_PRETUNE_DELAYS_ON, &history),
                  XIT_OK);
    XIT_CHECK_INT(history.terr_conv_done, 0u);
    XIT_CHECK_INT(history.last_band, XIT_BAND_ISDBS);

    params.freq_hz = 473142000ull;
    XIT_CHECK_INT(history_terr_selection(&history), XIT_TUNE_CONV_LIVE_TERR);
    before = g_live_io.out_count;
    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBT, &params,
                      history_terr_selection(&history), XIT_PRETUNE_DELAYS_ON,
                      &history),
                  XIT_OK);
    XIT_CHECK(live_io_conv_frames(before, g_live_io.out_count) > 0u);
    XIT_CHECK_INT(history.terr_conv_done, 1u);
    XIT_CHECK_INT(history.completed, 2u);

    live_io_down();
}

/* [CCP-24] T3 / BENCH-X390-20261107: terr -> sat -> terr through the job's
 * selection. The return terrestrial tune is cold (last_band is ISDBS) but the
 * session has already run the live conversation, so it must compose with OFF:
 * the span carries no 0x33/0x34 block and is exactly the 233-frame cold
 * composition, and the tune completes instead of stalling at the 0x4956 gate. */
TEST_CASE(terr_sat_terr_return_omits_conversation)
{
    struct xit_tune_history history;
    struct xit_tune_params params;
    size_t before;
    size_t frames;

    history_clear(&history);
    params.skip_preamble = 1u;
    live_io_up();

    /* 1. First terrestrial tune: cold with the live conversation. */
    params.freq_hz = 473142000ull;
    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBT, &params,
                      history_terr_selection(&history), XIT_PRETUNE_DELAYS_ON,
                      &history),
                  XIT_OK);
    XIT_CHECK_INT(history.terr_conv_done, 1u);

    /* 2. Satellite: conversation-OFF cold composition (CCP-23). */
    params.freq_hz = 11996000000ull;
    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBS, &params, XIT_TUNE_CONV_OFF,
                      XIT_PRETUNE_DELAYS_ON, &history),
                  XIT_OK);
    XIT_CHECK_INT(history.last_band, XIT_BAND_ISDBS);

    /* 3. The cross-band return: cold composition, conversation selected OFF. */
    params.freq_hz = 473142000ull;
    XIT_CHECK_INT(history_terr_selection(&history), XIT_TUNE_CONV_OFF);
    before = g_live_io.out_count;
    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBT, &params,
                      history_terr_selection(&history), XIT_PRETUNE_DELAYS_ON,
                      &history),
                  XIT_OK);
    frames = g_live_io.out_count - before;
    XIT_CHECK_INT(frames, TERR_TUNE_FRAMES);
    XIT_CHECK_INT(live_io_conv_frames(before, g_live_io.out_count), 0u);
    XIT_CHECK_INT(history.terr_conv_done, 1u);
    XIT_CHECK_INT(history.completed, 3u);

    live_io_down();
}

/* [CCP-24] T4: the CCP-20 warm same-band retune is unchanged. It still takes the
 * 51-frame composition with LIVE_TERR passed (the warm body ignores conv), emits
 * no conversation, and must not set or clear terr_conv_done. The existing CCP-20
 * cases above are untouched and must keep passing. */
TEST_CASE(warm_retune_unchanged_with_conversation_done)
{
    struct xit_tune_history history;
    struct xit_tune_params params;
    size_t before;
    size_t frames;

    history_clear(&history);
    params.freq_hz = 473142000ull;
    params.skip_preamble = 1u;
    live_io_up();

    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBT, &params,
                      history_terr_selection(&history), XIT_PRETUNE_DELAYS_ON,
                      &history),
                  XIT_OK);
    XIT_CHECK_INT(history.terr_conv_done, 1u);

    before = g_live_io.out_count;
    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBT, &params,
                      XIT_TUNE_CONV_LIVE_TERR, XIT_PRETUNE_DELAYS_ON, &history),
                  XIT_OK);
    frames = g_live_io.out_count - before;
    XIT_CHECK_INT(frames, WARM_RETUNE_FRAMES);
    XIT_CHECK_INT(live_io_conv_frames(before, g_live_io.out_count), 0u);
    XIT_CHECK_INT(history.terr_conv_done, 1u);

    live_io_down();
}

/* [CCP-24] T5: a history reset (the FFI clears all four fields on init and on a
 * device open) puts the session back to cold-conversation state, and the next
 * terrestrial tune selects LIVE again and really runs it. */
TEST_CASE(history_reset_selects_live_again)
{
    struct xit_tune_history history;
    struct xit_tune_params params;
    size_t before;

    history_clear(&history);
    params.freq_hz = 473142000ull;
    params.skip_preamble = 1u;
    live_io_up();

    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBT, &params,
                      history_terr_selection(&history), XIT_PRETUNE_DELAYS_ON,
                      &history),
                  XIT_OK);
    XIT_CHECK_INT(history.terr_conv_done, 1u);

    /* The reset the FFI performs on xit_init and on a device (re)open. */
    history_clear(&history);
    XIT_CHECK_INT(history.terr_conv_done, 0u);
    XIT_CHECK_INT(history.completed, 0u);
    XIT_CHECK_INT(history_terr_selection(&history), XIT_TUNE_CONV_LIVE_TERR);

    before = g_live_io.out_count;
    XIT_CHECK_INT(xit_tune_params_conv_delays_history(
                      &g_dev, XIT_BAND_ISDBT, &params,
                      history_terr_selection(&history), XIT_PRETUNE_DELAYS_ON,
                      &history),
                  XIT_OK);
    XIT_CHECK(live_io_conv_frames(before, g_live_io.out_count) > 0u);
    XIT_CHECK_INT(history.terr_conv_done, 1u);

    live_io_down();
}

/* ========================================================================== */
/* [CCP-25] Satellite warm retune and the TSID table.                         */
/*                                                                           */
/* All expectations here are literal: the 35-frame composition of             */
/* DESIGN-CCP25 section 1.7, the five table rows of Appendix B, and the cold  */
/* e9 patch of section 4.4. The tests never read data/scan-records.jsonl and  */
/* never take the composition from the generated tables, so a table           */
/* regeneration that changes a byte fails here instead of redefining the      */
/* expectation.                                                               */
/* ========================================================================== */

#define WARM_SAT_PREFIX_FRAMES 9u
#define WARM_SAT_SCRIPT_FRAMES 17u
#define WARM_SAT_POST_FRAMES 9u
#define WARM_SAT_E9_INDEX 1u
#define WARM_SAT_BURST_INDEX 22u
#define COLD_SAT_E9_INDEX 81u
#define COLD_SAT_BURST_INDEX (PRETUNE_SAT_STEPS + RUNUP_STEPS + 1u + 13u)
#define COLD_SAT_FRAMES 198u

/* One literal frame of DESIGN-CCP25 section 1.7 / Appendix C. `data` holds the
 * 0x2b payload or the single XDATA byte; the e9 word and the burst's field are
 * the only values the target supplies. */
struct sat_warm_expect {
    uint8_t cmd;
    uint16_t addr;
    size_t n;
    uint8_t data[9];
};

static const struct sat_warm_expect g_warm_sat[WARM_SAT_FRAMES] = {
    /* 0-3: xit_sat_pretune_table[80..83] */
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0x00u, 0xC0u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 4u, {0xE9u, 0x40u, 0xF1u, 0x00u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0x00u, 0x00u}},
    {XIT_CMD_WRITE_MEM, 0x0000F424u, 1u, {0x01u}},
    /* 4-6: run-up rows 1..3 */
    {XIT_CMD_REG_WRITE, 0x03C8u, 1u, {0xA9u}},
    {XIT_CMD_WRITE_MEM, 0x0000F424u, 1u, {0x00u}},
    {XIT_CMD_REG_READ, 0x03C8u, 1u, {0x00u}},
    /* 7-8: vendor framing and the demod stop */
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0x00u, 0x00u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0xC3u, 0x01u}},
    /* 9-25: xit_sat_table[0..16], row 13 carries the field */
    {XIT_CMD_REG_WRITE, 0x03CCu, 2u, {0x08u, 0x01u}},
    {XIT_CMD_REG_WRITE, 0x03C0u, 2u, {0x15u, 0x02u}},
    {XIT_CMD_REG_WRITE, 0x03C0u, 2u, {0x43u, 0xC0u}},
    {XIT_CMD_REG_WRITE, 0x03C0u, 2u, {0x01u, 0x01u}},
    {XIT_CMD_REG_WRITE, 0x03C0u, 2u, {0x6Bu, 0x00u}},
    {XIT_CMD_REG_WRITE, 0x03C0u, 2u, {0x40u, 0x06u}},
    {XIT_CMD_REG_WRITE, 0x03C0u, 9u,
     {0x04u, 0x84u, 0x40u, 0x01u, 0x8Au, 0x38u, 0x1Eu, 0x02u, 0x24u}},
    {XIT_CMD_REG_WRITE, 0x03C0u, 2u, {0x44u, 0x01u}},
    {XIT_CMD_REG_WRITE, 0x03C0u, 2u, {0x7Cu, 0x01u}},
    {XIT_CMD_REG_WRITE, 0x03C0u, 4u, {0x0Cu, 0x7Fu, 0x02u, 0x9Eu}},
    {XIT_CMD_REG_WRITE, 0x03C0u, 2u, {0x7Cu, 0x00u}},
    {XIT_CMD_REG_WRITE, 0x03C0u, 2u, {0x1Eu, 0xA4u}},
    {XIT_CMD_REG_WRITE, 0x03C0u, 2u, {0x0Cu, 0xFFu}},
    {XIT_CMD_REG_WRITE, 0x03C0u, 8u,
     {0x0Fu, 0x16u, 0x1Cu, 0x07u, 0x05u, 0xFFu, 0x00u, 0x01u}},
    {XIT_CMD_REG_WRITE, 0x03C0u, 2u, {0x05u, 0x00u}},
    {XIT_CMD_REG_WRITE, 0x03C0u, 2u, {0x04u, 0x80u}},
    {XIT_CMD_REG_WRITE, 0x03CCu, 2u, {0x08u, 0x00u}},
    /* 26-34: xit_sat_post_table[0..8] */
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0x00u, 0x00u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0xFEu, 0x01u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0x00u, 0x00u}},
    {XIT_CMD_WRITE_MEM, 0x0000F424u, 1u, {0x01u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 1u, {0xA9u}},
    {XIT_CMD_WRITE_MEM, 0x0000F424u, 1u, {0x00u}},
    {XIT_CMD_REG_READ, 0x03C8u, 1u, {0x00u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0x00u, 0x00u}},
    {XIT_CMD_REG_WRITE, 0x03C8u, 2u, {0xC3u, 0x00u}},
};

/* Compares the 35 frames at `base` with the literal table, substituting the
 * target's TSID word and field bytes. */
static void check_sat_warm_literal(size_t base, uint32_t field, uint16_t tsid)
{
    size_t i;

    for (i = 0u; i < WARM_SAT_FRAMES; i++) {
        const struct sat_warm_expect *e = &g_warm_sat[i];
        uint8_t expected[9];
        const uint8_t *frame;
        size_t len = 0u;
        size_t j;

        (void)memcpy(expected, e->data, sizeof(expected));
        if (i == WARM_SAT_E9_INDEX) {
            expected[1] = (uint8_t)(tsid >> 8);
            expected[2] = (uint8_t)(tsid & 0xFFu);
        } else if (i == WARM_SAT_BURST_INDEX) {
            expected[2] = (uint8_t)(field & 0xFFu);
            expected[3] = (uint8_t)((field >> 8) & 0xFFu);
            expected[4] = (uint8_t)((field >> 16) & 0xFFu);
        }
        frame = xit_fake_out_frame(&g_fake, base + i, &len);
        XIT_CHECK(frame != NULL);
        if (frame == NULL) {
            continue;
        }
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
        XIT_CHECK_INT(frame[XIT_OUT_OFF_CMD], e->cmd);
        if (e->cmd == XIT_CMD_WRITE_MEM) {
            XIT_CHECK_INT(len, 13u); /* 4 header + 7 args + 2 checksum */
            XIT_CHECK_INT(frame[4], 1u);
            XIT_CHECK_INT(frame[5], XIT_MEM_SPACE);
            XIT_CHECK_INT((uint32_t)frame[6] << 24 |
                              (uint32_t)frame[7] << 16 |
                              (uint32_t)frame[8] << 8 | (uint32_t)frame[9],
                          e->addr);
            XIT_CHECK_INT(frame[10], expected[0]);
        } else {
            XIT_CHECK_INT((uint32_t)frame[5] << 8 | (uint32_t)frame[6],
                          e->addr);
            XIT_CHECK_INT(frame[4], e->n);
            if (e->cmd == XIT_CMD_REG_WRITE) {
                XIT_CHECK_INT(len, 9u + e->n);
                for (j = 0u; j < e->n; j++) {
                    XIT_CHECK_INT(frame[7 + j], expected[j]);
                }
            } else {
                XIT_CHECK_INT(len, 9u);
            }
        }
    }
}

/* Whole-sequence scans required by T-COMP-1: one e9, no band select, no 81 FE,
 * no card 0x33/0x34/0x35, no TS-status d8e6/d8e9/d8e8, no poll selector, no
 * 0x03c0 write outside the 17 script rows, one f424 <- 01 in the 9-op prefix. */
static void check_warm_satellite_invariants(size_t base)
{
    size_t i;
    size_t e9 = 0u;
    size_t band = 0u;
    size_t bus = 0u;
    size_t conv = 0u;
    size_t ts_status = 0u;
    size_t poll = 0u;
    size_t measure = 0u;
    size_t measure_outside = 0u;
    size_t f424_one = 0u;

    for (i = 0u; i < WARM_SAT_FRAMES; i++) {
        const uint8_t *frame;
        size_t len = 0u;
        uint16_t addr;

        frame = xit_fake_out_frame(&g_fake, base + i, &len);
        XIT_CHECK(frame != NULL);
        if (frame == NULL) {
            continue;
        }
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
        XIT_CHECK_INT(frame[XIT_OUT_OFF_SEQ], (uint8_t)(base + i));
        if (frame_is_band_select_write(frame, len) != 0) {
            band++;
        }
        if (frame[2] == XIT_CMD_CARD_READ || frame[2] == XIT_CMD_CARD_WRITE ||
            frame[2] == XIT_CMD_CTRL35) {
            conv++;
        }
        if (frame[2] == XIT_CMD_WRITE_MEM && len >= 13u) {
            uint32_t mem_addr = ((uint32_t)frame[6] << 24) |
                                ((uint32_t)frame[7] << 16) |
                                ((uint32_t)frame[8] << 8) |
                                (uint32_t)frame[9];

            if (mem_addr == 0x0000D8E6u || mem_addr == 0x0000D8E9u ||
                mem_addr == 0x0000D8E8u) {
                ts_status++;
            }
            if (i < WARM_SAT_PREFIX_FRAMES && mem_addr == 0x0000F424u &&
                frame[10] == 0x01u) {
                f424_one++;
            }
        }
        if (frame[2] != XIT_CMD_REG_WRITE || len < 9u) {
            continue;
        }
        addr = (uint16_t)(((uint16_t)frame[5] << 8) | (uint16_t)frame[6]);
        if (addr == 0x03C8u && frame[4] >= 1u && frame[7] == 0xE9u) {
            e9++;
        }
        if (addr == 0x03C8u && frame[4] == 2u && frame[7] == 0x00u &&
            (frame[8] == 0x60u || frame[8] == 0xA0u)) {
            poll++;
        }
        if (addr == 0x03C8u && frame[4] == 2u && frame[7] == 0x81u &&
            frame[8] == 0xFEu) {
            bus++;
        }
        if (addr == 0x03C0u) {
            measure++;
            if (i < WARM_SAT_PREFIX_FRAMES ||
                i >= WARM_SAT_PREFIX_FRAMES + WARM_SAT_SCRIPT_FRAMES) {
                measure_outside++;
            }
        }
    }
    XIT_CHECK_INT(e9, 1u);
    XIT_CHECK_INT(band, 0u);
    XIT_CHECK_INT(bus, 0u);
    XIT_CHECK_INT(conv, 0u);
    XIT_CHECK_INT(ts_status, 0u);
    XIT_CHECK_INT(poll, 0u);
    XIT_CHECK_INT(measure, 15u);
    XIT_CHECK_INT(measure_outside, 0u);
    XIT_CHECK_INT(f424_one, 1u);
}

/* Asserts the cold composition's row-81 TSID word. */
static void check_cold_satellite_e9(size_t base, uint16_t tsid)
{
    const uint8_t *frame;
    size_t len = 0u;

    frame = xit_fake_out_frame(&g_fake, base + COLD_SAT_E9_INDEX, &len);
    XIT_CHECK(frame != NULL);
    if (frame == NULL) {
        return;
    }
    XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
    XIT_CHECK_INT(frame[4], 4u);
    XIT_CHECK_INT((uint32_t)frame[5] << 8 | (uint32_t)frame[6], 0x03C8u);
    XIT_CHECK_INT(frame[7], 0xE9u);
    XIT_CHECK_INT(frame[8], (uint8_t)(tsid >> 8));
    XIT_CHECK_INT(frame[9], (uint8_t)(tsid & 0xFFu));
    XIT_CHECK_INT(frame[10], 0x00u);
}

/* Asserts the cold script burst's LE24 field. */
static void check_cold_satellite_field(size_t base, uint32_t field)
{
    const uint8_t *frame;
    size_t len = 0u;

    frame = xit_fake_out_frame(&g_fake, base + COLD_SAT_BURST_INDEX, &len);
    XIT_CHECK(frame != NULL);
    if (frame == NULL) {
        return;
    }
    XIT_CHECK_INT(frame[2], XIT_CMD_REG_WRITE);
    XIT_CHECK_INT(frame[4], 8u);
    XIT_CHECK_INT((uint32_t)frame[5] << 8 | (uint32_t)frame[6], 0x03C0u);
    XIT_CHECK_INT(frame[7], 0x0Fu);
    XIT_CHECK_INT(frame[8], 0x16u);
    XIT_CHECK_INT(frame[9], (uint8_t)(field & 0xFFu));
    XIT_CHECK_INT(frame[10], (uint8_t)((field >> 8) & 0xFFu));
    XIT_CHECK_INT(frame[11], (uint8_t)((field >> 16) & 0xFFu));
}

/* T-COMP-1: the exact 35-frame composition and its whole-sequence invariants. */
TEST_CASE(warm_satellite_composition_frames)
{
    struct xit_tune_history history;

    history_set_warm(&history, XIT_BAND_ISDBS);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 11996000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), WARM_SAT_FRAMES);
    check_sat_warm_literal(0u, 329500u, 0x40F1u);
    check_warm_satellite_invariants(0u);
    /* [FIX8] The warm satellite body is a satellite composition too: the
     * vendor's 11 + 51 ms script waits, no post-close settle. The generated
     * pre-tune entries are still zero, so the total is exactly 62 ms. */
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake),
                  XIT_SAT_VENDOR_WAIT_AFTER_BURST_MS +
                      XIT_SAT_VENDOR_WAIT_BEFORE_CLOSE_MS);
    XIT_CHECK_INT(history.completed, 2u);
    XIT_CHECK_INT(history.last_band, XIT_BAND_ISDBS);
    XIT_CHECK_INT(history.last_band_valid, 1u);
    device_down();
}

/* T-COMP-2: two of the six record fast gaps are transponder changes; all four
 * non-329500 targets are warm and differ from it only in the e9 word and the
 * burst's field bytes. */
TEST_CASE(warm_satellite_target_changes)
{
    static const struct {
        uint64_t freq_hz;
        uint32_t field;
        uint16_t tsid;
    } targets[4] = {
        {12291000000ull, 403250u, 0x6020u},
        {12331000000ull, 413250u, 0x7040u},
        {11727480000ull, 262370u, 0x4011u},
        {12731000000ull, 513250u, 0x7180u},
    };
    struct xit_tune_history history;
    size_t t;
    size_t i;

    /* T-COMP-1's 329500 composition is the reference. */
    history_set_warm(&history, XIT_BAND_ISDBS);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 11996000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), WARM_SAT_FRAMES);
    frame_log_take(&g_frame_log_a);
    XIT_CHECK_INT(g_frame_log_a.count, WARM_SAT_FRAMES);
    device_down();

    for (t = 0u; t < 4u; t++) {
        size_t diff_bytes = 0u;

        history_set_warm(&history, XIT_BAND_ISDBS);
        device_up();
        XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, targets[t].freq_hz,
                                       XIT_TUNE_CONV_OFF,
                                       XIT_PRETUNE_DELAYS_ON, &history),
                      XIT_OK);
        XIT_CHECK_INT(xit_fake_out_count(&g_fake), WARM_SAT_FRAMES);
        check_sat_warm_literal(0u, targets[t].field, targets[t].tsid);
        /* The target's e9 word is the only prefix difference. */
        {
            const uint8_t *frame;
            size_t len = 0u;

            frame = xit_fake_out_frame(&g_fake, WARM_SAT_E9_INDEX, &len);
            XIT_CHECK(frame != NULL);
            if (frame != NULL) {
                XIT_CHECK_INT(frame[7], 0xE9u);
                XIT_CHECK_INT(frame[8], (uint8_t)(targets[t].tsid >> 8));
                XIT_CHECK_INT(frame[9],
                              (uint8_t)(targets[t].tsid & 0xFFu));
                XIT_CHECK_INT(frame[10], 0x00u);
            }
            frame = xit_fake_out_frame(&g_fake, WARM_SAT_BURST_INDEX, &len);
            XIT_CHECK(frame != NULL);
            if (frame != NULL) {
                XIT_CHECK_INT(frame[9], (uint8_t)(targets[t].field & 0xFFu));
                XIT_CHECK_INT(frame[10],
                              (uint8_t)((targets[t].field >> 8) & 0xFFu));
                XIT_CHECK_INT(frame[11],
                              (uint8_t)((targets[t].field >> 16) & 0xFFu));
            }
        }
        /* Every frame other than 1 and 22 is identical to T-COMP-1. */
        frame_log_take(&g_frame_log_b);
        XIT_CHECK_INT(frame_log_diff(&g_frame_log_a, &g_frame_log_b,
                                     &diff_bytes),
                      2u);
        for (i = 0u; i < WARM_SAT_FRAMES; i++) {
            int differs;

            if (i == WARM_SAT_E9_INDEX || i == WARM_SAT_BURST_INDEX) {
                continue;
            }
            differs = (g_frame_log_a.len[i] != g_frame_log_b.len[i]) ||
                      (memcmp(g_frame_log_a.frame[i], g_frame_log_b.frame[i],
                              g_frame_log_a.len[i]) != 0);
            XIT_CHECK_INT(differs, 0);
        }
        device_down();
    }
}

/* T-COMP-3: the same composition as a literal 35-entry record table (the
 * bytes, not data/scan-records.jsonl, so the case runs offline). */
TEST_CASE(warm_satellite_record_shape)
{
    struct xit_tune_history history;

    XIT_CHECK_INT(sizeof(g_warm_sat) / sizeof(g_warm_sat[0]), WARM_SAT_FRAMES);
    XIT_CHECK_INT(WARM_SAT_PREFIX_FRAMES + WARM_SAT_SCRIPT_FRAMES +
                      WARM_SAT_POST_FRAMES,
                  WARM_SAT_FRAMES);

    history_set_warm(&history, XIT_BAND_ISDBS);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 11996000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), WARM_SAT_FRAMES);
    check_sat_warm_literal(0u, 329500u, 0x40F1u);
    device_down();
}

/* T-HIST-1: the first satellite tune of a session is the 198-frame cold
 * composition, and its e9 row is patched to the target (Q4/D7). */
TEST_CASE(first_satellite_is_cold)
{
    struct xit_tune_history history;

    history_clear(&history);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), COLD_SAT_FRAMES);
    check_cold_satellite_e9(0u, 0x6020u);
    check_cold_satellite_field(0u, 403250u);
    /* [FIX8] 8 captured pre-tune waits (64 ms) + the vendor's 11 + 51 ms. */
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake), 64u + 62u);
    XIT_CHECK_INT(history.completed, 1u);
    XIT_CHECK_INT(history.last_band, XIT_BAND_ISDBS);
    XIT_CHECK_INT(history.last_band_valid, 1u);
    device_down();
}

/* T-HIST-2: a second same-band satellite tune is the 35-frame warm path, even
 * when the transponder changes (the e9 tracks the target, not prev). */
TEST_CASE(sat_to_sat_is_warm)
{
    struct xit_tune_history history;
    size_t before;

    history_clear(&history);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), COLD_SAT_FRAMES);

    before = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12331000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake) - before, WARM_SAT_FRAMES);
    check_sat_warm_literal(before, 413250u, 0x7040u);
    check_warm_satellite_invariants(before);
    XIT_CHECK_INT(history.completed, 2u);
    XIT_CHECK_INT(history.last_band, XIT_BAND_ISDBS);
    device_down();
}

/* T-HIST-3: a terrestrial tune first makes the satellite call cross-band, so it
 * stays cold; the satellite after that is warm. */
TEST_CASE(terr_to_sat_is_cold)
{
    struct xit_tune_history history;
    size_t before;

    history_clear(&history);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBT, 473142000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), TERR_TUNE_FRAMES);
    XIT_CHECK_INT(history.last_band, XIT_BAND_ISDBT);

    before = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake) - before, COLD_SAT_FRAMES);
    XIT_CHECK_INT(history.last_band, XIT_BAND_ISDBS);

    before = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake) - before, WARM_SAT_FRAMES);
    XIT_CHECK_INT(history.completed, 3u);
    device_down();
}

/* T-HIST-4: satellite then terrestrial stays the cold 233-frame composition
 * (never the satellite warm prefix). On the fake job both bands select
 * XIT_TUNE_CONV_OFF; the live branch is the existing CCP-24 offline-transport
 * case, whose selection expression this test still pins. */
TEST_CASE(sat_to_terr_follows_ccp24)
{
    struct xit_tune_history history;
    size_t before;
    size_t i;
    size_t e9 = 0u;
    size_t sat_head = 0u;

    history_clear(&history);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(history.terr_conv_done, 0u);
    /* The libusb job would run LIVE_TERR here; the fake job selects OFF. */
    XIT_CHECK_INT(history_terr_selection(&history), XIT_TUNE_CONV_LIVE_TERR);

    before = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBT, 473142000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake) - before, TERR_TUNE_FRAMES);
    XIT_CHECK_INT(history.last_band, XIT_BAND_ISDBT);

    /* No satellite warm prefix in the terrestrial return: no e9 write and no
     * 0x03c8 <- 00 c0. */
    for (i = before; i < xit_fake_out_count(&g_fake); i++) {
        const uint8_t *frame;
        size_t len = 0u;

        frame = xit_fake_out_frame(&g_fake, i, &len);
        XIT_CHECK(frame != NULL);
        if (frame == NULL || frame[2] != XIT_CMD_REG_WRITE || len < 9u) {
            continue;
        }
        if (((uint32_t)frame[5] << 8 | (uint32_t)frame[6]) != 0x03C8u) {
            continue;
        }
        if (frame[4] >= 1u && frame[7] == 0xE9u) {
            e9++;
        }
        if (frame[4] == 2u && frame[7] == 0x00u && frame[8] == 0xC0u) {
            sat_head++;
        }
    }
    XIT_CHECK_INT(e9, 0u);
    XIT_CHECK_INT(sat_head, 0u);

    /* The session bit flips the same expression to OFF (CCP-24). */
    history.terr_conv_done = 1u;
    XIT_CHECK_INT(history_terr_selection(&history), XIT_TUNE_CONV_OFF);
    device_down();
}

/* T-HIST-5: the FFI reset (history_clear is tune_history_reset's exact field
 * clear) puts the session back to cold; completed restarts at 1. */
TEST_CASE(reset_returns_to_cold)
{
    struct xit_tune_history history;
    size_t before;

    history_clear(&history);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    before = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake) - before, WARM_SAT_FRAMES);
    XIT_CHECK_INT(history.completed, 2u);

    /* The xit_init / owner_open reset. */
    history_clear(&history);
    before = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake) - before, COLD_SAT_FRAMES);
    XIT_CHECK_INT(history.completed, 1u);
    device_down();
}

/* T-HIST-6: BS-03 (field 271930) is not in the table, so a warm-eligible
 * history still takes the cold composition with the legacy e9 40 f1 00. */
TEST_CASE(unknown_target_is_cold)
{
    struct xit_tune_history history;
    size_t before;

    history_clear(&history);
    device_up();
    xit_log_set(capture_log_event, NULL);
    capture_log_reset();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(history.completed, 1u);
    /* A known field carries no fallback note. */
    XIT_CHECK_INT(g_log_capture.count, 0u);

    capture_log_reset();
    before = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 11765720000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake) - before, COLD_SAT_FRAMES);
    check_cold_satellite_e9(before, 0x40F1u);
    check_cold_satellite_field(before, 271930u);
    /* [CCP-25 D7] Exactly one fallback note, field in `a`, tag in `b`. */
    XIT_CHECK_INT(g_log_capture.count, 1u);
    XIT_CHECK_INT(g_log_capture.event, XIT_LOG_ERROR);
    XIT_CHECK_INT(g_log_capture.a, 271930);
    XIT_CHECK_INT(g_log_capture.b, XIT_TSID_LOG_TAG);
    xit_log_set(NULL, NULL);
    XIT_CHECK_INT(history.completed, 2u);
    XIT_CHECK_INT(history.last_band, XIT_BAND_ISDBS);
    device_down();
}

/* T-HIST-7 (D11): a failed tune clears warm validity for both bands, so the
 * next call is cold; completed is not incremented and terr_conv_done is kept. */
TEST_CASE(failed_tune_does_not_promote)
{
    struct xit_tune_history history;
    size_t before;

    /* Satellite half. */
    history_clear(&history);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(history.completed, 1u);
    XIT_CHECK_INT(history.last_band_valid, 1u);
    history.terr_conv_done = 1u; /* D11 must not clear it on a failure */

    /* Force the warm call's first frame to fail (non-zero device status). */
    xit_fake_set_status(&g_fake, 0x05u);
    before = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_ERR_STATUS);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake) - before, 1u);
    XIT_CHECK_INT(history.completed, 1u);
    XIT_CHECK_INT(history.last_band_valid, 0u);
    XIT_CHECK_INT(history.terr_conv_done, 1u);
    xit_fake_set_status(&g_fake, 0u);

    /* The next call must be cold. */
    before = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake) - before, COLD_SAT_FRAMES);
    XIT_CHECK_INT(history.completed, 2u);
    device_down();

    /* Terrestrial half: the same shared selector rule. */
    history_clear(&history);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBT, 473142000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(history.last_band_valid, 1u);
    xit_fake_set_status(&g_fake, 0x05u);
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBT, 473142000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_ERR_STATUS);
    XIT_CHECK_INT(history.completed, 1u);
    XIT_CHECK_INT(history.last_band_valid, 0u);
    xit_fake_set_status(&g_fake, 0u);
    before = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBT, 473142000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake) - before, TERR_TUNE_FRAMES);
    XIT_CHECK_INT(history.completed, 2u);
    device_down();
}

/* T-HIST-8: a terrestrial conversation is refused before any frame on a
 * satellite warm tune; OFF/BS/LIVE_BS are accepted and emit the same 35. */
TEST_CASE(band_mismatch_conversation)
{
    static const enum xit_tune_conv accepted[3] = {
        XIT_TUNE_CONV_OFF, XIT_TUNE_CONV_BS, XIT_TUNE_CONV_LIVE_BS};
    static const enum xit_tune_conv refused[2] = {XIT_TUNE_CONV_TERR,
                                                  XIT_TUNE_CONV_LIVE_TERR};
    struct xit_tune_history history;
    size_t before;
    size_t i;

    history_set_warm(&history, XIT_BAND_ISDBS);
    device_up();
    for (i = 0u; i < 2u; i++) {
        before = xit_fake_out_count(&g_fake);
        XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                       refused[i], XIT_PRETUNE_DELAYS_ON,
                                       &history),
                      XIT_ERR_ARG);
        XIT_CHECK_INT(xit_fake_out_count(&g_fake), before);
    }
    for (i = 0u; i < 3u; i++) {
        before = xit_fake_out_count(&g_fake);
        XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                       accepted[i], XIT_PRETUNE_DELAYS_ON,
                                       &history),
                      XIT_OK);
        XIT_CHECK_INT(xit_fake_out_count(&g_fake) - before, WARM_SAT_FRAMES);
        check_sat_warm_literal(before, 403250u, 0x6020u);
        check_warm_satellite_invariants(before);
    }
    XIT_CHECK_INT(history.completed, 4u); /* initial 1 + three accepted */
    device_down();
}

/* T-FALLBACK-1: the unknown-target path from a warm-eligible history is the cold
 * composition byte for byte, not a 35-frame prefix. */
TEST_CASE(unknown_cold_is_byte_identical)
{
    struct xit_tune_history history;
    size_t diff_bytes = 0u;

    history_clear(&history);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 11765720000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), COLD_SAT_FRAMES);
    check_cold_satellite_e9(0u, 0x40F1u);
    frame_log_take(&g_frame_log_a);
    device_down();

    history_set_warm(&history, XIT_BAND_ISDBS);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 11765720000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), COLD_SAT_FRAMES);
    check_cold_satellite_e9(0u, 0x40F1u);
    frame_log_take(&g_frame_log_b);
    XIT_CHECK_INT(frame_log_diff(&g_frame_log_a, &g_frame_log_b, &diff_bytes),
                  0u);
    XIT_CHECK_INT(diff_bytes, 0u);
    /* The cold head is the pretune's first XDATA write (d8b7 = 00), not the
     * warm 9-op prefix's first 0x03c8 write. */
    {
        const uint8_t *frame;
        size_t len = 0u;

        frame = xit_fake_out_frame(&g_fake, 0u, &len);
        XIT_CHECK(frame != NULL);
        if (frame != NULL) {
            XIT_CHECK_INT(frame[2], XIT_CMD_WRITE_MEM);
            XIT_CHECK_INT((uint32_t)frame[6] << 24 |
                              (uint32_t)frame[7] << 16 |
                              (uint32_t)frame[8] << 8 | (uint32_t)frame[9],
                          0x0000D8B7u);
        }
    }
    XIT_CHECK_INT(history.completed, 2u);
    device_down();
}

/* T-FALLBACK-2: on a known non-329500 cold tune only the two e9 payload bytes
 * differ (plus the requested field's three burst bytes); 329500 is unchanged and
 * an unknown target keeps the legacy word. */
TEST_CASE(known_cold_patch_only_e9)
{
    static const uint8_t legacy_e9[4] = {0xE9u, 0x40u, 0xF1u, 0x00u};
    struct xit_tune_history history;
    size_t diff_bytes = 0u;
    size_t i;

    /* 403250: patched to 60 20. */
    history_clear(&history);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), COLD_SAT_FRAMES);
    check_cold_satellite_e9(0u, 0x6020u);
    check_cold_satellite_field(0u, 403250u);
    frame_log_take(&g_frame_log_a);
    device_down();

    /* The generated row is untouched: the patch is a tune-time overlay. */
    XIT_CHECK_INT(xit_sat_pretune_table[COLD_SAT_E9_INDEX].len, 4u);
    XIT_CHECK_MEM(xit_sat_pretune_table[COLD_SAT_E9_INDEX].data, legacy_e9,
                  sizeof(legacy_e9));

    /* 329500: e9 40 f1 (unchanged), only the field differs from 403250. */
    history_clear(&history);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 11996000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), COLD_SAT_FRAMES);
    check_cold_satellite_e9(0u, 0x40F1u);
    check_cold_satellite_field(0u, 329500u);
    frame_log_take(&g_frame_log_b);
    device_down();

    XIT_CHECK_INT(frame_log_diff(&g_frame_log_a, &g_frame_log_b, &diff_bytes),
                  2u); /* e9 frame + burst frame */
    XIT_CHECK_INT(diff_bytes, 5u); /* 2 e9 bytes + 3 field bytes */
    for (i = 0u; i < COLD_SAT_FRAMES; i++) {
        int differs = (g_frame_log_a.len[i] != g_frame_log_b.len[i]) ||
                      (memcmp(g_frame_log_a.frame[i], g_frame_log_b.frame[i],
                              g_frame_log_a.len[i]) != 0);

        if (i == COLD_SAT_E9_INDEX || i == COLD_SAT_BURST_INDEX) {
            XIT_CHECK_INT(differs, 1);
        } else {
            XIT_CHECK_INT(differs, 0);
        }
    }

    /* 271930 (unknown): legacy word, only the burst field differs from 329500. */
    history_clear(&history);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 11765720000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), COLD_SAT_FRAMES);
    check_cold_satellite_e9(0u, 0x40F1u);
    check_cold_satellite_field(0u, 271930u);
    frame_log_take(&g_frame_log_a);
    XIT_CHECK_INT(frame_log_diff(&g_frame_log_a, &g_frame_log_b, &diff_bytes),
                  1u); /* the burst only */
    XIT_CHECK_INT(diff_bytes, 3u);
    for (i = 0u; i < COLD_SAT_FRAMES; i++) {
        int differs = (g_frame_log_a.len[i] != g_frame_log_b.len[i]) ||
                      (memcmp(g_frame_log_a.frame[i], g_frame_log_b.frame[i],
                              g_frame_log_a.len[i]) != 0);

        if (i == COLD_SAT_BURST_INDEX) {
            XIT_CHECK_INT(differs, 1);
        } else {
            XIT_CHECK_INT(differs, 0);
        }
    }
    device_down();
}

/* T-FALLBACK-3: the satellite warm prefix's generated delay entries are all
 * zero, so neither delays policy makes a wait; the cold path still waits the
 * 8 captured entries / 64 ms. */
TEST_CASE(warm_never_calls_delay)
{
    struct xit_tune_history history;

    history_set_warm(&history, XIT_BAND_ISDBS);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), WARM_SAT_FRAMES);
    /* [FIX8] The generated pre-tune entries are still zero; the 62 ms is the
     * vendor's in-script satellite wait placement. */
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake),
                  XIT_SAT_VENDOR_WAIT_AFTER_BURST_MS +
                      XIT_SAT_VENDOR_WAIT_BEFORE_CLOSE_MS);
    device_down();

    history_set_warm(&history, XIT_BAND_ISDBS);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_OFF,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), WARM_SAT_FRAMES);
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake),
                  XIT_SAT_VENDOR_WAIT_AFTER_BURST_MS +
                      XIT_SAT_VENDOR_WAIT_BEFORE_CLOSE_MS);
    device_down();

    /* The cold satellite composition still waits its generated profile. */
    history_clear(&history);
    device_up();
    XIT_CHECK_INT(run_tune_history(XIT_BAND_ISDBS, 12291000000ull,
                                   XIT_TUNE_CONV_OFF, XIT_PRETUNE_DELAYS_ON,
                                   &history),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), COLD_SAT_FRAMES);
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake), 64u + 62u);
    device_down();
}

/* T-TABLE-1: the five pairs, sorted with no duplicates, and no terrestrial
 * fields. */
TEST_CASE(sat_tsid_table)
{
    static const uint32_t fields[21] = {
    262370u, 271960u, 281550u, 300730u,
    319910u, 329500u, 348680u, 358270u,
    367860u, 403250u, 413250u, 423250u,
    433250u, 443250u, 453250u, 463250u,
    473250u, 483250u, 493250u, 503250u,
    513250u};
    static const uint16_t tsids[21] = {
    0x4011u, 0x4030u, 0x4450u, 0x4090u,
    0x40D0u, 0x40F1u, 0x4730u, 0x4750u,
    0x4770u, 0x6020u, 0x7040u, 0x7060u,
    0x6080u, 0x60A0u, 0x70C0u, 0x70E0u,
    0x7100u, 0x7120u, 0x7140u, 0x7160u,
    0x7180u};
    uint16_t tsid = 0u;
    size_t i;

    XIT_CHECK_INT(XIT_SAT_TSID_COUNT, 21u);
    for (i = 0u; i < 21u; i++) {
        XIT_CHECK_INT(xit_sat_tsid_table[i].field, fields[i]);
        XIT_CHECK_INT(xit_sat_tsid_table[i].tsid, tsids[i]);
        XIT_CHECK_INT(xit_sat_tsid_lookup(fields[i], &tsid), XIT_OK);
        XIT_CHECK_INT(tsid, tsids[i]);
        if (i > 0u) {
            XIT_CHECK(xit_sat_tsid_table[i].field >
                      xit_sat_tsid_table[i - 1u].field);
        }
    }
    XIT_CHECK_INT(xit_sat_tsid_lookup(271930u, &tsid), XIT_ERR_RANGE);
    /* Terrestrial tune fields (kHz) are not satellite wire fields. */
    XIT_CHECK_INT(xit_sat_tsid_lookup(473142u, &tsid), XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_sat_tsid_lookup(0u, &tsid), XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_sat_tsid_lookup(262370u, NULL), XIT_ERR_ARG);
}

/* True when a pretune row is exactly the (op, addr, len, data) token. */
static int pretune_row_is(const struct xit_pretune_step *st, uint8_t op,
                          uint16_t addr, uint8_t len, const uint8_t *data)
{
    size_t i;

    if (st->op != op || st->addr != addr || st->len != len) {
        return 0;
    }
    if (len == 0u) {
        return 1;
    }
    if (st->data == NULL || data == NULL) {
        return 0;
    }
    for (i = 0u; i < (size_t)len; i++) {
        if (st->data[i] != data[i]) {
            return 0;
        }
    }
    return 1;
}

/* T-TABLE-2: row 81 is the only e9 row and rows 80..83 the only occurrence of
 * the 4-op head. */
TEST_CASE(one_e9_row)
{
    static const uint8_t head_80[2] = {0x00u, 0xC0u};
    static const uint8_t head_81[4] = {0xE9u, 0x40u, 0xF1u, 0x00u};
    static const uint8_t head_82[2] = {0x00u, 0x00u};
    static const uint8_t head_83[1] = {0x01u};
    const struct xit_pretune_step *sat = xit_sat_pretune_table;
    const struct xit_pretune_step *terr = xit_terr_pretune_table;
    size_t e9_count = 0u;
    size_t e9_index = 0u;
    size_t head_count = 0u;
    size_t head_index = 0u;
    size_t i;

    XIT_CHECK_INT(XIT_SAT_PRETUNE_STEP_COUNT, 157u);
    for (i = 0u; i < (size_t)XIT_SAT_PRETUNE_STEP_COUNT; i++) {
        if (sat[i].op == XIT_PRETUNE_REGW && sat[i].addr == 0x03C8u &&
            sat[i].len == 4u && sat[i].data != NULL &&
            sat[i].data[0] == 0xE9u) {
            e9_count++;
            e9_index = i;
        }
        if (i + 3u < (size_t)XIT_SAT_PRETUNE_STEP_COUNT &&
            pretune_row_is(&sat[i], XIT_PRETUNE_REGW, 0x03C8u, 2u, head_80) &&
            pretune_row_is(&sat[i + 1u], XIT_PRETUNE_REGW, 0x03C8u, 4u,
                           head_81) &&
            pretune_row_is(&sat[i + 2u], XIT_PRETUNE_REGW, 0x03C8u, 2u,
                           head_82) &&
            pretune_row_is(&sat[i + 3u], XIT_PRETUNE_XDATA, 0xF424u, 1u,
                           head_83)) {
            head_count++;
            if (head_count == 1u) {
                head_index = i;
            }
        }
    }
    XIT_CHECK_INT(e9_count, 1u);
    XIT_CHECK_INT(e9_index, 81u);
    XIT_CHECK_INT(head_count, 1u);
    XIT_CHECK_INT(head_index, 80u);

    e9_count = 0u;
    for (i = 0u; i < (size_t)XIT_TERR_PRETUNE_STEP_COUNT; i++) {
        if (terr[i].op == XIT_PRETUNE_REGW && terr[i].addr == 0x03C8u &&
            terr[i].len == 4u && terr[i].data != NULL &&
            terr[i].data[0] == 0xE9u) {
            e9_count++;
        }
    }
    XIT_CHECK_INT(e9_count, 0u);
}

/* T-TABLE-3: the satellite postamble is the terrestrial postamble's [3..11],
 * token for token. */
TEST_CASE(sat_post_is_terr_tail)
{
    const struct xit_tune_step *sat;
    const struct xit_tune_step *terr;
    size_t sat_count = 0u;
    size_t terr_count = 0u;
    size_t i;

    sat = xit_sat_postamble(&sat_count);
    terr = xit_terr_postamble(&terr_count);
    XIT_CHECK(sat != NULL);
    XIT_CHECK(terr != NULL);
    XIT_CHECK_INT(sat_count, 9u);
    XIT_CHECK(terr_count >= 12u);
    if (sat == NULL || terr == NULL || terr_count < 12u) {
        return;
    }
    for (i = 0u; i < sat_count; i++) {
        const struct xit_tune_step *a = &sat[i];
        const struct xit_tune_step *b = &terr[i + 3u];

        XIT_CHECK_INT(a->op, b->op);
        XIT_CHECK_INT(a->addr, b->addr);
        XIT_CHECK_INT(a->len, b->len);
        if (a->data != NULL || b->data != NULL) {
            XIT_CHECK(a->data != NULL);
            XIT_CHECK(b->data != NULL);
            if (a->data != NULL && b->data != NULL) {
                XIT_CHECK_MEM(a->data, b->data, (size_t)a->len);
            }
        }
    }
}

/* [CCP-25] The warm-body contract (DESIGN-CCP25 3.3): a NULL dev, an
 * out-of-range field and an unknown delays enum are refused before a frame; a
 * valid call then emits the 35. */
TEST_CASE(satellite_retune_argument_checks)
{
    device_up();
    XIT_CHECK_INT(xit_tune_satellite_retune(NULL, 12291000000ull, 0x6020u,
                                            XIT_PRETUNE_DELAYS_ON),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(xit_tune_satellite_retune(&g_dev, 0ull, 0x6020u,
                                            XIT_PRETUNE_DELAYS_ON),
                  XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_tune_satellite_retune(
                      &g_dev, 12291000000ull, 0x6020u,
                      (enum xit_pretune_delays)7),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 0u);
    XIT_CHECK_INT(xit_tune_satellite_retune(&g_dev, 12291000000ull, 0x6020u,
                                            XIT_PRETUNE_DELAYS_ON),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), WARM_SAT_FRAMES);
    check_sat_warm_literal(0u, 403250u, 0x6020u);
    device_down();
}

TEST_MAIN_BEGIN()
    RUN(terrestrial_formula_from_vectors);
    RUN(satellite_formula_from_vectors);
    RUN(formula_range_errors);
    RUN(terrestrial_tune_frames);
    RUN(terrestrial_preamble_xdata_steps);
    RUN(terrestrial_postamble_xdata_steps);
    RUN(satellite_tune_frames);
    RUN(band_select_frames);
    RUN(lock_states);
    RUN(lock_read_and_poll_frames);
    RUN(satprobe_arm_and_three_byte_read);
    RUN(satprobe2_full_cycle_per_poll);
    RUN(sat_page_mapping);
    RUN(lock_acquire_satellite_uses_the_three_byte_page);
    RUN(satprobe_vendor_waits_are_timing_only);
    RUN(lock_status_block_frames);
    RUN(lock_acquire_climbs_and_stops_on_locked);
    RUN(lock_acquire_window_and_cap);
    RUN(lock_status_block_releases_after_a_refused_page);
    RUN(tune_rejects_out_of_range_frequency);
    RUN(tune_params_skip_preamble_terrestrial);
    RUN(tune_params_skip_preamble_satellite);
    RUN(tune_params_reject_and_range);
    RUN(warm_terrestrial_retune_frames);
    RUN(postamble_delay_cold_and_warm);
    RUN(retune_after_lock_helper);
    RUN(stream_heartbeat_frames);
    RUN(warm_retune_selection_and_history);
    RUN(terr_cold_live_records_conversation_done);
    RUN(sat_then_terr_still_runs_live_conversation);
    RUN(terr_sat_terr_return_omits_conversation);
    RUN(warm_retune_unchanged_with_conversation_done);
    RUN(history_reset_selects_live_again);
    /* [CCP-25] T-COMP, T-HIST, T-FALLBACK and T-TABLE. */
    RUN(warm_satellite_composition_frames);
    RUN(warm_satellite_target_changes);
    RUN(warm_satellite_record_shape);
    RUN(first_satellite_is_cold);
    RUN(sat_to_sat_is_warm);
    RUN(terr_to_sat_is_cold);
    RUN(sat_to_terr_follows_ccp24);
    RUN(reset_returns_to_cold);
    RUN(unknown_target_is_cold);
    RUN(failed_tune_does_not_promote);
    RUN(band_mismatch_conversation);
    RUN(unknown_cold_is_byte_identical);
    RUN(known_cold_patch_only_e9);
    RUN(warm_never_calls_delay);
    RUN(sat_tsid_table);
    RUN(one_e9_row);
    RUN(sat_post_is_terr_tail);
    RUN(satellite_retune_argument_checks);
TEST_MAIN_END()
