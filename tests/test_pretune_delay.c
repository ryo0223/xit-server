/* test_pretune_delay.c - BRIEF-CCP8: the captured pacing of the pre-tune block.
 *
 * Two halves, mirroring tests/test_startup.c and tests/test_tune_conv.c:
 *   - the generated delay table against the brief's measured expectations
 *     (lengths 184/157, the exact non-zero entries, the 67 ms / 64 ms totals);
 *   - the tune path against a recording transport: the OFF policy emits exactly
 *     the pre-CCP-8 frames and performs no delay call at all, the ON policy
 *     emits the same frames in the same order and waits at the expected
 *     table-global step indices with the expected amounts.
 *
 * The recording transport below is local to this file: tests/test_tune.c and
 * the fake backend only expose a delay TOTAL, while the brief asks for the
 * waits at the expected step indices. The transport records (step index, ms)
 * for every xit_device_delay() call, where the index is the number of OUT
 * frames already sent - with skip_preamble set, that is exactly the pre-tune
 * table index the wait precedes.
 *
 * The extractor's own gate is not run from C (the test binary has no Python):
 *   python3 tools/ccp8_extract.py --check
 * is the manual regeneration gate, the same pattern as BRIEF-CCP7. This file
 * pins the values that gate must reproduce.
 */
#include "test.h"

#include "xit/xit_checksum.h"
#include "xit/xit_config.h"
#include "xit/xit_device.h"
#include "xit/xit_frame.h"
#include "xit/xit_pretune_delay.h"
#include "xit/xit_protocol.h"
#include "xit/xit_tune.h"
#include "xit/xit_tuneconv.h"
#include "xit_fake.h"
#include "xit_generated.h"

/* Literals, from BRIEF-CCP8 section 1 and the generated pre-tune table: the
 * first check deliberately does not take the lengths from the macros. */
#define TERR_STEPS 184u
#define SAT_STEPS 157u
#define TERR_WAITS 10u
#define SAT_WAITS 8u
#define TERR_TOTAL_MS 67u
#define SAT_TOTAL_MS 64u

/* Tune-path frame counts (src/core/xit_tune.c): pre-tune + 14-command run-up +
 * terrestrial 22 preamble + 1 tune + 12 postamble (BRIEF-CCP11 added the two
 * f424 toggles); satellite 1 0x03c8 write + 17-command script + 9-step
 * postamble (BRIEF-CCP10); plus the CCP-7 conversation for the composition
 * case. */
#define TUNE_TERR_FRAMES 233u
#define TUNE_SAT_FRAMES 198u
#define TERR_CONV_FRAMES 53u
#define TUNE_TERR_CONV_FRAMES (TUNE_TERR_FRAMES + TERR_CONV_FRAMES)

/* The recording transport's capacities: the largest run below is the 286-frame
 * terrestrial tune with the conversation; 320 leaves headroom. */
#define REC_MAX_FRAMES 320u
#define REC_MAX_DELAYS 32u

/* The expected non-zero entries, in table order. */
static const size_t g_terr_at[TERR_WAITS] = {
    2u, 3u, 21u, 22u, 23u, 40u, 42u, 47u, 87u, 170u,
};
static const uint32_t g_terr_ms[TERR_WAITS] = {
    21u, 21u, 5u, 2u, 2u, 1u, 11u, 2u, 1u, 1u,
};
static const size_t g_sat_at[SAT_WAITS] = {
    2u, 3u, 21u, 22u, 23u, 40u, 42u, 47u,
};
static const uint32_t g_sat_ms[SAT_WAITS] = {
    20u, 21u, 5u, 2u, 2u, 1u, 11u, 2u,
};

/* --- the recording transport ---------------------------------------------- */

struct rec_transport {
    struct xit_cmd_transport io;
    uint8_t last_seq;
    size_t out_count;
    uint8_t frames[REC_MAX_FRAMES][XIT_FRAME_MAX];
    size_t frame_len[REC_MAX_FRAMES];
    uint32_t delay_ms[REC_MAX_DELAYS];
    size_t delay_at[REC_MAX_DELAYS];
    size_t delay_count;
};

static struct rec_transport g_rec;

/* The first run's frames, kept for the byte-identity comparisons. */
static uint8_t g_ref[REC_MAX_FRAMES][XIT_FRAME_MAX];
static size_t g_ref_len[REC_MAX_FRAMES];
static size_t g_ref_count;

static int rec_open(void *ctx)
{
    (void)ctx;
    return XIT_OK;
}

static void rec_close(void *ctx)
{
    (void)ctx;
}

