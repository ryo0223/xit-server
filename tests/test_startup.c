/* test_startup.c - BRIEF-CCP4: the 167-event session-open replay.
 *
 * Two halves, mirroring tests/test_tables.c and tests/test_replay.c:
 *   - table shape against the artifact (composition counts, anchors, and the exact
 *     bytes of the two 0x4900 card-data deliveries), from
 *     artifacts/ccp4-startup-app.txt;
 *   - replay against a transport: running sequence bytes, artifact order, the exact
 *     (cmd, args) byte stream, delay handling, and abort on the first non-zero
 *     response status.
 *
 * BRIEF-CCP6 adds the response-log half: with policy.log_responses set and a sink
 * installed through xit_replay_set_response_log(), every completed step reports
 * its response payload, in step order, and a run with the flag clear emits
 * nothing while sending exactly the same frames.
 *
 * BRIEF-CCP6 E1 adds the full-delay half: the same 167 steps with the capture's
 * true, uncapped delays, selected by policy.startup_full_delays. It must send
 * byte-identical frames to the capped table while sleeping the true profile
 * (6,898 ms against the capped 1,457 ms; the D1 -> D2 window 1,781 ms against
 * 1,099 ms).
 *
 * BRIEF-CCP6 E1b adds the substitution half: with policy.e1b_apdu set, exactly one
 * OUT frame changes - the first cmd 0x34 step, whose five data bytes become the
 * published Initial Setting Conditions APDU 90 30 00 00 00 while the 0x05 length
 * prefix and the argument length stay - and the table itself is never written
 * back. With the flag clear the frame stream is today's, byte for byte, and the
 * probe log still reports all 167 steps so the measurement region stays diffable
 * against the CCP-6 probe baseline.
 *
 * BRIEF-CCP6 E3a adds the T=1 half: with policy.e3_apdu_t1 set, exactly one OUT
 * frame changes - the first 9-byte cmd 0x34 step, whose nine data bytes become the
 * standards T=1 I-block 00 00 05 90 30 00 00 00 a5 while the 0x09 length prefix
 * and the argument length stay - so the frame is still 10 argument bytes. The
 * 5-byte slot that E1b substitutes is NOT touched by this flag, the later 9-byte
 * write-in is untouched, the table is never written back, and the flag-clear
 * frame stream is today's byte for byte. The two policy bytes are independent:
 * one case sets both and shows two separately substituted steps.
 *
 * BRIEF-CCP6 E2X adds the D1-transplant half: with policy.e2x_d1_bs set, exactly
 * one OUT frame changes - the FIRST cmd 0x4900 card-data delivery ("D1", startup
 * step 104), whose 16 session data bytes become the bs capture's D1 - while the
 * framing/header 12 02 00 00 49 00 b0 10, the 24-byte argument length and the
 * second delivery ("D2", step 163) stay as captured. The flag is inert for
 * everything outside xit_replay_startup(): one case runs the tune path on the
 * same device afterwards and shows no delivery is substituted there, and one
 * case sets all three policy bytes and shows three separately substituted steps.
 *
 * The expected bytes below are transcribed from the artifact on purpose: this is
 * the C-side check that the generated table still carries them. The generator
 * (tools/gen_tables.py) asserts the full artifact; the independent byte audit of
 * the emitted table is the report's other half.
 *
 * Note on indices: BRIEF-CCP4 section 3.7 calls the two 0x4900 deliveries "steps
 * 103 and 162". The artifact's own 0-based indices are 104 and 163, which is what
 * CCP4-ANALYSIS sections 2.4/2.9 and the table use; the brief's numbering is one
 * short there, so the assertions below use 104 and 163.
 */
#include "test.h"

#include "xit/xit_checksum.h"
#include "xit/xit_config.h"
#include "xit/xit_device.h"
#include "xit/xit_frame.h"
#include "xit/xit_protocol.h"
#include "xit/xit_replay.h"
#include "xit/xit_tune.h" /* BRIEF-CCP6 E2X: the tune-path non-substitution case */
#include "xit_generated.h" /* struct xit_startup_step, XIT_STARTUP_STEP_COUNT */
#include "xit_fake.h"

/* Literal, from the artifact line count (167 events): deliberately not used from
 * the generated macro in the first check, so a wrong macro cannot hide a wrong
 * table. */
#define STARTUP_STEPS 167u
#define STARTUP_MAX_DELAY 250u

/* The fake transport is large (about 70 KiB): static, never on the stack. */
static struct xit_fake g_fake;
static struct xit_device g_dev;

static void device_up(void)
{
    xit_fake_init(&g_fake);
    XIT_CHECK_INT(xit_device_init(&g_dev, xit_fake_transport(&g_fake), NULL),
                  XIT_OK);
}

static void device_down(void)
{
    xit_device_fini(&g_dev);
}

/* Asserts that table step `index` carries exactly the bytes of the hex string. */
static void expect_args(size_t index, const struct xit_startup_step *steps,
                        const char *hex)
{
    uint8_t want[XIT_FRAME_MAX];
    size_t n = xit_test_parse_hex(hex, want, sizeof(want));

    XIT_CHECK(n != (size_t)-1);
    if (n == (size_t)-1) {
        return;
    }
    XIT_CHECK_INT(steps[index].args_len, n);
    XIT_CHECK(steps[index].args != NULL);
    if (steps[index].args != NULL) {
        XIT_CHECK_MEM(steps[index].args, want, n);
    }
}

TEST_CASE(startup_table_shape)
{
    const struct xit_startup_step *steps;
    size_t count = 0u;
    size_t i;
    size_t read_mem = 0u;
    size_t write_mem = 0u;
    size_t read_sp1 = 0u;
    size_t card_read = 0u;
    size_t card_write = 0u;
    size_t ctrl35 = 0u;
    size_t ctrl37 = 0u;

    steps = xit_startup_steps(&count);
    XIT_CHECK(steps != NULL);
    XIT_CHECK_INT(count, STARTUP_STEPS);
    XIT_CHECK_INT(XIT_STARTUP_STEP_COUNT, STARTUP_STEPS);

    for (i = 0u; i < count; i++) {
        /* Every captured event carries args, so no pointer is ever NULL. */
        XIT_CHECK(steps[i].args != NULL);
        XIT_CHECK(steps[i].args_len != 0u);
        XIT_CHECK(steps[i].args_len <= XIT_ARGS_MAX);
        XIT_CHECK(steps[i].delay_ms <= STARTUP_MAX_DELAY);
        switch (steps[i].cmd) {
        case XIT_CMD_READ_MEM:
            read_mem++;
            break;
        case XIT_CMD_WRITE_MEM:
            write_mem++;
            break;
        case XIT_CMD_READ_SP1:
            read_sp1++;
            break;
        case XIT_CMD_CARD_READ:
            card_read++;
            break;
        case XIT_CMD_CARD_WRITE:
            card_write++;
            break;
        case XIT_CMD_CTRL35:
            ctrl35++;
            break;
        case XIT_CMD_CTRL37:
            ctrl37++;
            break;
        default:
            break;
        }
    }

    /* BRIEF-CCP4 section 2 composition: 66 + 39 + 48 + 7 + 3 + 2 + 2 = 167. */
    XIT_CHECK_INT(read_mem, 66);
    XIT_CHECK_INT(write_mem, 39);
    XIT_CHECK_INT(read_sp1, 48);
    XIT_CHECK_INT(card_read, 7);
    XIT_CHECK_INT(card_write, 3);
    XIT_CHECK_INT(ctrl35, 2);
    XIT_CHECK_INT(ctrl37, 2);
    XIT_CHECK_INT(read_mem + write_mem + read_sp1 + card_read + card_write +
                      ctrl35 + ctrl37,
                  STARTUP_STEPS);

    /* Event 0: the READ_MEM 0x496d card-status poll. */
    XIT_CHECK_INT(steps[0].cmd, XIT_CMD_READ_MEM);
    expect_args(0u, steps, "01020000496d");

    /* Events 115..121: the band-select writes. Band select lives inside the
     * phase, not next to the tune (CCP4-ANALYSIS 2.6). */
    XIT_CHECK_INT(steps[115].cmd, XIT_CMD_WRITE_MEM);
    expect_args(115u, steps, "01020000d8c501");
    XIT_CHECK_INT(steps[116].cmd, XIT_CMD_WRITE_MEM);
    expect_args(116u, steps, "01020000d8c401");
    XIT_CHECK_INT(steps[117].cmd, XIT_CMD_WRITE_MEM);
    expect_args(117u, steps, "01020000d8c300");
    XIT_CHECK_INT(steps[118].cmd, XIT_CMD_WRITE_MEM);
    expect_args(118u, steps, "01020000d8b001");
    XIT_CHECK_INT(steps[119].cmd, XIT_CMD_WRITE_MEM);
    expect_args(119u, steps, "01020000d8b101");
    XIT_CHECK_INT(steps[120].cmd, XIT_CMD_WRITE_MEM);
    expect_args(120u, steps, "01020000d8af00");
    XIT_CHECK_INT(steps[121].cmd, XIT_CMD_WRITE_MEM);
    expect_args(121u, steps, "01020000d8af01");

    /* Event 166: the final WRITE_MEM 0xdab0 <- 00. */
    XIT_CHECK_INT(steps[166].cmd, XIT_CMD_WRITE_MEM);
    expect_args(166u, steps, "01020000dab000");

    /* Events 104 and 163: the two 0x4900 card-data deliveries. `args` is the whole
     * captured argument block: [n=0x12][space=0x02][addr32=0x00004900][b0 10 +
     * 16 more payload bytes], i.e. 24 args bytes carrying an 18-byte payload. */
    XIT_CHECK_INT(steps[104].cmd, XIT_CMD_WRITE_MEM);
    XIT_CHECK_INT(steps[104].args_len, 24u);
    expect_args(104u, steps,
                "120200004900b010b08761a35e4026ebaad4856a8bb1cfa8");
    XIT_CHECK_INT(steps[163].cmd, XIT_CMD_WRITE_MEM);
    XIT_CHECK_INT(steps[163].args_len, 24u);
    expect_args(163u, steps,
                "120200004900b0105d8f61a3b34826eb47dc856a66b9cfa8");
}

TEST_CASE(startup_replay_running_sequence_artifact_order)
{
    const struct xit_startup_step *steps;
    size_t count = 0u;
    size_t frames;
    size_t i;

    device_up();
    steps = xit_startup_steps(&count);
    XIT_CHECK_INT(count, STARTUP_STEPS);

    /* policy == NULL: no delays, always running sequence, always stop on error. */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, NULL), XIT_OK);

    frames = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(frames, STARTUP_STEPS);
    XIT_CHECK_INT(g_dev.retries, 0);
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake), 0);

    for (i = 0u; i < frames && i < count; i++) {
        const uint8_t *frame;
        size_t len = 0u;

        frame = xit_fake_out_frame(&g_fake, i, &len);
        XIT_CHECK(frame != NULL);
        if (frame == NULL) {
            continue;
        }
        XIT_CHECK(xit_frame_length_ok(frame, len));
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
        XIT_CHECK_INT(frame[XIT_OUT_OFF_RESERVED], XIT_OUT_RESERVED);
        XIT_CHECK_INT(frame[XIT_OUT_OFF_CMD], steps[i].cmd);
        /* Running sequence, one byte per step, starting at the device's initial
         * sequence (0x00): the artifact carries no sequence byte at all. */
        XIT_CHECK_INT(frame[XIT_OUT_OFF_SEQ], (uint8_t)(i & 0xFFu));
        /* 4 header + args + 2 checksum. */
        XIT_CHECK_INT(len, 6u + (size_t)steps[i].args_len);
        XIT_CHECK_MEM(&frame[XIT_OUT_OFF_ARGS], steps[i].args,
                      (size_t)steps[i].args_len);
    }
    device_down();
}

TEST_CASE(startup_replay_honours_delays)
{
    struct xit_replay_policy policy;
    const struct xit_startup_step *steps;
    size_t count = 0u;
    size_t i;
    uint32_t want = 0u;

    device_up();
    steps = xit_startup_steps(&count);
    XIT_CHECK_INT(count, STARTUP_STEPS);

    /* exact_seq and stop_on_error are ignored by the session-open replay: it
     * always runs on the running sequence and always stops at the first error.
     * Setting them here proves they cannot re-enable exact replay. */
    policy.exact_seq = 1;
    policy.stop_on_error = 0;
    policy.use_delays = 1;
    policy.log_responses = 0; /* no sink installed here: nothing is reported */
    policy.startup_full_delays = 0; /* BRIEF-CCP6 E1: the capped profile */
    policy.e1b_apdu = 0; /* BRIEF-CCP6 E1b: the captured payload */
    policy.e3_apdu_t1 = 0; /* BRIEF-CCP6 E3a: the captured 9-byte block */
    policy.e2x_d1_bs = 0; /* BRIEF-CCP6 E2X: the captured D1 payload */
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), STARTUP_STEPS);

    for (i = 0u; i < count; i++) {
        want += (uint32_t)steps[i].delay_ms;
    }
    /* The fake sums only the non-zero delays; zeros add nothing, so the totals
     * must be equal exactly, not merely non-zero. */
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake), want);
    XIT_CHECK(want > 0u);
    device_down();
}

/* --- BRIEF-CCP6 E1: the full-delay (true-pacing) profile ------------------- */

/* Literal, from the artifact's line count (167 events), like STARTUP_STEPS. */
#define FULLDELAY_STEPS 167u
/* The three steps the CCP-4 artifact holds at the 250 ms cap, and their true
 * values from artifacts/ccp6-startup-fulldelay.txt. */
#define FULLDELAY_STEP_A 1u
#define FULLDELAY_STEP_B 157u
#define FULLDELAY_STEP_C 160u
#define FULLDELAY_MS_A 5009u
#define FULLDELAY_MS_B 551u
#define FULLDELAY_MS_C 631u
/* The D1 -> D2 delivery window (the deliveries are steps 104 and 163) and the two
 * totals: 1,781 ms of true pacing against the capped table's 1,099 ms in that
 * window, 6,898 ms against 1,457 ms over the whole phase. */
#define FULLDELAY_WINDOW_FIRST 105u
#define FULLDELAY_WINDOW_LAST 163u
#define FULLDELAY_WINDOW_MS 1781u
#define CAPPED_WINDOW_MS 1099u
#define FULLDELAY_TOTAL_MS 6898u
#define CAPPED_TOTAL_MS 1457u

/* The expected profile, one value per step in artifact order, transcribed from
 * artifacts/ccp6-startup-fulldelay.txt (verified true-delay extraction,
 * BRIEF-CCP6-E1 amendment). tests may embed the expected list; the generator
 * asserts the same numbers against the artifact, so a wrong table fails both
 * ways. Line comments are the 0-based step indices the row covers. */
static const uint16_t g_fulldelay_ms[FULLDELAY_STEPS] = {
    0u, 5009u, 1u, 0u, 1u, 0u, 1u, 0u,           /* 0 .. 7     */
    1u, 0u, 1u, 0u, 1u, 0u, 1u, 0u,               /* 8 .. 15    */
    1u, 0u, 1u, 0u, 1u, 0u, 1u, 0u,               /* 16 .. 23   */
    1u, 0u, 1u, 0u, 1u, 0u, 1u, 0u,               /* 24 .. 31   */
    1u, 0u, 1u, 0u, 1u, 0u, 1u, 0u,               /* 32 .. 39   */
    1u, 0u, 1u, 0u, 1u, 0u, 1u, 0u,               /* 40 .. 47   */
    1u, 0u, 1u, 0u, 1u, 0u, 1u, 0u,               /* 48 .. 55   */
    1u, 0u, 1u, 0u, 1u, 0u, 1u, 0u,               /* 56 .. 63   */
    1u, 0u, 1u, 0u, 1u, 0u, 1u, 0u,               /* 64 .. 71   */
    1u, 0u, 1u, 0u, 1u, 0u, 1u, 0u,               /* 72 .. 79   */
    1u, 0u, 1u, 0u, 1u, 0u, 1u, 0u,               /* 80 .. 87   */
    1u, 0u, 1u, 0u, 1u, 0u, 1u, 0u,               /* 88 .. 95   */
    1u, 0u, 0u, 0u, 0u, 0u, 54u, 0u,              /* 96 .. 103  */
    0u, 6u, 0u, 0u, 43u, 0u, 0u, 0u,              /* 104 .. 111 */
    0u, 0u, 0u, 0u, 0u, 0u, 33u, 0u,              /* 112 .. 119 */
    0u, 15u, 29u, 21u, 23u, 21u, 34u, 32u,        /* 120 .. 127 */
    0u, 0u, 1u, 0u, 0u, 0u, 29u, 0u,              /* 128 .. 135 */
    0u, 1u, 0u, 0u, 30u, 0u, 0u, 31u,             /* 136 .. 143 */
    31u, 0u, 0u, 2u, 1u, 0u, 0u, 43u,             /* 144 .. 151 */
    0u, 0u, 31u, 0u, 0u, 551u, 0u, 0u,            /* 152 .. 159 */
    631u, 0u, 0u, 142u, 6u, 0u, 0u,               /* 160 .. 166 */
};

/* The full-delay table is the capped one, repaced: same 167 steps, same (cmd,
 * args) bytes, and delays that are the capped table's on all 164 steps the CCP-4
 * artifact did not cap. The three that were capped now carry their true values,
 * the D1 -> D2 window sums 1,781 ms, and the profile sums 6,898 ms. */
TEST_CASE(startup_fulldelay_table_shape)
{
    const struct xit_startup_step *capped;
    const struct xit_startup_step *full;
    size_t capped_count = 0u;
    size_t full_count = 0u;
    size_t agreeing = 0u;
    size_t differing = 0u;
    size_t i;
    uint32_t full_sum = 0u;
    uint32_t capped_sum = 0u;
    uint32_t full_window = 0u;
    uint32_t capped_window = 0u;

    capped = xit_startup_steps(&capped_count);
    full = xit_startup_fulldelay_steps(&full_count);
    XIT_CHECK(capped != NULL);
    XIT_CHECK(full != NULL);
    XIT_CHECK_INT(capped_count, FULLDELAY_STEPS);
    XIT_CHECK_INT(full_count, FULLDELAY_STEPS);
    XIT_CHECK_INT(XIT_STARTUP_FULLDELAY_STEP_COUNT, FULLDELAY_STEPS);
    XIT_CHECK(full != capped); /* two tables, not one aliased name */

    for (i = 0u; i < full_count && i < capped_count; i++) {
        /* Step identity: the command byte, the arg length and the arg bytes. The
         * two tables even share the arg arrays, so this also proves that no
         * payload byte was duplicated or re-derived for the experiment. */
        XIT_CHECK_INT(full[i].cmd, capped[i].cmd);
        XIT_CHECK_INT(full[i].args_len, capped[i].args_len);
        XIT_CHECK(full[i].args != NULL);
        XIT_CHECK(capped[i].args != NULL);
        if (full[i].args != NULL && capped[i].args != NULL) {
            XIT_CHECK_MEM(full[i].args, capped[i].args,
                          (size_t)full[i].args_len);
        }

        /* The transcribed profile, value by value. */
        XIT_CHECK_INT(full[i].delay_ms, g_fulldelay_ms[i]);
        full_sum += (uint32_t)full[i].delay_ms;
        capped_sum += (uint32_t)capped[i].delay_ms;
        if (i >= FULLDELAY_WINDOW_FIRST && i <= FULLDELAY_WINDOW_LAST) {
            full_window += (uint32_t)full[i].delay_ms;
            capped_window += (uint32_t)capped[i].delay_ms;
        }
        if (full[i].delay_ms == capped[i].delay_ms) {
            agreeing++;
        } else {
            differing++;
            /* A difference is only legal where the capped table sits at the cap
             * and the true value is above it. */
            XIT_CHECK_INT(capped[i].delay_ms, STARTUP_MAX_DELAY);
            XIT_CHECK(full[i].delay_ms > STARTUP_MAX_DELAY);
        }
    }
    XIT_CHECK_INT(agreeing, 164);
    XIT_CHECK_INT(differing, 3);

    /* The three previously-capped steps, named and valued. */
    XIT_CHECK_INT(capped[FULLDELAY_STEP_A].delay_ms, STARTUP_MAX_DELAY);
    XIT_CHECK_INT(full[FULLDELAY_STEP_A].delay_ms, FULLDELAY_MS_A);
    XIT_CHECK_INT(capped[FULLDELAY_STEP_B].delay_ms, STARTUP_MAX_DELAY);
    XIT_CHECK_INT(full[FULLDELAY_STEP_B].delay_ms, FULLDELAY_MS_B);
    XIT_CHECK_INT(capped[FULLDELAY_STEP_C].delay_ms, STARTUP_MAX_DELAY);
    XIT_CHECK_INT(full[FULLDELAY_STEP_C].delay_ms, FULLDELAY_MS_C);

    /* The window the pacing experiment is about, then the whole profile. */
    XIT_CHECK_INT(full_window, FULLDELAY_WINDOW_MS);
    XIT_CHECK_INT(capped_window, CAPPED_WINDOW_MS);
    XIT_CHECK_INT(full_sum, FULLDELAY_TOTAL_MS);
    XIT_CHECK_INT(capped_sum, CAPPED_TOTAL_MS);
}

/* use_delays + startup_full_delays: every value reaches the transport as written.
 * A replay-time 250 ms cap would report the capped total, so the exact 6,898 ms
 * sum is the proof that none re-applied. */
TEST_CASE(startup_fulldelay_replay_honours_the_uncapped_values)
{
    struct xit_replay_policy policy;
    size_t count = 0u;

    device_up();
    (void)xit_startup_fulldelay_steps(&count);
    XIT_CHECK_INT(count, FULLDELAY_STEPS);

    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 1;
    policy.log_responses = 0;
    policy.startup_full_delays = 1;
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);

    XIT_CHECK_INT(xit_fake_out_count(&g_fake), FULLDELAY_STEPS);
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake), FULLDELAY_TOTAL_MS);
    XIT_CHECK(xit_fake_delay_total(&g_fake) > CAPPED_TOTAL_MS);
    XIT_CHECK_INT(g_dev.retries, 0);
    device_down();
}

/* The two profiles drive exactly the same wire bytes: the same 167 frames, byte
 * for byte (length, sequence, command, args, checksum), and only the slept totals
 * differ. This is the brief's "dry-run/fake replay emits the same commands". */
TEST_CASE(startup_fulldelay_sends_the_same_command_stream)
{
    struct xit_replay_policy policy;
    uint32_t capped_delay;
    size_t i;

    device_up();
    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 1;
    policy.log_responses = 0;
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */

    /* Run 1: the default profile (the flag clear). */
    policy.startup_full_delays = 0;
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), FULLDELAY_STEPS);
    capped_delay = xit_fake_delay_total(&g_fake);
    XIT_CHECK_INT(capped_delay, CAPPED_TOTAL_MS);

    /* Run 2 on a fresh device, same fake recorder, the full-delay profile. */
    xit_device_fini(&g_dev);
    XIT_CHECK_INT(xit_device_init(&g_dev, xit_fake_transport(&g_fake), NULL),
                  XIT_OK);
    policy.startup_full_delays = 1;
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 2u * FULLDELAY_STEPS);
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake),
                  capped_delay + FULLDELAY_TOTAL_MS);
    XIT_CHECK_INT(g_dev.retries, 0);

    for (i = 0u; i < FULLDELAY_STEPS; i++) {
        const uint8_t *plain;
        const uint8_t *full;
        size_t plain_len = 0u;
        size_t full_len = 0u;

        plain = xit_fake_out_frame(&g_fake, i, &plain_len);
        full = xit_fake_out_frame(&g_fake, FULLDELAY_STEPS + i, &full_len);
        XIT_CHECK(plain != NULL);
        XIT_CHECK(full != NULL);
        XIT_CHECK_INT(full_len, plain_len);
        if (plain != NULL && full != NULL) {
            XIT_CHECK_MEM(full, plain, plain_len);
        }
    }
    device_down();
}