static int rec_out(void *ctx, uint8_t ep, const void *data, size_t len,
                   uint32_t timeout_ms)
{
    struct rec_transport *t = (struct rec_transport *)ctx;

    (void)timeout_ms;
    if (t == NULL || data == NULL || ep != XIT_EP_CMD_OUT ||
        len < (size_t)XIT_FRAME_MIN || len > (size_t)XIT_FRAME_MAX ||
        t->out_count >= REC_MAX_FRAMES) {
        return XIT_ERR_ARG;
    }
    (void)memcpy(&t->frames[t->out_count][0], data, len);
    t->frame_len[t->out_count] = len;
    t->last_seq = ((const uint8_t *)data)[XIT_OUT_OFF_SEQ];
    t->out_count++;
    return XIT_OK;
}

static int rec_in(void *ctx, uint8_t ep, void *data, size_t cap, size_t *actual,
                  uint32_t timeout_ms)
{
    struct rec_transport *t = (struct rec_transport *)ctx;
    uint8_t *in = (uint8_t *)data;
    uint16_t cs;

    (void)timeout_ms;
    if (t == NULL || in == NULL || actual == NULL || ep != XIT_EP_CMD_IN ||
        t->out_count == 0u || cap < (size_t)XIT_FRAME_MIN) {
        return XIT_ERR_ARG;
    }
    /* Every response is status 0 with no payload; the sequence byte echoes the
     * request, as the fake backend's automatic responder does. */
    in[0] = (uint8_t)(XIT_FRAME_MIN - 1u);
    in[1] = t->last_seq;
    in[2] = 0x00u;
    cs = xit_checksum(in, (size_t)XIT_FRAME_MIN);
    in[XIT_FRAME_MIN - 2u] = (uint8_t)(cs >> 8);
    in[XIT_FRAME_MIN - 1u] = (uint8_t)(cs & 0xFFu);
    *actual = (size_t)XIT_FRAME_MIN;
    return XIT_OK;
}

static void rec_delay(void *ctx, uint32_t ms)
{
    struct rec_transport *t = (struct rec_transport *)ctx;

    if (t == NULL) {
        return;
    }
    if (t->delay_count < REC_MAX_DELAYS) {
        t->delay_ms[t->delay_count] = ms;
        t->delay_at[t->delay_count] = t->out_count;
    }
    t->delay_count++;
}

static void rec_reset(void)
{
    (void)memset(&g_rec, 0, sizeof(g_rec));
    g_rec.io.ctx = &g_rec;
    g_rec.io.open = rec_open;
    g_rec.io.close = rec_close;
    g_rec.io.bulk_out = rec_out;
    g_rec.io.bulk_in = rec_in;
    g_rec.io.delay_ms = rec_delay;
}

static void rec_device_up(struct xit_device *dev)
{
    rec_reset();
    XIT_CHECK_INT(xit_device_init(dev, &g_rec.io, NULL), XIT_OK);
}

static void make_params(struct xit_tune_params *params, enum xit_band band)
{
    params->freq_hz = (band == XIT_BAND_ISDBS) ? 11996000000ull : 473142000ull;
    params->skip_preamble = 1u; /* the session-open replay did the band select */
}

/* Runs the tune through the runner's own resolution: OFF takes the existing
 * entry point, ON the CCP-8 one. */
static int run_tune(struct xit_device *dev, enum xit_band band,
                    enum xit_tune_conv conv, enum xit_pretune_delays delays)
{
    struct xit_tune_params params;

    make_params(&params, band);
    if (delays == XIT_PRETUNE_DELAYS_OFF) {
        return xit_tune_params_conv(dev, band, &params, conv);
    }
    return xit_tune_params_conv_delays(dev, band, &params, conv, delays);
}

static void save_reference(void)
{
    size_t i;

    g_ref_count = g_rec.out_count;
    XIT_CHECK(g_ref_count <= REC_MAX_FRAMES);
    for (i = 0u; i < g_ref_count; i++) {
        g_ref_len[i] = g_rec.frame_len[i];
        (void)memcpy(&g_ref[i][0], &g_rec.frames[i][0], g_ref_len[i]);
    }
}

static void expect_same_frames(void)
{
    size_t i;

    XIT_CHECK_INT(g_rec.out_count, g_ref_count);
    for (i = 0u; i < g_ref_count && i < g_rec.out_count; i++) {
        XIT_CHECK_INT(g_rec.frame_len[i], g_ref_len[i]);
        XIT_CHECK_MEM(&g_rec.frames[i][0], &g_ref[i][0], g_ref_len[i]);
    }
}