/* The default path is today's: policy == NULL sends the capped table with no
 * sleeps, and an explicit zero with use_delays on sleeps the capped profile. */
TEST_CASE(startup_fulldelay_flag_clear_keeps_the_capped_profile)
{
    struct xit_replay_policy policy;

    device_up();
    XIT_CHECK_INT(xit_replay_startup(&g_dev, NULL), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), STARTUP_STEPS);
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake), 0);

    xit_device_fini(&g_dev);
    XIT_CHECK_INT(xit_device_init(&g_dev, xit_fake_transport(&g_fake), NULL),
                  XIT_OK);
    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 1;
    policy.log_responses = 0;
    policy.startup_full_delays = 0;
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 2u * STARTUP_STEPS);
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake), CAPPED_TOTAL_MS);
    device_down();
}

/* --- BRIEF-CCP6: the session-open response log ----------------------------- */

#define LOG_MAX_LINES 200u
#define LOG_MAX_PAYLOAD 64u
#define LOG_LINE_MAX 192u

/* One captured report: the fields the core hands the sink plus the stderr line
 * the runner renders from them. */
struct logged_line {
    size_t index;
    uint8_t cmd;
    size_t payload_len;
    uint8_t payload[LOG_MAX_PAYLOAD];
    char text[LOG_LINE_MAX];
};

static struct logged_line g_log[LOG_MAX_LINES];
static size_t g_log_count;
static size_t g_log_overflow;

/* Renders the line exactly as src/runner/main.c's print_startup_response() does:
 * decimal index, `cmd 0x` + two uppercase hex digits, ` resp `, lowercase hex
 * with no separators, then the newline. Capturing it as text here lets a case
 * compare whole lines, not only fields. */
static void capture_response_log(void *ctx, size_t step_index, uint8_t cmd,
                                 const uint8_t *payload, size_t payload_len)
{
    static const char hex[] = "0123456789abcdef";
    struct logged_line *line;
    size_t pos;
    size_t k;

    (void)ctx;
    if (payload == NULL) {
        payload_len = 0u; /* the core passes NULL exactly when there is none */
    }
    if (g_log_count >= LOG_MAX_LINES || payload_len > LOG_MAX_PAYLOAD) {
        g_log_overflow++;
        return;
    }
    line = &g_log[g_log_count];
    (void)memset(line, 0, sizeof(*line));
    line->index = step_index;
    line->cmd = cmd;
    line->payload_len = payload_len;
    if (payload != NULL && payload_len != 0u) {
        (void)memcpy(line->payload, payload, payload_len);
    }
    pos = (size_t)snprintf(line->text, sizeof(line->text),
                           "startup step %zu cmd 0x%02X resp ", step_index,
                           (unsigned)cmd);
    if (pos >= sizeof(line->text)) {
        pos = sizeof(line->text) - 1u;
    }
    for (k = 0u; k < payload_len; k++) {
        if (pos + 2u >= sizeof(line->text)) {
            break;
        }
        line->text[pos++] = hex[(payload[k] >> 4) & 0x0Fu];
        line->text[pos++] = hex[payload[k] & 0x0Fu];
    }
    line->text[pos] = '\0';
    g_log_count++;
}

static void log_begin(void)
{
    (void)memset(g_log, 0, sizeof(g_log));
    g_log_count = 0u;
    g_log_overflow = 0u;
    xit_replay_set_response_log(capture_response_log, NULL);
}

static void log_end(void)
{
    xit_replay_set_response_log(NULL, NULL);
}

/* A transport that answers by command byte: the SP1 read-out (0x04) and the card
 * read (0x33) each get a distinct, known payload and every other command a
 * payload-less status-0 response, so a line can only carry the right bytes if
 * the replay hands over that step's own response. `fail_from` turns every
 * transfer from that 0-based OUT index on into a status refusal or a transport
 * error, for the abort cases. */
static const uint8_t g_sp1_payload[4] = {0x11u, 0x22u, 0x33u, 0x44u};
static const uint8_t g_card_payload[13] = {0x00u, 0x11u, 0x22u, 0x33u, 0x44u,
                                           0x55u, 0x66u, 0x77u, 0x88u, 0x99u,
                                           0xaau, 0xbbu, 0xccu};

#define LOG_FAIL_KIND_AUTO 0
#define LOG_FAIL_KIND_STATUS 1
#define LOG_FAIL_KIND_ERROR 2
#define LOG_FAIL_STEP 42u
#define LOG_FAIL_STATUS 0x15u

struct tag_transport {
    struct xit_cmd_transport io;
    uint8_t last_seq;
    uint8_t last_cmd;
    size_t transfers;
    size_t fail_from;
    int fail_kind;
    uint8_t fail_status;
    uint8_t fail_payload[4];
    size_t fail_payload_len;
};

static struct tag_transport g_tag;

static int tag_open(void *ctx)
{
    (void)ctx;
    return XIT_OK;
}

static void tag_close(void *ctx)
{
    (void)ctx;
}

static int tag_bulk_out(void *ctx, uint8_t ep, const void *data, size_t len,
                        uint32_t timeout_ms)
{
    struct tag_transport *t = (struct tag_transport *)ctx;
    const uint8_t *out = (const uint8_t *)data;

    (void)timeout_ms;
    if (t == NULL || out == NULL || ep != XIT_EP_CMD_OUT ||
        len < (size_t)(XIT_FRAME_HDR + XIT_FRAME_CS)) {
        return XIT_ERR_ARG;
    }
    t->last_seq = out[XIT_OUT_OFF_SEQ];
    t->last_cmd = out[XIT_OUT_OFF_CMD];
    t->transfers++;
    return XIT_OK;
}

static int tag_bulk_in(void *ctx, uint8_t ep, void *data, size_t cap,
                       size_t *actual, uint32_t timeout_ms)
{
    struct tag_transport *t = (struct tag_transport *)ctx;
    uint8_t *in = (uint8_t *)data;
    const uint8_t *payload = NULL;
    size_t payload_len = 0u;
    uint8_t status = 0x00u;
    uint16_t cs;
    size_t total;
    size_t k;

    (void)timeout_ms;
    if (t == NULL || in == NULL || actual == NULL || ep != XIT_EP_CMD_IN ||
        t->transfers == 0u) {
        return XIT_ERR_ARG;
    }
    *actual = 0u;
    if (t->transfers - 1u >= t->fail_from) {
        if (t->fail_kind == LOG_FAIL_KIND_ERROR) {
            return XIT_ERR_TIMEOUT;
        }
        status = t->fail_status;
        payload = t->fail_payload;
        payload_len = t->fail_payload_len;
    } else if (t->last_cmd == XIT_CMD_READ_SP1) {
        payload = g_sp1_payload;
        payload_len = sizeof(g_sp1_payload);
    } else if (t->last_cmd == XIT_CMD_CARD_READ) {
        payload = g_card_payload;
        payload_len = sizeof(g_card_payload);
    }
    total = XIT_FRAME_MIN + payload_len;
    if (cap < total) {
        return XIT_ERR_ARG;
    }
    in[0] = (uint8_t)(total - 1u);
    in[1] = t->last_seq;
    in[2] = status;
    for (k = 0u; k < payload_len; k++) {
        in[XIT_IN_OFF_DATA + k] = payload[k];
    }
    cs = xit_checksum(in, total);
    in[total - 2u] = (uint8_t)(cs >> 8);
    in[total - 1u] = (uint8_t)(cs & 0xFFu);
    *actual = total;
    return XIT_OK;
}

static void tag_transport_init(void)
{
    (void)memset(&g_tag, 0, sizeof(g_tag));
    g_tag.io.ctx = &g_tag;
    g_tag.io.open = tag_open;
    g_tag.io.close = tag_close;
    g_tag.io.bulk_out = tag_bulk_out;
    g_tag.io.bulk_in = tag_bulk_in;
    g_tag.io.delay_ms = NULL;
    g_tag.fail_from = (size_t)-1;
    g_tag.fail_kind = LOG_FAIL_KIND_AUTO;
}

/* The fake backend's scripted payloads must reach every line: one line per step,
 * in step order, for all 167 steps, SP1 read-outs and cmd 0x33 reads included. */
TEST_CASE(startup_response_log_reports_every_step)
{
    static const uint8_t payload[5] = {0xaau, 0xbbu, 0xccu, 0xddu, 0xeeu};
    struct xit_replay_policy policy;
    const struct xit_startup_step *steps;
    size_t count = 0u;
    size_t sp1 = 0u;
    size_t card = 0u;
    size_t i;

    device_up();
    xit_fake_set_payload(&g_fake, payload, sizeof(payload));
    steps = xit_startup_steps(&count);
    XIT_CHECK_INT(count, STARTUP_STEPS);

    log_begin();
    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.log_responses = 1;
    policy.startup_full_delays = 0;
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    log_end();

    XIT_CHECK_INT(g_log_overflow, 0);
    XIT_CHECK_INT(g_log_count, STARTUP_STEPS);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), STARTUP_STEPS);

    for (i = 0u; i < g_log_count && i < count; i++) {
        XIT_CHECK_INT(g_log[i].index, i);
        XIT_CHECK_INT(g_log[i].cmd, steps[i].cmd);
        XIT_CHECK_INT(g_log[i].payload_len, sizeof(payload));
        XIT_CHECK_MEM(g_log[i].payload, payload, sizeof(payload));
        if (steps[i].cmd == XIT_CMD_READ_SP1) {
            sp1++;
        }
        if (steps[i].cmd == XIT_CMD_CARD_READ) {
            card++;
        }
    }
    /* The table composition of the two commands the brief calls out; both are
     * inside the loop above, so their hex is checked against the fake's
     * scripted payload. */
    XIT_CHECK_INT(sp1, 48);
    XIT_CHECK_INT(card, 7);

    /* Whole lines, in order, for the first step, the first SP1 read-out, a
     * cmd 0x33 card read and the last step. */
    XIT_CHECK_STR(g_log[0].text, "startup step 0 cmd 0x00 resp aabbccddee");
    XIT_CHECK_INT(steps[1].cmd, XIT_CMD_READ_SP1);
    XIT_CHECK_STR(g_log[1].text, "startup step 1 cmd 0x04 resp aabbccddee");
    XIT_CHECK_INT(steps[129].cmd, XIT_CMD_CARD_READ);
    XIT_CHECK_STR(g_log[129].text, "startup step 129 cmd 0x33 resp aabbccddee");
    XIT_CHECK_STR(g_log[166].text, "startup step 166 cmd 0x01 resp aabbccddee");
    device_down();
}

/* BRIEF-CCP6 E1: the probe still reports every step under the true-pacing
 * profile. The table selection changes delays only, so the count, the order, the
 * command bytes and the reported hex must all be the capped run's. */