static uint32_t delay_total(void)
{
    uint32_t total = 0u;
    size_t i;

    for (i = 0u; i < g_rec.delay_count && i < REC_MAX_DELAYS; i++) {
        total += g_rec.delay_ms[i];
    }
    return total;
}

static void expect_delays(const size_t *at, const uint32_t *ms, size_t count)
{
    size_t i;

    XIT_CHECK_INT(g_rec.delay_count, count);
    for (i = 0u; i < count && i < g_rec.delay_count && i < REC_MAX_DELAYS; i++) {
        XIT_CHECK_INT(g_rec.delay_at[i], at[i]);
        XIT_CHECK_INT(g_rec.delay_ms[i], ms[i]);
    }
}

/* --- the generated table -------------------------------------------------- */

TEST_CASE(pretune_delay_table_terrestrial)
{
    const uint16_t *profile;
    size_t count = 0u;
    uint16_t want[TERR_STEPS] = {0u};
    uint32_t total = 0u;
    size_t waits = 0u;
    size_t i;

    profile = xit_pretune_delay_table(XIT_BAND_ISDBT, &count);
    XIT_CHECK(profile != NULL);
    XIT_CHECK_INT(count, TERR_STEPS);
    XIT_CHECK_INT(count, XIT_TERR_PRETUNE_STEP_COUNT);
    if (profile == NULL || count != TERR_STEPS) {
        return;
    }

    want[2] = 21u;
    want[3] = 21u;
    want[21] = 5u;
    want[22] = 2u;
    want[23] = 2u;
    want[40] = 1u;
    want[42] = 11u;
    want[47] = 2u;
    want[87] = 1u;
    want[170] = 1u;
    /* Every other entry is zero: the whole profile, value by value. */
    XIT_CHECK_MEM(profile, want, sizeof(want));

    for (i = 0u; i < count; i++) {
        total += (uint32_t)profile[i];
        if (profile[i] != 0u) {
            waits++;
        }
    }
    XIT_CHECK_INT(total, TERR_TOTAL_MS);
    XIT_CHECK_INT(waits, TERR_WAITS);
}

TEST_CASE(pretune_delay_table_satellite)
{
    const uint16_t *profile;
    size_t count = 0u;
    uint16_t want[SAT_STEPS] = {0u};
    uint32_t total = 0u;
    size_t waits = 0u;
    size_t i;

    profile = xit_pretune_delay_table(XIT_BAND_ISDBS, &count);
    XIT_CHECK(profile != NULL);
    XIT_CHECK_INT(count, SAT_STEPS);
    XIT_CHECK_INT(count, XIT_SAT_PRETUNE_STEP_COUNT);
    if (profile == NULL || count != SAT_STEPS) {
        return;
    }

    want[2] = 20u;
    want[3] = 21u;
    want[21] = 5u;
    want[22] = 2u;
    want[23] = 2u;
    want[40] = 1u;
    want[42] = 11u;
    want[47] = 2u;
    /* Step 80 is zero in both bands: the CCP-7 conversation sits there, it is
     * not a pre-tune wait. */
    want[80] = 0u;
    XIT_CHECK_MEM(profile, want, sizeof(want));

    for (i = 0u; i < count; i++) {
        total += (uint32_t)profile[i];
        if (profile[i] != 0u) {
            waits++;
        }
    }
    XIT_CHECK_INT(total, SAT_TOTAL_MS);
    XIT_CHECK_INT(waits, SAT_WAITS);
}

TEST_CASE(pretune_delay_table_rejects_unknown_band)
{
    size_t count = 7u;

    XIT_CHECK(xit_pretune_delay_table((enum xit_band)99, &count) == NULL);
    XIT_CHECK_INT(count, 0u);
    /* The count pointer is optional. */
    XIT_CHECK(xit_pretune_delay_table(XIT_BAND_ISDBT, NULL) != NULL);
    XIT_CHECK(xit_pretune_delay_table(XIT_BAND_ISDBS, NULL) != NULL);
}

/* --- the OFF policy ------------------------------------------------------- */

/* Without the flag the tune is the pre-CCP-8 stream: the same frames as the
 * existing entry point, and not one delay call. */