TEST_CASE(startup_fulldelay_response_log_reports_every_step)
{
    static const uint8_t payload[5] = {0xaau, 0xbbu, 0xccu, 0xddu, 0xeeu};
    struct xit_replay_policy policy;
    const struct xit_startup_step *steps;
    size_t count = 0u;
    size_t i;

    device_up();
    xit_fake_set_payload(&g_fake, payload, sizeof(payload));
    steps = xit_startup_fulldelay_steps(&count);
    XIT_CHECK_INT(count, FULLDELAY_STEPS);

    log_begin();
    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0; /* the profile is table data; the count is the subject */
    policy.log_responses = 1;
    policy.startup_full_delays = 1;
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    log_end();

    XIT_CHECK_INT(g_log_overflow, 0);
    XIT_CHECK_INT(g_log_count, FULLDELAY_STEPS);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), FULLDELAY_STEPS);
    for (i = 0u; i < g_log_count && i < count; i++) {
        XIT_CHECK_INT(g_log[i].index, i);
        XIT_CHECK_INT(g_log[i].cmd, steps[i].cmd);
        XIT_CHECK_INT(g_log[i].payload_len, sizeof(payload));
        XIT_CHECK_MEM(g_log[i].payload, payload, sizeof(payload));
    }
    XIT_CHECK_STR(g_log[0].text, "startup step 0 cmd 0x00 resp aabbccddee");
    XIT_CHECK_STR(g_log[166].text, "startup step 166 cmd 0x01 resp aabbccddee");
    device_down();
}

/* A response without a payload prints `resp ` with nothing after it. */
TEST_CASE(startup_response_log_empty_payload)
{
    struct xit_replay_policy policy;
    size_t i;

    device_up();
    xit_fake_set_payload(&g_fake, NULL, 0u); /* every response carries no payload */

    log_begin();
    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.log_responses = 1;
    policy.startup_full_delays = 0;
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    log_end();

    XIT_CHECK_INT(g_log_count, STARTUP_STEPS);
    for (i = 0u; i < g_log_count; i++) {
        XIT_CHECK_INT(g_log[i].payload_len, 0);
    }
    XIT_CHECK_STR(g_log[0].text, "startup step 0 cmd 0x00 resp ");
    XIT_CHECK_INT(strlen(g_log[0].text),
                  strlen("startup step 0 cmd 0x00 resp "));
    XIT_CHECK_STR(g_log[166].text, "startup step 166 cmd 0x01 resp ");
    device_down();
}

/* Per-command payloads: the SP1 read-out and the card read each report their own
 * response bytes, and a payload-less command reports none. */
TEST_CASE(startup_response_log_matches_scripted_payloads)
{
    struct xit_device dev;
    struct xit_replay_policy policy;
    const struct xit_startup_step *steps;
    size_t count = 0u;
    size_t sp1 = 0u;
    size_t card = 0u;
    size_t i;

    steps = xit_startup_steps(&count);
    XIT_CHECK_INT(count, STARTUP_STEPS);
    tag_transport_init();
    XIT_CHECK_INT(xit_device_init(&dev, &g_tag.io, NULL), XIT_OK);

    log_begin();
    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.log_responses = 1;
    policy.startup_full_delays = 0;
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&dev, &policy), XIT_OK);
    log_end();

    XIT_CHECK_INT(g_log_count, STARTUP_STEPS);
    for (i = 0u; i < g_log_count && i < count; i++) {
        XIT_CHECK_INT(g_log[i].index, i);
        XIT_CHECK_INT(g_log[i].cmd, steps[i].cmd);
        if (steps[i].cmd == XIT_CMD_READ_SP1) {
            sp1++;
            XIT_CHECK_INT(g_log[i].payload_len, sizeof(g_sp1_payload));
            XIT_CHECK_MEM(g_log[i].payload, g_sp1_payload,
                          sizeof(g_sp1_payload));
        } else if (steps[i].cmd == XIT_CMD_CARD_READ) {
            card++;
            XIT_CHECK_INT(g_log[i].payload_len, sizeof(g_card_payload));
            XIT_CHECK_MEM(g_log[i].payload, g_card_payload,
                          sizeof(g_card_payload));
        } else {
            XIT_CHECK_INT(g_log[i].payload_len, 0u);
        }
    }
    XIT_CHECK_INT(sp1, 48);
    XIT_CHECK_INT(card, 7);

    XIT_CHECK_STR(g_log[0].text, "startup step 0 cmd 0x00 resp ");
    XIT_CHECK_STR(g_log[1].text, "startup step 1 cmd 0x04 resp 11223344");
    XIT_CHECK_STR(g_log[129].text,
                  "startup step 129 cmd 0x33 resp 00112233445566778899aabbcc");
    xit_device_fini(&dev);
}

/* The flag clear means no line at all, and the flag set must not change a single
 * frame: two runs on fresh devices produce the same 167 OUT frames byte for
 * byte, with and without the log. */
TEST_CASE(startup_response_log_off_keeps_the_command_stream)
{
    struct xit_replay_policy policy;
    size_t i;

    device_up();
    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.startup_full_delays = 0;
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */

    /* With the sink installed but the flag clear: nothing is reported. */
    log_begin();
    policy.log_responses = 0;
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    log_end();
    XIT_CHECK_INT(g_log_count, 0u);
    XIT_CHECK_INT(g_log_overflow, 0u);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), STARTUP_STEPS);
    XIT_CHECK_INT(g_dev.retries, 0);

    /* Second run on a fresh device, flag set: same frames, 167 lines. */
    xit_device_fini(&g_dev);
    XIT_CHECK_INT(xit_device_init(&g_dev, xit_fake_transport(&g_fake), NULL),
                  XIT_OK);
    log_begin();
    policy.log_responses = 1;
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    log_end();
    XIT_CHECK_INT(g_log_count, STARTUP_STEPS);
    XIT_CHECK_INT(g_dev.retries, 0);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 2u * STARTUP_STEPS);

    for (i = 0u; i < STARTUP_STEPS; i++) {
        const uint8_t *plain;
        const uint8_t *logged;
        size_t plain_len = 0u;
        size_t logged_len = 0u;

        plain = xit_fake_out_frame(&g_fake, i, &plain_len);
        logged = xit_fake_out_frame(&g_fake, STARTUP_STEPS + i, &logged_len);
        XIT_CHECK(plain != NULL);
        XIT_CHECK(logged != NULL);
        XIT_CHECK_INT(logged_len, plain_len);
        if (plain != NULL && logged != NULL) {
            XIT_CHECK_MEM(logged, plain, plain_len);
        }
    }
    device_down();
}

/* Aborting steps report nothing: the line count is the number of steps that
 * completed before the failure, for a status refusal and for a transport error
 * alike (the refusal frame is the CCP-5 `last response` diagnostic's job). */
TEST_CASE(startup_response_log_stops_at_the_failing_step)
{
    struct xit_device dev;
    struct xit_replay_policy policy;

    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.log_responses = 1;
    policy.startup_full_delays = 0;
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(LOG_FAIL_STEP < STARTUP_STEPS, 1);

    /* (a) a non-zero status: the replay stops there, 42 lines are reported. */
    tag_transport_init();
    g_tag.fail_from = LOG_FAIL_STEP;
    g_tag.fail_kind = LOG_FAIL_KIND_STATUS;
    g_tag.fail_status = LOG_FAIL_STATUS;
    g_tag.fail_payload[0] = 0x5au;
    g_tag.fail_payload[1] = 0xa5u;
    g_tag.fail_payload_len = 2u;
    XIT_CHECK_INT(xit_device_init(&dev, &g_tag.io, NULL), XIT_OK);

    log_begin();
    XIT_CHECK_INT(xit_replay_startup(&dev, &policy), XIT_ERR_STATUS);
    log_end();

    XIT_CHECK_INT(g_log_count, LOG_FAIL_STEP);
    XIT_CHECK_INT(g_log[LOG_FAIL_STEP - 1u].index, LOG_FAIL_STEP - 1u);
    XIT_CHECK_INT(dev.last_status, LOG_FAIL_STATUS);
    XIT_CHECK_INT(dev.commands, LOG_FAIL_STEP);
    XIT_CHECK_INT(g_tag.transfers, LOG_FAIL_STEP + 1u); /* status is terminal */
    xit_device_fini(&dev);

    /* (b) a transport timeout: retried once, then abort; still 42 lines and no
     * payload for the failing step. */
    tag_transport_init();
    g_tag.fail_from = LOG_FAIL_STEP;
    g_tag.fail_kind = LOG_FAIL_KIND_ERROR;
    XIT_CHECK_INT(xit_device_init(&dev, &g_tag.io, NULL), XIT_OK);

    log_begin();
    XIT_CHECK_INT(xit_replay_startup(&dev, &policy), XIT_ERR_TIMEOUT);
    log_end();

    XIT_CHECK_INT(g_log_count, LOG_FAIL_STEP);
    XIT_CHECK_INT(g_log[LOG_FAIL_STEP - 1u].index, LOG_FAIL_STEP - 1u);
    XIT_CHECK_INT(dev.commands, LOG_FAIL_STEP);
    XIT_CHECK_INT(g_tag.transfers, LOG_FAIL_STEP + 2u); /* one retry */
    xit_device_fini(&dev);
}

/* --- BRIEF-CCP6 E1b: the plaintext APDU substitution ---------------------- */

/* The published Initial Setting Conditions APDU (CCP6-PHASE1 section 1), the
 * captured payload of the FIRST cmd 0x34 step, and the substituted payload:
 * the captured length prefix 0x05 followed by the five APDU bytes. */
#define E1B_APDU_HEX "9030000000"
#define E1B_CAPTURED_HEX "0506d9d6ef9a"
#define E1B_SUBSTITUTED_HEX "059030000000"
/* The first cmd 0x34 step of the startup table, and the two later ones the
 * substitution must not touch (their captured blocks are in the shape table). */
#define E1B_STEP 133u
#define E1B_LATER_STEP_A 139u
#define E1B_LATER_STEP_B 150u

/* Asserts that recorded OUT frame `index` carries exactly `hex` as its argument
 * bytes, with the 4 header bytes + args + 2 checksum length that implies. */
static void expect_frame_args(const struct xit_fake *fake, size_t index,
                              const char *hex)
{
    uint8_t want[XIT_FRAME_MAX];
    size_t n = xit_test_parse_hex(hex, want, sizeof(want));
    const uint8_t *frame;
    size_t len = 0u;

    XIT_CHECK(n != (size_t)-1);
    frame = xit_fake_out_frame(fake, index, &len);
    XIT_CHECK(frame != NULL);
    if (n == (size_t)-1 || frame == NULL) {
        return;
    }
    XIT_CHECK_INT(len, 6u + n);
    XIT_CHECK_MEM(&frame[XIT_OUT_OFF_ARGS], want, n);
}

/* BRIEF-CCP6 E1b: the substitution applies to exactly ONE frame - the first cmd
 * 0x34 step - and only when the policy byte is set. Two runs, the same fake
 * recorder, fresh devices: the flag-clear run is the captured replay byte for
 * byte; the flag-set run differs in one frame, and that frame is
 * `05 90 30 00 00 00`. The two later 0x34 steps, the step count, the order, the
 * running sequence bytes and every other argument block are unchanged. */
TEST_CASE(startup_e1b_apdu_substitutes_only_the_first_card_write)
{
    struct xit_replay_policy policy;
    const struct xit_startup_step *steps;
    size_t count = 0u;
    size_t differing = 0u;
    size_t i;

    device_up();
    steps = xit_startup_steps(&count);
    XIT_CHECK_INT(count, STARTUP_STEPS);
    XIT_CHECK_INT(steps[E1B_STEP].cmd, XIT_CMD_CARD_WRITE);
    XIT_CHECK_INT(steps[E1B_LATER_STEP_A].cmd, XIT_CMD_CARD_WRITE);
    XIT_CHECK_INT(steps[E1B_LATER_STEP_B].cmd, XIT_CMD_CARD_WRITE);
    /* The table shape the substitution is defined on: 1 length byte + 5 data
     * bytes, and the length byte says five. */
    XIT_CHECK_INT(steps[E1B_STEP].args_len, 6u);
    XIT_CHECK(steps[E1B_STEP].args != NULL);

    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.log_responses = 0;
    policy.startup_full_delays = 0;

    /* Run 1: the flag clear - today's replay, byte for byte. */
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), STARTUP_STEPS);
    expect_frame_args(&g_fake, E1B_STEP, E1B_CAPTURED_HEX);

    /* Run 2 on a fresh device: the substitution. */
    xit_device_fini(&g_dev);
    XIT_CHECK_INT(xit_device_init(&g_dev, xit_fake_transport(&g_fake), NULL),
                  XIT_OK);
    policy.e1b_apdu = 1;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 2u * STARTUP_STEPS);
    XIT_CHECK_INT(g_dev.retries, 0);

    for (i = 0u; i < STARTUP_STEPS; i++) {
        const uint8_t *plain;
        const uint8_t *subst;
        size_t plain_len = 0u;
        size_t subst_len = 0u;

        plain = xit_fake_out_frame(&g_fake, i, &plain_len);
        subst = xit_fake_out_frame(&g_fake, STARTUP_STEPS + i, &subst_len);
        XIT_CHECK(plain != NULL);
        XIT_CHECK(subst != NULL);
        if (plain == NULL || subst == NULL) {
            continue;
        }
        /* Same frame length, command, sequence byte and reserved byte: only the
         * argument bytes of one step may differ. */
        XIT_CHECK_INT(subst_len, plain_len);
        XIT_CHECK_INT(subst[XIT_OUT_OFF_CMD], plain[XIT_OUT_OFF_CMD]);
        XIT_CHECK_INT(subst[XIT_OUT_OFF_SEQ], plain[XIT_OUT_OFF_SEQ]);
        XIT_CHECK_INT(subst[XIT_OUT_OFF_RESERVED], plain[XIT_OUT_OFF_RESERVED]);
        if (memcmp(plain, subst, plain_len) != 0) {
            differing++;
            XIT_CHECK_INT(i, E1B_STEP);
        }
    }
    XIT_CHECK_INT(differing, 1u);

    /* The one change: the length prefix stays 0x05, the five data bytes are the
     * published APDU. The frame is still a legal, correctly checksummed frame. */
    expect_frame_args(&g_fake, STARTUP_STEPS + E1B_STEP, E1B_SUBSTITUTED_HEX);
    {
        uint8_t apdu[XIT_FRAME_MAX];
        size_t apdu_len = xit_test_parse_hex(E1B_APDU_HEX, apdu, sizeof(apdu));
        const uint8_t *frame;
        size_t len = 0u;

        XIT_CHECK_INT(apdu_len, 5u);
        frame = xit_fake_out_frame(&g_fake, STARTUP_STEPS + E1B_STEP, &len);
        XIT_CHECK(frame != NULL);
        if (frame != NULL && apdu_len == 5u) {
            XIT_CHECK(xit_frame_length_ok(frame, len));
            XIT_CHECK(xit_frame_checksum_ok(frame, len));
            /* [length prefix 0x05][90 30 00 00 00] */
            XIT_CHECK_INT(frame[XIT_OUT_OFF_ARGS], 0x05u);
            XIT_CHECK_MEM(&frame[XIT_OUT_OFF_ARGS + 1u], apdu, apdu_len);
        }
    }

    /* The later card write-ins keep their captured payloads (10-byte blocks). */
    expect_frame_args(&g_fake, STARTUP_STEPS + E1B_LATER_STEP_A,
                      "09be7281fb105b035cb7");
    expect_frame_args(&g_fake, STARTUP_STEPS + E1B_LATER_STEP_B,
                      "09dc413d189af0ff1552");

    /* Nothing was written back: the generated table still carries the captured
     * block after a substituted replay. */
    expect_args(E1B_STEP, steps, E1B_CAPTURED_HEX);
    device_down();
}

/* The flag clear is today's replay: policy == NULL and an explicit zero produce
 * the same 167 OUT frames byte for byte, step 133 included. */
TEST_CASE(startup_e1b_apdu_flag_clear_is_byte_identical)
{
    struct xit_replay_policy policy;
    size_t i;

    device_up();

    /* Run 1: policy == NULL (the pre-E1b default path). */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, NULL), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), STARTUP_STEPS);
    expect_frame_args(&g_fake, E1B_STEP, E1B_CAPTURED_HEX);

    /* Run 2 on a fresh device, explicit policy with the new byte clear. */
    xit_device_fini(&g_dev);
    XIT_CHECK_INT(xit_device_init(&g_dev, xit_fake_transport(&g_fake), NULL),
                  XIT_OK);
    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.log_responses = 0;
    policy.startup_full_delays = 0;
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 2u * STARTUP_STEPS);
    XIT_CHECK_INT(g_dev.retries, 0);

    for (i = 0u; i < STARTUP_STEPS; i++) {
        const uint8_t *null_run;
        const uint8_t *zero_run;
        size_t null_len = 0u;
        size_t zero_len = 0u;

        null_run = xit_fake_out_frame(&g_fake, i, &null_len);
        zero_run = xit_fake_out_frame(&g_fake, STARTUP_STEPS + i, &zero_len);
        XIT_CHECK(null_run != NULL);
        XIT_CHECK(zero_run != NULL);
        XIT_CHECK_INT(zero_len, null_len);
        if (null_run != NULL && zero_run != NULL) {
            XIT_CHECK_MEM(zero_run, null_run, null_len);
        }
    }
    device_down();
}

/* The substitution is a payload swap, not a flow change: with the probe log on,
 * the replay still reports every one of the 167 steps in order, so the
 * measurement region (step 133 onwards) is fully logged and diffable against the
 * probe baseline. */
TEST_CASE(startup_e1b_apdu_response_log_reports_every_step)
{
    static const uint8_t payload[5] = {0xaau, 0xbbu, 0xccu, 0xddu, 0xeeu};
    struct xit_replay_policy policy;
    const struct xit_startup_step *steps;
    size_t count = 0u;
    size_t i;

    device_up();
    xit_fake_set_payload(&g_fake, payload, sizeof(payload));
    steps = xit_startup_steps(&count);
    XIT_CHECK_INT(count, STARTUP_STEPS);

    log_begin();
    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.log_responses = 1;
    policy.startup_full_delays = 0;
    policy.e1b_apdu = 1;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    log_end();

    XIT_CHECK_INT(g_log_overflow, 0);
    XIT_CHECK_INT(g_log_count, STARTUP_STEPS);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), STARTUP_STEPS);
    for (i = 0u; i < g_log_count && i < count; i++) {
        XIT_CHECK_INT(g_log[i].index, i);
        XIT_CHECK_INT(g_log[i].cmd, steps[i].cmd);
        XIT_CHECK_INT(g_log[i].payload_len, sizeof(payload));
        XIT_CHECK_MEM(g_log[i].payload, payload, sizeof(payload));
    }

    /* The substitution point and the seven card read-outs after it are all in
     * the log: the experiment's data region starts at step 133. */
    XIT_CHECK_STR(g_log[E1B_STEP].text,
                  "startup step 133 cmd 0x34 resp aabbccddee");
    XIT_CHECK_STR(g_log[E1B_LATER_STEP_A].text,
                  "startup step 139 cmd 0x34 resp aabbccddee");
    XIT_CHECK_STR(g_log[146].text, "startup step 146 cmd 0x33 resp aabbccddee");
    XIT_CHECK_STR(g_log[166].text, "startup step 166 cmd 0x01 resp aabbccddee");
    device_down();
}

/* --- BRIEF-CCP6 E3a: the T=1 block substitution ---------------------------- */

/* The published Initial Setting Conditions APDU, the captured payload of the
 * first 9-byte cmd 0x34 step, and the substituted argument block: the captured
 * length prefix 0x09 followed by the nine-byte T=1 I-block
 * 00 00 05 90 30 00 00 00 a5 (NAD PCB LEN INF EDC). */
#define E3_APDU_HEX "9030000000"
#define E3_T1_BLOCK_HEX "0000059030000000a5"
#define E3_CAPTURED_HEX "09be7281fb105b035cb7"
#define E3_SUBSTITUTED_HEX "090000059030000000a5"
/* The first 9-byte cmd 0x34 step, the 5-byte slot E1b substitutes, and the
 * later 9-byte write-in this flag must not touch. */
#define E3_STEP 139u
#define E3_FIVE_BYTE_STEP 133u
#define E3_FIVE_BYTE_CAPTURED_HEX "0506d9d6ef9a"
#define E3_LATER_STEP 150u
#define E3_LATER_CAPTURED_HEX "09dc413d189af0ff1552"

/* BRIEF-CCP6 E3a: the substitution applies to exactly ONE frame - the first
 * 9-byte cmd 0x34 step - and only when the policy byte is set. Two runs, the same
 * fake recorder, fresh devices: the flag-clear run is the captured replay byte
 * for byte; the flag-set run differs in one frame, and that frame's argument block
 * is `09 00 00 05 90 30 00 00 00 a5`. The 5-byte slot, the later 9-byte step, the
 * step count, the order, the running sequence bytes and every other argument
 * block are unchanged. */