TEST_CASE(pretune_delays_off_keeps_the_pre_ccp8_stream)
{
    struct xit_device dev;
    struct xit_tune_params params;

    rec_device_up(&dev);
    XIT_CHECK_INT(run_tune(&dev, XIT_BAND_ISDBT, XIT_TUNE_CONV_OFF,
                           XIT_PRETUNE_DELAYS_OFF), XIT_OK);
    XIT_CHECK_INT(g_rec.out_count, TUNE_TERR_FRAMES);
    XIT_CHECK_INT(g_rec.delay_count, 0u);
    save_reference();
    xit_device_fini(&dev);

    /* The new entry point with the policy OFF must be the existing one. */
    rec_device_up(&dev);
    make_params(&params, XIT_BAND_ISDBT);
    XIT_CHECK_INT(xit_tune_params_conv_delays(&dev, XIT_BAND_ISDBT, &params,
                                              XIT_TUNE_CONV_OFF,
                                              XIT_PRETUNE_DELAYS_OFF),
                  XIT_OK);
    XIT_CHECK_INT(g_rec.out_count, TUNE_TERR_FRAMES);
    XIT_CHECK_INT(g_rec.delay_count, 0u);
    expect_same_frames();
    xit_device_fini(&dev);
}

/* --- the ON policy -------------------------------------------------------- */

/* The same frames, in the same order, byte for byte, and the captured waits at
 * the expected table-global step indices. */
TEST_CASE(pretune_delays_on_sends_the_same_frames_and_waits)
{
    struct xit_device dev;

    rec_device_up(&dev);
    XIT_CHECK_INT(run_tune(&dev, XIT_BAND_ISDBT, XIT_TUNE_CONV_OFF,
                           XIT_PRETUNE_DELAYS_OFF), XIT_OK);
    XIT_CHECK_INT(g_rec.out_count, TUNE_TERR_FRAMES);
    save_reference();
    xit_device_fini(&dev);

    rec_device_up(&dev);
    XIT_CHECK_INT(run_tune(&dev, XIT_BAND_ISDBT, XIT_TUNE_CONV_OFF,
                           XIT_PRETUNE_DELAYS_ON), XIT_OK);
    XIT_CHECK_INT(g_rec.out_count, TUNE_TERR_FRAMES);
    expect_same_frames();
    expect_delays(g_terr_at, g_terr_ms, TERR_WAITS);
    XIT_CHECK_INT(delay_total(), TERR_TOTAL_MS);
    xit_device_fini(&dev);
}

TEST_CASE(pretune_delays_on_satellite_waits)
{
    struct xit_device dev;

    /* [FIX8] This case measures the generated pre-tune pacing, not the
     * satellite script's vendor wait placement. The product default is now the
     * vendor placement (two more waits); switch it off here so the profile's
     * own 8 waits / 64 ms are the only delays observed. */
    rec_device_up(&dev);
    XIT_CHECK_INT(xit_tune_set_sat_vendor_waits(&dev, 0), XIT_OK);
    XIT_CHECK_INT(run_tune(&dev, XIT_BAND_ISDBS, XIT_TUNE_CONV_OFF,
                           XIT_PRETUNE_DELAYS_OFF), XIT_OK);
    XIT_CHECK_INT(g_rec.out_count, TUNE_SAT_FRAMES);
    XIT_CHECK_INT(g_rec.delay_count, 0u);
    save_reference();
    xit_device_fini(&dev);

    rec_device_up(&dev);
    XIT_CHECK_INT(xit_tune_set_sat_vendor_waits(&dev, 0), XIT_OK);
    XIT_CHECK_INT(run_tune(&dev, XIT_BAND_ISDBS, XIT_TUNE_CONV_OFF,
                           XIT_PRETUNE_DELAYS_ON), XIT_OK);
    XIT_CHECK_INT(g_rec.out_count, TUNE_SAT_FRAMES);
    expect_same_frames();
    expect_delays(g_sat_at, g_sat_ms, SAT_WAITS);
    XIT_CHECK_INT(delay_total(), SAT_TOTAL_MS);
    xit_device_fini(&dev);
}

/* Composition with the CCP-7 conversation: the frames are the conversation
 * run's frames, byte for byte, and the profile still waits 10 times / 67 ms.
 * Step 80's delay is zero, so the inserted segment adds no wait of its own. */
TEST_CASE(pretune_delays_compose_with_the_conversation)
{
    struct xit_device dev;

    rec_device_up(&dev);
    XIT_CHECK_INT(run_tune(&dev, XIT_BAND_ISDBT, XIT_TUNE_CONV_TERR,
                           XIT_PRETUNE_DELAYS_OFF), XIT_OK);
    XIT_CHECK_INT(g_rec.out_count, TUNE_TERR_CONV_FRAMES);
    XIT_CHECK_INT(g_rec.delay_count, 0u);
    save_reference();
    xit_device_fini(&dev);

    rec_device_up(&dev);
    XIT_CHECK_INT(run_tune(&dev, XIT_BAND_ISDBT, XIT_TUNE_CONV_TERR,
                           XIT_PRETUNE_DELAYS_ON), XIT_OK);
    XIT_CHECK_INT(g_rec.out_count, TUNE_TERR_CONV_FRAMES);
    expect_same_frames();
    XIT_CHECK_INT(g_rec.delay_count, TERR_WAITS);
    XIT_CHECK_INT(delay_total(), TERR_TOTAL_MS);
    xit_device_fini(&dev);
}

/* The fake backend's own observation, as the brief asks for it: its delay hook
 * records only a total, so the OFF run must record 0 ms and the ON run exactly
 * the profile's total, with the same number of OUT frames in both cases. (The
 * per-step indices are the local transport's job, above.) */
TEST_CASE(pretune_delays_fake_backend_total)
{
    static struct xit_fake fake;
    struct xit_device dev;
    struct xit_tune_params params;

    make_params(&params, XIT_BAND_ISDBT);

    xit_fake_init(&fake);
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);
    XIT_CHECK_INT(xit_tune_params_conv(&dev, XIT_BAND_ISDBT, &params,
                                       XIT_TUNE_CONV_OFF),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&fake), TUNE_TERR_FRAMES);
    XIT_CHECK_INT(xit_fake_delay_total(&fake), 0u);
    xit_device_fini(&dev);

    xit_fake_init(&fake);
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);
    XIT_CHECK_INT(xit_tune_params_conv_delays(&dev, XIT_BAND_ISDBT, &params,
                                              XIT_TUNE_CONV_OFF,
                                              XIT_PRETUNE_DELAYS_ON),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&fake), TUNE_TERR_FRAMES);
    XIT_CHECK_INT(xit_fake_delay_total(&fake), TERR_TOTAL_MS);
    xit_device_fini(&dev);
}

/* --- refusals ------------------------------------------------------------- */

TEST_CASE(pretune_delays_invalid_arguments)
{
    struct xit_device dev;
    struct xit_tune_params params;

    rec_device_up(&dev);
    make_params(&params, XIT_BAND_ISDBT);

    XIT_CHECK_INT(xit_tune_params_conv_delays(NULL, XIT_BAND_ISDBT, &params,
                                              XIT_TUNE_CONV_OFF,
                                              XIT_PRETUNE_DELAYS_ON),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(xit_tune_params_conv_delays(&dev, XIT_BAND_ISDBT, NULL,
                                              XIT_TUNE_CONV_OFF,
                                              XIT_PRETUNE_DELAYS_ON),
                  XIT_ERR_ARG);
    /* A policy outside the enum is refused, not coerced to OFF or ON. */
    XIT_CHECK_INT(xit_tune_params_conv_delays(
                      &dev, XIT_BAND_ISDBT, &params, XIT_TUNE_CONV_OFF,
                      (enum xit_pretune_delays)99),
                  XIT_ERR_ARG);
    /* The conversation's band matching is unchanged by the pacing policy. */
    XIT_CHECK_INT(xit_tune_params_conv_delays(&dev, XIT_BAND_ISDBS, &params,
                                              XIT_TUNE_CONV_TERR,
                                              XIT_PRETUNE_DELAYS_ON),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(xit_tune_params_conv_delays(&dev, XIT_BAND_ISDBT, &params,
                                              XIT_TUNE_CONV_BS,
                                              XIT_PRETUNE_DELAYS_ON),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(xit_tune_params_conv_delays(
                      &dev, XIT_BAND_ISDBT, &params, (enum xit_tune_conv)99,
                      XIT_PRETUNE_DELAYS_ON),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(g_rec.out_count, 0u);
    XIT_CHECK_INT(g_rec.delay_count, 0u);
    xit_device_fini(&dev);
}

TEST_MAIN_BEGIN()
    RUN(pretune_delay_table_terrestrial);
    RUN(pretune_delay_table_satellite);
    RUN(pretune_delay_table_rejects_unknown_band);
    RUN(pretune_delays_off_keeps_the_pre_ccp8_stream);
    RUN(pretune_delays_on_sends_the_same_frames_and_waits);
    RUN(pretune_delays_on_satellite_waits);
    RUN(pretune_delays_compose_with_the_conversation);
    RUN(pretune_delays_fake_backend_total);
    RUN(pretune_delays_invalid_arguments);
TEST_MAIN_END()