TEST_CASE(startup_e3_apdu_t1_substitutes_only_the_first_nine_byte_card_write)
{
    struct xit_replay_policy policy;
    const struct xit_startup_step *steps;
    size_t count = 0u;
    size_t differing = 0u;
    size_t i;

    device_up();
    steps = xit_startup_steps(&count);
    XIT_CHECK_INT(count, STARTUP_STEPS);
    XIT_CHECK_INT(steps[E3_STEP].cmd, XIT_CMD_CARD_WRITE);
    XIT_CHECK_INT(steps[E3_FIVE_BYTE_STEP].cmd, XIT_CMD_CARD_WRITE);
    XIT_CHECK_INT(steps[E3_LATER_STEP].cmd, XIT_CMD_CARD_WRITE);
    /* The table shape the substitution is defined on: 1 length byte + 9 data
     * bytes, and the length byte says nine. The 5-byte slot stays 1 + 5. */
    XIT_CHECK_INT(steps[E3_STEP].args_len, 10u);
    XIT_CHECK(steps[E3_STEP].args != NULL);
    if (steps[E3_STEP].args != NULL) {
        XIT_CHECK_INT(steps[E3_STEP].args[0], 0x09u);
    }
    XIT_CHECK_INT(steps[E3_FIVE_BYTE_STEP].args_len, 6u);
    expect_args(E3_STEP, steps, E3_CAPTURED_HEX);
    expect_args(E3_FIVE_BYTE_STEP, steps, E3_FIVE_BYTE_CAPTURED_HEX);

    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.log_responses = 0;
    policy.startup_full_delays = 0;
    policy.e1b_apdu = 0;

    /* Run 1: the flag clear - today's replay, byte for byte. */
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), STARTUP_STEPS);
    expect_frame_args(&g_fake, E3_STEP, E3_CAPTURED_HEX);
    expect_frame_args(&g_fake, E3_FIVE_BYTE_STEP, E3_FIVE_BYTE_CAPTURED_HEX);

    /* Run 2 on a fresh device: the substitution. */
    xit_device_fini(&g_dev);
    XIT_CHECK_INT(xit_device_init(&g_dev, xit_fake_transport(&g_fake), NULL),
                  XIT_OK);
    policy.e3_apdu_t1 = 1;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 2u * STARTUP_STEPS);
    XIT_CHECK_INT(g_dev.retries, 0);

    for (i = 0u; i < STARTUP_STEPS; i++) {
        const uint8_t *plain;
        const uint8_t *subst;
        size_t plain_len = 0u;
        size_t subst_len = 0u;

        plain = xit_fake_out_frame(&g_fake, i, &plain_len);
        subst = xit_fake_out_frame(&g_fake, STARTUP_STEPS + i, &subst_len);
        XIT_CHECK(plain != NULL);
        XIT_CHECK(subst != NULL);
        if (plain == NULL || subst == NULL) {
            continue;
        }
        /* Same frame length, command, sequence byte and reserved byte: only the
         * argument bytes of one step may differ. */
        XIT_CHECK_INT(subst_len, plain_len);
        XIT_CHECK_INT(subst[XIT_OUT_OFF_CMD], plain[XIT_OUT_OFF_CMD]);
        XIT_CHECK_INT(subst[XIT_OUT_OFF_SEQ], plain[XIT_OUT_OFF_SEQ]);
        XIT_CHECK_INT(subst[XIT_OUT_OFF_RESERVED], plain[XIT_OUT_OFF_RESERVED]);
        if (memcmp(plain, subst, plain_len) != 0) {
            differing++;
            XIT_CHECK_INT(i, E3_STEP);
        }
    }
    XIT_CHECK_INT(differing, 1u);

    /* The one change: the length prefix stays 0x09, the nine data bytes are the
     * T=1 block, and EDC is the XOR of the eight preceding block bytes. The frame
     * is still a legal, correctly checksummed frame. */
    expect_frame_args(&g_fake, STARTUP_STEPS + E3_STEP, E3_SUBSTITUTED_HEX);
    {
        uint8_t block[XIT_FRAME_MAX];
        uint8_t apdu[XIT_FRAME_MAX];
        size_t block_len = xit_test_parse_hex(E3_T1_BLOCK_HEX, block,
                                              sizeof(block));
        size_t apdu_len = xit_test_parse_hex(E3_APDU_HEX, apdu, sizeof(apdu));
        const uint8_t *frame;
        size_t len = 0u;

        XIT_CHECK_INT(block_len, 9u);
        XIT_CHECK_INT(apdu_len, 5u);
        frame = xit_fake_out_frame(&g_fake, STARTUP_STEPS + E3_STEP, &len);
        XIT_CHECK(frame != NULL);
        if (frame != NULL && block_len == 9u && apdu_len == 5u) {
            uint8_t lrc = 0u;
            size_t k;

            XIT_CHECK(xit_frame_length_ok(frame, len));
            XIT_CHECK(xit_frame_checksum_ok(frame, len));
            XIT_CHECK_INT(len, 6u + 10u); /* 4 header + 10 args + 2 checksum */
            /* [length prefix 0x09][NAD PCB LEN INF... EDC] */
            XIT_CHECK_INT(frame[XIT_OUT_OFF_ARGS], 0x09u);
            XIT_CHECK_MEM(&frame[XIT_OUT_OFF_ARGS + 1u], block, block_len);
            /* The block's fields: NAD 00, PCB 00, LEN 05, INF = the published
             * APDU, then EDC = XOR of the eight bytes before it. */
            XIT_CHECK_INT(block[0], 0x00u);
            XIT_CHECK_INT(block[1], 0x00u);
            XIT_CHECK_INT(block[2], 0x05u);
            XIT_CHECK_MEM(&block[3], apdu, apdu_len);
            for (k = 0u; k < 8u; k++) {
                lrc = (uint8_t)(lrc ^ block[k]);
            }
            XIT_CHECK_INT(lrc, 0xa5u);
            XIT_CHECK_INT(block[8], lrc);
            XIT_CHECK_INT(frame[XIT_OUT_OFF_ARGS + 9u], lrc);
        }
    }

    /* The 5-byte slot is NOT substituted under this flag, and the later 9-byte
     * write-in keeps its captured block. */
    expect_frame_args(&g_fake, STARTUP_STEPS + E3_FIVE_BYTE_STEP,
                      E3_FIVE_BYTE_CAPTURED_HEX);
    expect_frame_args(&g_fake, STARTUP_STEPS + E3_LATER_STEP,
                      E3_LATER_CAPTURED_HEX);

    /* Nothing was written back: the generated table still carries the captured
     * block after a substituted replay. */
    expect_args(E3_STEP, steps, E3_CAPTURED_HEX);
    device_down();
}

/* The flag clear is today's replay: policy == NULL and an explicit zero produce
 * the same 167 OUT frames byte for byte, the 9-byte write-in included. */
TEST_CASE(startup_e3_apdu_t1_flag_clear_is_byte_identical)
{
    struct xit_replay_policy policy;
    size_t i;

    device_up();

    /* Run 1: policy == NULL (the pre-E3a default path). */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, NULL), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), STARTUP_STEPS);
    expect_frame_args(&g_fake, E3_STEP, E3_CAPTURED_HEX);
    expect_frame_args(&g_fake, E3_FIVE_BYTE_STEP, E3_FIVE_BYTE_CAPTURED_HEX);

    /* Run 2 on a fresh device, explicit policy with the new byte clear. */
    xit_device_fini(&g_dev);
    XIT_CHECK_INT(xit_device_init(&g_dev, xit_fake_transport(&g_fake), NULL),
                  XIT_OK);
    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.log_responses = 0;
    policy.startup_full_delays = 0;
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 2u * STARTUP_STEPS);
    XIT_CHECK_INT(g_dev.retries, 0);

    for (i = 0u; i < STARTUP_STEPS; i++) {
        const uint8_t *null_run;
        const uint8_t *zero_run;
        size_t null_len = 0u;
        size_t zero_len = 0u;

        null_run = xit_fake_out_frame(&g_fake, i, &null_len);
        zero_run = xit_fake_out_frame(&g_fake, STARTUP_STEPS + i, &zero_len);
        XIT_CHECK(null_run != NULL);
        XIT_CHECK(zero_run != NULL);
        XIT_CHECK_INT(zero_len, null_len);
        if (null_run != NULL && zero_run != NULL) {
            XIT_CHECK_MEM(zero_run, null_run, null_len);
        }
    }
    device_down();
}

/* The substitution is a payload swap, not a flow change: with the probe log on,
 * the replay still reports every one of the 167 steps in order, so the
 * measurement region (steps 139-156) is fully logged and diffable against the
 * probe baseline. */
TEST_CASE(startup_e3_apdu_t1_response_log_reports_every_step)
{
    static const uint8_t payload[5] = {0xaau, 0xbbu, 0xccu, 0xddu, 0xeeu};
    struct xit_replay_policy policy;
    const struct xit_startup_step *steps;
    size_t count = 0u;
    size_t i;

    device_up();
    xit_fake_set_payload(&g_fake, payload, sizeof(payload));
    steps = xit_startup_steps(&count);
    XIT_CHECK_INT(count, STARTUP_STEPS);

    log_begin();
    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.log_responses = 1;
    policy.startup_full_delays = 0;
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 1;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    log_end();

    XIT_CHECK_INT(g_log_overflow, 0);
    XIT_CHECK_INT(g_log_count, STARTUP_STEPS);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), STARTUP_STEPS);
    for (i = 0u; i < g_log_count && i < count; i++) {
        XIT_CHECK_INT(g_log[i].index, i);
        XIT_CHECK_INT(g_log[i].cmd, steps[i].cmd);
        XIT_CHECK_INT(g_log[i].payload_len, sizeof(payload));
        XIT_CHECK_MEM(g_log[i].payload, payload, sizeof(payload));
    }

    /* The substituted step and the measurement region after it are all in the
     * log: the experiment's data region starts at step 139. */
    XIT_CHECK_STR(g_log[E3_STEP].text,
                  "startup step 139 cmd 0x34 resp aabbccddee");
    XIT_CHECK_STR(g_log[146].text, "startup step 146 cmd 0x33 resp aabbccddee");
    XIT_CHECK_STR(g_log[147].text, "startup step 147 cmd 0x33 resp aabbccddee");
    XIT_CHECK_STR(g_log[166].text, "startup step 166 cmd 0x01 resp aabbccddee");
    device_down();
}

/* The two policy bytes are independent: with BOTH set, exactly two frames
 * differ from the baseline and they are the two distinct slots - E1b's first
 * 0x34 (step 133, 5-byte payload) and E3a's first 9-byte 0x34 (step 139). This
 * is the "E1b flag untouched and independent" requirement, checked on the wire. */
TEST_CASE(startup_e3_apdu_t1_and_e1b_are_independent)
{
    struct xit_replay_policy policy;
    size_t differing = 0u;
    size_t i;

    device_up();

    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.log_responses = 0;
    policy.startup_full_delays = 0;

    /* Run 1: both flags clear - the captured baseline. */
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), STARTUP_STEPS);
    expect_frame_args(&g_fake, E1B_STEP, E1B_CAPTURED_HEX);
    expect_frame_args(&g_fake, E3_STEP, E3_CAPTURED_HEX);

    /* Run 2 on a fresh device: both substitutions. */
    xit_device_fini(&g_dev);
    XIT_CHECK_INT(xit_device_init(&g_dev, xit_fake_transport(&g_fake), NULL),
                  XIT_OK);
    policy.e1b_apdu = 1;
    policy.e3_apdu_t1 = 1;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 2u * STARTUP_STEPS);
    XIT_CHECK_INT(g_dev.retries, 0);

    for (i = 0u; i < STARTUP_STEPS; i++) {
        const uint8_t *plain;
        const uint8_t *both;
        size_t plain_len = 0u;
        size_t both_len = 0u;

        plain = xit_fake_out_frame(&g_fake, i, &plain_len);
        both = xit_fake_out_frame(&g_fake, STARTUP_STEPS + i, &both_len);
        XIT_CHECK(plain != NULL);
        XIT_CHECK(both != NULL);
        if (plain == NULL || both == NULL) {
            continue;
        }
        XIT_CHECK_INT(both_len, plain_len);
        if (memcmp(plain, both, plain_len) != 0) {
            differing++;
            XIT_CHECK(i == E1B_STEP || i == E3_STEP);
        }
    }
    XIT_CHECK_INT(differing, 2u);

    /* Each flag still substitutes only its own slot. */
    expect_frame_args(&g_fake, STARTUP_STEPS + E1B_STEP, E1B_SUBSTITUTED_HEX);
    expect_frame_args(&g_fake, STARTUP_STEPS + E3_STEP, E3_SUBSTITUTED_HEX);
    expect_frame_args(&g_fake, STARTUP_STEPS + E3_LATER_STEP,
                      E3_LATER_CAPTURED_HEX);
    device_down();
}

/* --- BRIEF-CCP6 E2X: the D1 transplant -------------------------------------- */

/* The bs capture's D1 payload (CCP6-E2-DESK P1/P4), the app capture's D1
 * payload, the constant framing/header, and the two complete 24-byte argument
 * blocks: header + 16 data bytes. */
#define E2X_HDR_HEX "120200004900b010"
#define E2X_BS_D1_HEX "b89424a3565363eba2c7c06a83a28aa8"
#define E2X_CAPTURED_D1_HEX "b08761a35e4026ebaad4856a8bb1cfa8"
#define E2X_CAPTURED_HEX E2X_HDR_HEX E2X_CAPTURED_D1_HEX
#define E2X_SUBSTITUTED_HEX E2X_HDR_HEX E2X_BS_D1_HEX
/* The FIRST 0x4900 card-data delivery (the experiment's one variable) and the
 * second one (D2), which this flag must never touch. */
#define E2X_STEP 104u
#define E2X_LATER_STEP 163u
#define E2X_LATER_CAPTURED_HEX \
    "120200004900b0105d8f61a3b34826eb47dc856a66b9cfa8"
/* The delivery block: 8 framing/header bytes + 16 data bytes = 24 args bytes. */
#define E2X_HDR_LEN 8u
#define E2X_ARGS_LEN 24u

/* Counts recorded OUT frames whose argument block is exactly `hex`. The callers
 * pass a full 24-byte delivery block, so this answers "how many frames in the
 * whole session carry these delivery bytes". */
static size_t count_frames_with_args(const struct xit_fake *fake,
                                     const char *hex)
{
    uint8_t want[XIT_FRAME_MAX];
    size_t n = xit_test_parse_hex(hex, want, sizeof(want));
    size_t count = xit_fake_out_count(fake);
    size_t hits = 0u;
    size_t i;

    XIT_CHECK(n != (size_t)-1);
    if (n == (size_t)-1) {
        return 0u;
    }
    for (i = 0u; i < count; i++) {
        const uint8_t *frame;
        size_t len = 0u;

        frame = xit_fake_out_frame(fake, i, &len);
        if (frame == NULL || len != 6u + n) {
            continue;
        }
        if (memcmp(&frame[XIT_OUT_OFF_ARGS], want, n) == 0) {
            hits++;
        }
    }
    return hits;
}

/* True for any frame whose argument block is a cmd 0x4900 card-data delivery -
 * cmd 0x01, 24 argument bytes, block head 12 02 00 00 49 00 b0 10 - whatever its
 * payload. */
static int frame_is_4900_delivery(const uint8_t *frame, size_t len)
{
    static const uint8_t hdr[E2X_HDR_LEN] = {0x12u, 0x02u, 0x00u, 0x00u,
                                             0x49u, 0x00u, 0xb0u, 0x10u};

    if (frame == NULL || len != 6u + (size_t)E2X_ARGS_LEN) {
        return 0;
    }
    if (frame[XIT_OUT_OFF_CMD] != XIT_CMD_WRITE_MEM) {
        return 0;
    }
    return (memcmp(&frame[XIT_OUT_OFF_ARGS], hdr, sizeof(hdr)) == 0) ? 1 : 0;
}

/* BRIEF-CCP6 E2X: the transplant applies to exactly ONE frame - the first 0x4900
 * delivery, startup step 104 - and only when the policy byte is set. Two runs,
 * the same fake recorder, fresh devices: the flag-clear run is the captured
 * replay byte for byte; the flag-set run differs in one frame, whose 24 argument
 * bytes are the unchanged header 12 02 00 00 49 00 b0 10 followed by the bs D1.
 * The second delivery (D2), the step count, the order, the running sequence bytes
 * and every other argument block are unchanged, and nothing is written back to
 * the generated table. */
TEST_CASE(startup_e2x_d1_bs_substitutes_only_the_first_delivery)
{
    struct xit_replay_policy policy;
    const struct xit_startup_step *steps;
    size_t count = 0u;
    size_t differing = 0u;
    size_t i;

    device_up();
    steps = xit_startup_steps(&count);
    XIT_CHECK_INT(count, STARTUP_STEPS);
    XIT_CHECK_INT(steps[E2X_STEP].cmd, XIT_CMD_WRITE_MEM);
    XIT_CHECK_INT(steps[E2X_LATER_STEP].cmd, XIT_CMD_WRITE_MEM);
    /* The table shape the transplant is defined on: two 24-argument-byte
     * deliveries, the header carried by both, different D1/D2 payloads. */
    XIT_CHECK_INT(steps[E2X_STEP].args_len, E2X_ARGS_LEN);
    XIT_CHECK_INT(steps[E2X_LATER_STEP].args_len, E2X_ARGS_LEN);
    expect_args(E2X_STEP, steps, E2X_CAPTURED_HEX);
    expect_args(E2X_LATER_STEP, steps, E2X_LATER_CAPTURED_HEX);

    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.log_responses = 0;
    policy.startup_full_delays = 0;
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */

    /* Run 1: the flag clear - today's replay, byte for byte. */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), STARTUP_STEPS);
    expect_frame_args(&g_fake, E2X_STEP, E2X_CAPTURED_HEX);
    expect_frame_args(&g_fake, E2X_LATER_STEP, E2X_LATER_CAPTURED_HEX);

    /* Run 2 on a fresh device: the transplant. */
    xit_device_fini(&g_dev);
    XIT_CHECK_INT(xit_device_init(&g_dev, xit_fake_transport(&g_fake), NULL),
                  XIT_OK);
    policy.e2x_d1_bs = 1;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 2u * STARTUP_STEPS);
    XIT_CHECK_INT(g_dev.retries, 0);

    for (i = 0u; i < STARTUP_STEPS; i++) {
        const uint8_t *plain;
        const uint8_t *subst;
        size_t plain_len = 0u;
        size_t subst_len = 0u;

        plain = xit_fake_out_frame(&g_fake, i, &plain_len);
        subst = xit_fake_out_frame(&g_fake, STARTUP_STEPS + i, &subst_len);
        XIT_CHECK(plain != NULL);
        XIT_CHECK(subst != NULL);
        if (plain == NULL || subst == NULL) {
            continue;
        }
        /* Same frame length, command, sequence byte and reserved byte: only the
         * argument bytes of one step may differ. */
        XIT_CHECK_INT(subst_len, plain_len);
        XIT_CHECK_INT(subst[XIT_OUT_OFF_CMD], plain[XIT_OUT_OFF_CMD]);
        XIT_CHECK_INT(subst[XIT_OUT_OFF_SEQ], plain[XIT_OUT_OFF_SEQ]);
        XIT_CHECK_INT(subst[XIT_OUT_OFF_RESERVED], plain[XIT_OUT_OFF_RESERVED]);
        if (memcmp(plain, subst, plain_len) != 0) {
            differing++;
            XIT_CHECK_INT(i, E2X_STEP);
        }
    }
    XIT_CHECK_INT(differing, 1u);

    /* The one change: the 8-byte framing/header is byte-identical, the following
     * 16 bytes are the bs D1, the argument block stays 24 bytes, and the frame is
     * still a legal, correctly checksummed frame. */
    expect_frame_args(&g_fake, STARTUP_STEPS + E2X_STEP, E2X_SUBSTITUTED_HEX);
    {
        uint8_t hdr[E2X_HDR_LEN];
        uint8_t bs[16];
        size_t hdr_len = xit_test_parse_hex(E2X_HDR_HEX, hdr, sizeof(hdr));
        size_t bs_len = xit_test_parse_hex(E2X_BS_D1_HEX, bs, sizeof(bs));
        const uint8_t *frame;
        size_t len = 0u;

        XIT_CHECK_INT(hdr_len, (size_t)E2X_HDR_LEN);
        XIT_CHECK_INT(bs_len, 16u);
        frame = xit_fake_out_frame(&g_fake, STARTUP_STEPS + E2X_STEP, &len);
        XIT_CHECK(frame != NULL);
        if (frame != NULL && hdr_len == (size_t)E2X_HDR_LEN && bs_len == 16u) {
            XIT_CHECK(xit_frame_length_ok(frame, len));
            XIT_CHECK(xit_frame_checksum_ok(frame, len));
            XIT_CHECK_INT(len, 6u + (size_t)E2X_ARGS_LEN);
            XIT_CHECK_MEM(&frame[XIT_OUT_OFF_ARGS], hdr, hdr_len);
            XIT_CHECK_MEM(&frame[XIT_OUT_OFF_ARGS + E2X_HDR_LEN], bs, bs_len);
        }
    }

    /* The second delivery keeps the app capture's D2 payload, and the table still
     * carries the captured D1 after the transplanted replay. */
    expect_frame_args(&g_fake, STARTUP_STEPS + E2X_LATER_STEP,
                      E2X_LATER_CAPTURED_HEX);
    expect_args(E2X_STEP, steps, E2X_CAPTURED_HEX);
    device_down();
}

/* The flag clear is today's replay: policy == NULL and an explicit zero produce
 * the same 167 OUT frames byte for byte, D1 included. */
TEST_CASE(startup_e2x_d1_bs_flag_clear_is_byte_identical)
{
    struct xit_replay_policy policy;
    size_t i;

    device_up();

    /* Run 1: policy == NULL (the pre-E2X default path). */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, NULL), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), STARTUP_STEPS);
    expect_frame_args(&g_fake, E2X_STEP, E2X_CAPTURED_HEX);

    /* Run 2 on a fresh device, explicit policy with the new byte clear. */
    xit_device_fini(&g_dev);
    XIT_CHECK_INT(xit_device_init(&g_dev, xit_fake_transport(&g_fake), NULL),
                  XIT_OK);
    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.log_responses = 0;
    policy.startup_full_delays = 0;
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 2u * STARTUP_STEPS);
    XIT_CHECK_INT(g_dev.retries, 0);

    for (i = 0u; i < STARTUP_STEPS; i++) {
        const uint8_t *null_run;
        const uint8_t *zero_run;
        size_t null_len = 0u;
        size_t zero_len = 0u;

        null_run = xit_fake_out_frame(&g_fake, i, &null_len);
        zero_run = xit_fake_out_frame(&g_fake, STARTUP_STEPS + i, &zero_len);
        XIT_CHECK(null_run != NULL);
        XIT_CHECK(zero_run != NULL);
        XIT_CHECK_INT(zero_len, null_len);
        if (null_run != NULL && zero_run != NULL) {
            XIT_CHECK_MEM(zero_run, null_run, null_len);
        }
    }
    device_down();
}

/* The transplant is a payload swap, not a flow change: with the probe log on, the
 * replay still reports every one of the 167 steps in order, so the whole
 * conversation - D1, the counters and the seven card read-outs after it - is
 * logged and diffable against the CCP-6 probe baseline. */
TEST_CASE(startup_e2x_d1_bs_response_log_reports_every_step)
{
    static const uint8_t payload[5] = {0xaau, 0xbbu, 0xccu, 0xddu, 0xeeu};
    struct xit_replay_policy policy;
    const struct xit_startup_step *steps;
    size_t count = 0u;
    size_t i;

    device_up();
    xit_fake_set_payload(&g_fake, payload, sizeof(payload));
    steps = xit_startup_steps(&count);
    XIT_CHECK_INT(count, STARTUP_STEPS);

    log_begin();
    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.log_responses = 1;
    policy.startup_full_delays = 0;
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 1;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    log_end();

    XIT_CHECK_INT(g_log_overflow, 0);
    XIT_CHECK_INT(g_log_count, STARTUP_STEPS);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), STARTUP_STEPS);
    for (i = 0u; i < g_log_count && i < count; i++) {
        XIT_CHECK_INT(g_log[i].index, i);
        XIT_CHECK_INT(g_log[i].cmd, steps[i].cmd);
        XIT_CHECK_INT(g_log[i].payload_len, sizeof(payload));
        XIT_CHECK_MEM(g_log[i].payload, payload, sizeof(payload));
    }

    /* The transplanted delivery and the measurement region after it are all in
     * the log. */
    XIT_CHECK_STR(g_log[E2X_STEP].text,
                  "startup step 104 cmd 0x01 resp aabbccddee");
    XIT_CHECK_STR(g_log[E2X_LATER_STEP].text,
                  "startup step 163 cmd 0x01 resp aabbccddee");
    XIT_CHECK_STR(g_log[129].text, "startup step 129 cmd 0x33 resp aabbccddee");
    XIT_CHECK_STR(g_log[166].text, "startup step 166 cmd 0x01 resp aabbccddee");
    device_down();
}

/* The brief's third requirement, on the wire: the transplant applies inside the
 * startup replay and nowhere else. The session continues into the tune path on
 * the same device, exactly as the runner's chain does; afterwards the bs D1
 * occurs in exactly ONE frame of the whole session and that frame is the replay's
 * first delivery, while the tune path emits no 0x4900 delivery at all (so there
 * is nothing there to substitute), and the captured D2 is still the captured D2. */
TEST_CASE(startup_e2x_d1_bs_leaves_deliveries_outside_the_replay_alone)
{
    struct xit_replay_policy policy;
    struct xit_tune_params params;
    size_t after_replay;
    size_t total;
    size_t i;

    device_up();

    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.log_responses = 0;
    policy.startup_full_delays = 0;
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 1;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    after_replay = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(after_replay, STARTUP_STEPS);

    /* The session continues exactly as the runner's chain does. */
    params.freq_hz = 473142000ull;
    params.skip_preamble = 0u;
    XIT_CHECK_INT(xit_tune_terrestrial_params(&g_dev, &params), XIT_OK);
    total = xit_fake_out_count(&g_fake);
    XIT_CHECK(total > after_replay);

    /* The transplant is a replay policy, not a global rewrite. */
    XIT_CHECK_INT(count_frames_with_args(&g_fake, E2X_SUBSTITUTED_HEX), 1u);
    XIT_CHECK(frame_is_4900_delivery(
        xit_fake_out_frame(&g_fake, E2X_STEP, NULL),
        6u + (size_t)E2X_ARGS_LEN));

    /* Outside the startup replay the chain carries no delivery at all: the tune
     * path (preamble, pre-tune block, run-up, tune write, postamble) emits no
     * 0x4900 write, so no delivery there can be - or be mistaken for - a
     * substituted one. */
    for (i = after_replay; i < total; i++) {
        const uint8_t *frame;
        size_t len = 0u;

        frame = xit_fake_out_frame(&g_fake, i, &len);
        XIT_CHECK(frame != NULL);
        XIT_CHECK_INT(frame_is_4900_delivery(frame, len), 0);
    }

    /* The app capture's D1 is gone from the wire (it was the substituted frame);
     * the second delivery is still the captured one. */
    XIT_CHECK_INT(count_frames_with_args(&g_fake, E2X_CAPTURED_HEX), 0u);
    XIT_CHECK_INT(count_frames_with_args(&g_fake, E2X_LATER_CAPTURED_HEX), 1u);
    device_down();
}

/* The three policy bytes are independent: with all of them set, exactly three
 * frames differ from the baseline and they are the three distinct slots - E1b's
 * first 0x34 (step 133), E3a's first 9-byte 0x34 (step 139) and E2X's first
 * 0x4900 delivery (step 104). This is the "E1b/E3a flags untouched and
 * independent" requirement, checked on the wire. */
TEST_CASE(startup_e2x_d1_bs_and_e1b_e3a_are_independent)
{
    struct xit_replay_policy policy;
    size_t differing = 0u;
    size_t i;

    device_up();

    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.log_responses = 0;
    policy.startup_full_delays = 0;

    /* Run 1: every flag clear - the captured baseline. */
    policy.e1b_apdu = 0;
    policy.e3_apdu_t1 = 0;
    policy.e2x_d1_bs = 0;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), STARTUP_STEPS);
    expect_frame_args(&g_fake, E2X_STEP, E2X_CAPTURED_HEX);
    expect_frame_args(&g_fake, E1B_STEP, E1B_CAPTURED_HEX);
    expect_frame_args(&g_fake, E3_STEP, E3_CAPTURED_HEX);

    /* Run 2 on a fresh device: all three substitutions. */
    xit_device_fini(&g_dev);
    XIT_CHECK_INT(xit_device_init(&g_dev, xit_fake_transport(&g_fake), NULL),
                  XIT_OK);
    policy.e1b_apdu = 1;
    policy.e3_apdu_t1 = 1;
    policy.e2x_d1_bs = 1;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 2u * STARTUP_STEPS);
    XIT_CHECK_INT(g_dev.retries, 0);

    for (i = 0u; i < STARTUP_STEPS; i++) {
        const uint8_t *plain;
        const uint8_t *all;
        size_t plain_len = 0u;
        size_t all_len = 0u;

        plain = xit_fake_out_frame(&g_fake, i, &plain_len);
        all = xit_fake_out_frame(&g_fake, STARTUP_STEPS + i, &all_len);
        XIT_CHECK(plain != NULL);
        XIT_CHECK(all != NULL);
        if (plain == NULL || all == NULL) {
            continue;
        }
        XIT_CHECK_INT(all_len, plain_len);
        if (memcmp(plain, all, plain_len) != 0) {
            differing++;
            XIT_CHECK(i == E2X_STEP || i == E1B_STEP || i == E3_STEP);
        }
    }
    XIT_CHECK_INT(differing, 3u);

    /* Each flag still substitutes only its own slot. */
    expect_frame_args(&g_fake, STARTUP_STEPS + E2X_STEP, E2X_SUBSTITUTED_HEX);
    expect_frame_args(&g_fake, STARTUP_STEPS + E1B_STEP, E1B_SUBSTITUTED_HEX);
    expect_frame_args(&g_fake, STARTUP_STEPS + E3_STEP, E3_SUBSTITUTED_HEX);
    expect_frame_args(&g_fake, STARTUP_STEPS + E3_LATER_STEP,
                      E3_LATER_CAPTURED_HEX);
    expect_frame_args(&g_fake, STARTUP_STEPS + E2X_LATER_STEP,
                      E2X_LATER_CAPTURED_HEX);
    device_down();
}

/* --- a transport that fails one mid-table step ----------------------------- */

#define FAIL_STEP 42u
#define FAIL_MAX_FRAMES 168u
#define FAIL_STATUS 0x05u

struct fail_transport {
    struct xit_cmd_transport io;
    uint8_t frame[FAIL_MAX_FRAMES][XIT_FRAME_MAX];
    size_t len[FAIL_MAX_FRAMES];
    size_t count;
    size_t fail_step;
    uint8_t status;
};

static int fail_open(void *ctx)
{
    (void)ctx;
    return XIT_OK;
}

static void fail_close(void *ctx)
{
    (void)ctx;
}

static void fail_delay(void *ctx, uint32_t ms)
{
    (void)ctx;
    (void)ms;
}

static int fail_bulk_out(void *ctx, uint8_t ep, const void *data, size_t len,
                         uint32_t timeout_ms)
{
    struct fail_transport *t = (struct fail_transport *)ctx;

    (void)timeout_ms;
    if (t == NULL || data == NULL || ep != XIT_EP_CMD_OUT) {
        return XIT_ERR_ARG;
    }
    if (len > (size_t)XIT_FRAME_MAX) {
        return XIT_ERR_LENGTH;
    }
    if (t->count < (size_t)FAIL_MAX_FRAMES) {
        (void)memcpy(&t->frame[t->count][0], data, len);
        t->len[t->count] = len;
        t->count++;
    }
    return XIT_OK;
}

/* Answers the transfer of the step just recorded: status 0 everywhere except at
 * `fail_step`, where the programmed non-zero status is returned. */
static int fail_bulk_in(void *ctx, uint8_t ep, void *data, size_t cap,
                        size_t *actual, uint32_t timeout_ms)
{
    struct fail_transport *t = (struct fail_transport *)ctx;
    uint8_t *out = (uint8_t *)data;
    uint8_t status = 0x00u;
    uint16_t cs;
    size_t total = XIT_FRAME_MIN; /* a response with no payload: 5 bytes */

    (void)timeout_ms;
    if (t == NULL || data == NULL || actual == NULL || ep != XIT_EP_CMD_IN) {
        return XIT_ERR_ARG;
    }
    if (t->count == 0u || cap < total) {
        return XIT_ERR_ARG;
    }
    *actual = 0u;
    if (t->count - 1u == t->fail_step) {
        status = t->status;
    }
    out[0] = (uint8_t)(total - 1u);
    out[1] = t->frame[t->count - 1u][XIT_OUT_OFF_SEQ]; /* echo the sequence */
    out[2] = status;
    cs = xit_checksum(out, total);
    out[3] = (uint8_t)(cs >> 8);
    out[4] = (uint8_t)(cs & 0xFFu);
    *actual = total;
    return XIT_OK;
}

static struct fail_transport g_fail;

TEST_CASE(startup_replay_aborts_at_the_failing_step)
{
    struct xit_device dev;
    const struct xit_startup_step *steps;
    size_t count = 0u;
    const uint8_t *frame;
    size_t len = 0u;

    steps = xit_startup_steps(&count);
    XIT_CHECK_INT(count, STARTUP_STEPS);
    XIT_CHECK_INT(FAIL_STEP < STARTUP_STEPS, 1);

    (void)memset(&g_fail, 0, sizeof(g_fail));
    g_fail.io.ctx = &g_fail;
    g_fail.io.open = fail_open;
    g_fail.io.close = fail_close;
    g_fail.io.bulk_out = fail_bulk_out;
    g_fail.io.bulk_in = fail_bulk_in;
    g_fail.io.delay_ms = fail_delay;
    g_fail.fail_step = FAIL_STEP;
    g_fail.status = FAIL_STATUS;
    XIT_CHECK_INT(xit_device_init(&dev, &g_fail.io, NULL), XIT_OK);

    XIT_CHECK_INT(xit_replay_startup(&dev, NULL), XIT_ERR_STATUS);

    /* The failing command itself was emitted (an OUT transfer precedes its IN
     * response); the next step was never emitted. */
    XIT_CHECK_INT(g_fail.count, FAIL_STEP + 1u);
    XIT_CHECK_INT(dev.commands, FAIL_STEP);
    XIT_CHECK_INT(dev.last_status, FAIL_STATUS);

    frame = (g_fail.count != 0u) ? &g_fail.frame[g_fail.count - 1u][0] : NULL;
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(frame[XIT_OUT_OFF_CMD], steps[FAIL_STEP].cmd);
        XIT_CHECK_MEM(&frame[XIT_OUT_OFF_ARGS], steps[FAIL_STEP].args,
                      (size_t)steps[FAIL_STEP].args_len);
        len = g_fail.len[g_fail.count - 1u];
        XIT_CHECK_INT(len, 6u + (size_t)steps[FAIL_STEP].args_len);
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
    }

    xit_device_fini(&dev);
}

TEST_CASE(startup_replay_rejects_null_device)
{
    XIT_CHECK(xit_startup_steps(NULL) != NULL);
    XIT_CHECK_INT(xit_replay_startup(NULL, NULL), XIT_ERR_ARG);
}

TEST_CASE(startup_last_delivery_is_step_163)
{
    static const uint8_t expected[16] = {
        0x5d, 0x8f, 0x61, 0xa3, 0xb3, 0x48, 0x26, 0xeb,
        0x47, 0xdc, 0x85, 0x6a, 0x66, 0xb9, 0xcf, 0xa8
    };
    const uint8_t *delivery = xit_replay_startup_last_delivery();

    XIT_CHECK(delivery != NULL);
    XIT_CHECK_MEM(delivery, expected, sizeof(expected));
}

TEST_MAIN_BEGIN()
    RUN(startup_table_shape);
    RUN(startup_replay_running_sequence_artifact_order);
    RUN(startup_replay_honours_delays);
    RUN(startup_replay_aborts_at_the_failing_step);
    RUN(startup_replay_rejects_null_device);
    RUN(startup_last_delivery_is_step_163);
    RUN(startup_fulldelay_table_shape);
    RUN(startup_fulldelay_replay_honours_the_uncapped_values);
    RUN(startup_fulldelay_sends_the_same_command_stream);
    RUN(startup_fulldelay_flag_clear_keeps_the_capped_profile);
    RUN(startup_response_log_reports_every_step);
    RUN(startup_fulldelay_response_log_reports_every_step);
    RUN(startup_response_log_empty_payload);
    RUN(startup_response_log_matches_scripted_payloads);
    RUN(startup_response_log_off_keeps_the_command_stream);
    RUN(startup_response_log_stops_at_the_failing_step);
    RUN(startup_e1b_apdu_substitutes_only_the_first_card_write);
    RUN(startup_e1b_apdu_flag_clear_is_byte_identical);
    RUN(startup_e1b_apdu_response_log_reports_every_step);
    RUN(startup_e3_apdu_t1_substitutes_only_the_first_nine_byte_card_write);
    RUN(startup_e3_apdu_t1_flag_clear_is_byte_identical);
    RUN(startup_e3_apdu_t1_response_log_reports_every_step);
    RUN(startup_e3_apdu_t1_and_e1b_are_independent);
    RUN(startup_e2x_d1_bs_substitutes_only_the_first_delivery);
    RUN(startup_e2x_d1_bs_flag_clear_is_byte_identical);
    RUN(startup_e2x_d1_bs_response_log_reports_every_step);
    RUN(startup_e2x_d1_bs_leaves_deliveries_outside_the_replay_alone);
    RUN(startup_e2x_d1_bs_and_e1b_e3a_are_independent);
TEST_MAIN_END()
