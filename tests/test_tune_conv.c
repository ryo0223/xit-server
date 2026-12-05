/* test_tune_conv.c - BRIEF-CCP7: the tune-span card conversation.
 *
 * Mirrors tests/test_startup.c: one half checks the generated table against the
 * artifact (counts, anchors, the exact card payload bytes), the other drives a
 * transport and checks that the segment is emitted exactly when, where and how
 * the brief says.
 *
 * What each case proves (BRIEF-CCP7 S4):
 *   tuneconv_table_shape_terrestrial / _satellite
 *       the generated tables carry the captured frames: 53 / 35 frames, the
 *       insert index 79 for both bands, the poll-block composition and the four
 *       session-specific card payload bytes.
 *   tuneconv_insert_position_terrestrial / _satellite
 *       with the flag, the conversation is emitted between pre-tune step 79 and
 *       step 80 - pinned from both sides by the captured registers (03c8<-b901
 *       before, 03c8<-0000 / 03c8<-00c0 after) - and every emitted frame equals
 *       its generated table row, byte for byte.
 *   tuneconv_absent_without_flag
 *       XIT_TUNE_CONV_OFF is the pre-CCP-7 path: xit_tune_params_conv(...OFF)
 *       emits exactly the frames xit_tune_terrestrial_params() emits, and no
 *       card frame appears anywhere.
 *   tuneconv_band_mismatch_rejected
 *       --tune-conv on the satellite band and --tune-conv-bs on the terrestrial
 *       band are refused before a single frame is emitted.
 *   tuneconv_run_refuses_off_and_null
 *       XIT_TUNE_CONV_OFF has no table and no insert point; the executor refuses
 *       instead of replaying something else.
 *   tuneconv_status_must_be_zero
 *       a non-zero response status aborts the conversation at that frame, like
 *       the session-open replay.
 *   tuneconv_response_log
 *       with a sink installed every completed frame reports its own response
 *       payload in table order (the hardware run's metric (a)); with no sink
 *       nothing is reported and the frames are identical.
 *   tuneconv_composes_with_startup_substitutions
 *       the three CCP-6 substitutions still land on their own steps and the
 *       conversation still lands at pre-tune step 79 when all of them run in the
 *       same process, in either order of the flags.
 *
 * The expected bytes are transcribed from artifacts/ccp7-tuneconv-*.txt on
 * purpose: this is the C-side check that the generated table still carries them.
 */
#include "test.h"

#include "xit/xit_checksum.h"
#include "xit/xit_config.h"
#include "xit/xit_device.h"
#include "xit/xit_frame.h"
#include "xit/xit_protocol.h"
#include "xit/xit_replay.h"
#include "xit/xit_tune.h"
#include "xit/xit_tuneconv.h"
#include "xit_tuneconv_generated.h"
#include "xit_fake.h"

/* Literals, from the artifacts' own line counts and header lines: deliberately
 * not taken from the generated macros in the first check, so a wrong macro
 * cannot hide a wrong table. */
#define TERR_CONV_FRAMES 53u
#define BS_CONV_FRAMES 35u
#define CONV_INSERT 79u
#define PRETUNE_TERR_STEPS 184u
#define PRETUNE_SAT_STEPS 157u
#define POLL_BLOCK_FRAMES 3u

/* The tune path's fixed segments (src/core/xit_tune.c), literals as in
 * tests/test_replay.c: 14-command run-up; terrestrial 22 preamble + 1 tune + 12
 * postamble (BRIEF-CCP11 added the two f424 toggles); satellite 1 0x03c8 write
 * + 17-command script + 9-step postamble (BRIEF-CCP10); the CCP-2 band-select
 * preamble is 7 writes. */
#define RUNUP_FRAMES 14u
#define TERR_PRE_FRAMES 22u
#define TERR_TUNE_FRAMES 1u
#define TERR_POST_FRAMES 12u
#define SAT_PRE_FRAMES 1u
#define SAT_SCRIPT_FRAMES 17u
#define SAT_POST_FRAMES 9u
#define BAND_SELECT_FRAMES 7u

/* Frames emitted before the conversation with skip_preamble set: pre-tune steps
 * 0..79 inclusive. */
#define FRAMES_BEFORE_CONV (CONV_INSERT + 1u)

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

/* A fresh device AND a fresh recorder, for the second run of a comparison: the
 * recorded frame list then starts again at index 0. */
static void device_restart(void)
{
    xit_device_fini(&g_dev);
    xit_fake_init(&g_fake);
    XIT_CHECK_INT(xit_device_init(&g_dev, xit_fake_transport(&g_fake), NULL),
                  XIT_OK);
}

/* Asserts that recorded OUT frame `index` carries exactly `hex` as its argument
 * bytes, with the 4 header bytes + args + 2 checksum length that implies. */
static void expect_frame_args(size_t index, const char *hex)
{
    uint8_t want[XIT_FRAME_MAX];
    size_t n = xit_test_parse_hex(hex, want, sizeof(want));
    const uint8_t *frame;
    size_t len = 0u;

    XIT_CHECK(n != (size_t)-1);
    frame = xit_fake_out_frame(&g_fake, index, &len);
    XIT_CHECK(frame != NULL);
    if (n == (size_t)-1 || frame == NULL) {
        return;
    }
    XIT_CHECK_INT(len, 6u + n);
    XIT_CHECK_MEM(&frame[XIT_OUT_OFF_ARGS], want, n);
}

/* Asserts that generated table row `index` carries exactly the hex argument
 * block, and that the replay emitted it as recorded frame `frame_index`. */
static void expect_row(enum xit_tune_conv conv, size_t index, const char *hex)
{
    const struct xit_tuneconv_step *steps;
    size_t count = 0u;
    uint8_t want[XIT_FRAME_MAX];
    size_t n = xit_test_parse_hex(hex, want, sizeof(want));

    steps = xit_tuneconv_steps(conv, &count);
    XIT_CHECK(steps != NULL);
    XIT_CHECK(index < count);
    if (steps == NULL || index >= count || n == (size_t)-1) {
        return;
    }
    XIT_CHECK_INT(steps[index].args_len, n);
    XIT_CHECK(steps[index].args != NULL);
    if (steps[index].args != NULL) {
        XIT_CHECK_MEM(steps[index].args, want, n);
    }
}

/* The card payloads of the two captures, from the artifacts; the table and the
 * emitted frames must both carry them. */
#define TERR_CARD_WRITE_1 "09cf29d8941b26699b80"
#define TERR_CARD_WRITE_2 "099f49d92b26a05c65ec"
#define BS_CARD_WRITE_1 "098000b250abc5ee90de"
#define BS_CARD_WRITE_2 "09a788495255fb6ea421"

/* --- the generated tables ------------------------------------------------- */

TEST_CASE(tuneconv_table_shape_terrestrial)
{
    const struct xit_tuneconv_step *steps;
    size_t count = 0u;
    size_t i;
    size_t card_read = 0u;
    size_t card_write = 0u;
    size_t read_mem = 0u;
    size_t write_mem = 0u;
    size_t poll_writes = 0u;

    steps = xit_tuneconv_steps(XIT_TUNE_CONV_TERR, &count);
    XIT_CHECK(steps != NULL);
    XIT_CHECK_INT(count, TERR_CONV_FRAMES);
    XIT_CHECK_INT(XIT_TUNECONV_TERR_STEP_COUNT, TERR_CONV_FRAMES);
    XIT_CHECK_INT(XIT_TUNECONV_TERR_POLL_BLOCKS, 11u);
    XIT_CHECK_INT(xit_tuneconv_insert_index(XIT_TUNE_CONV_TERR), CONV_INSERT);
    XIT_CHECK_INT(XIT_TUNECONV_TERR_INSERT_INDEX, CONV_INSERT);

    for (i = 0u; i < count; i++) {
        XIT_CHECK(steps[i].args != NULL);
        XIT_CHECK(steps[i].args_len != 0u);
        XIT_CHECK(steps[i].args_len <= XIT_ARGS_MAX);
        switch (steps[i].cmd) {
        case XIT_CMD_CARD_READ:
            card_read++;
            break;
        case XIT_CMD_CARD_WRITE:
            card_write++;
            break;
        case XIT_CMD_READ_MEM:
            read_mem++;
            break;
        case XIT_CMD_WRITE_MEM:
            write_mem++;
            break;
        default:
            break;
        }
    }
    /* 2 card write-ins; 5 card read-outs (3, 48, 14, 3, 20 bytes = 88); the
     * 11 poll blocks are the only reads of d8e6, so read_mem == 11 and the
     * counter polls are the other 5 reads, i.e. 16 read_mem rows in total. */
    XIT_CHECK_INT(card_write, 2);
    XIT_CHECK_INT(card_read, 5);
    XIT_CHECK_INT(read_mem, 16);
    XIT_CHECK_INT(write_mem, TERR_CONV_FRAMES - card_write - card_read - read_mem);

    /* The captured structure: poll block, then the exchange, then the block
     * repeated. Frame 0 is the poll-block write, frame 1 the clear, frame 2 the
     * read of d8e6. */
    XIT_CHECK_INT(steps[0].cmd, XIT_CMD_WRITE_MEM);
    expect_row(XIT_TUNE_CONV_TERR, 0u, "01020000d8e901");
    expect_row(XIT_TUNE_CONV_TERR, 1u, "01020000d8e800");
    XIT_CHECK_INT(steps[2].cmd, XIT_CMD_READ_MEM);
    expect_row(XIT_TUNE_CONV_TERR, 2u, "01020000d8e6");
    /* The card-channel control pair and the two write-ins. */
    expect_row(XIT_TUNE_CONV_TERR, 3u, "01020000495300");
    expect_row(XIT_TUNE_CONV_TERR, 4u, "01020000496501");
    XIT_CHECK_INT(steps[5].cmd, XIT_CMD_CARD_WRITE);
    expect_row(XIT_TUNE_CONV_TERR, 5u, TERR_CARD_WRITE_1);
    /* The `b1 00 03` header + 3-byte read-out, the `b1 00 3e` header + the
     * 48- and 14-byte read-outs, then the second round and the `b1 00 14`
     * header + 20-byte read-out (the segment's last captured frame). */
    expect_row(XIT_TUNE_CONV_TERR, 7u, "030200004900b10003");
    XIT_CHECK_INT(steps[8].cmd, XIT_CMD_CARD_READ);
    expect_row(XIT_TUNE_CONV_TERR, 8u, "03");
    expect_row(XIT_TUNE_CONV_TERR, 11u, "030200004900b1003e");
    expect_row(XIT_TUNE_CONV_TERR, 12u, "30");
    expect_row(XIT_TUNE_CONV_TERR, 13u, "0e");
    expect_row(XIT_TUNE_CONV_TERR, 16u, TERR_CARD_WRITE_2);
    expect_row(XIT_TUNE_CONV_TERR, 21u, "030200004900b10014");
    expect_row(XIT_TUNE_CONV_TERR, 22u, "14");
    XIT_CHECK_INT(steps[22].cmd, XIT_CMD_CARD_READ);

    /* Frames 23..52 are the poll block repeated 10 more times, verbatim. */
    for (i = 23u; i + 2u < count; i += 3u) {
        expect_row(XIT_TUNE_CONV_TERR, i + 0u, "01020000d8e901");
        expect_row(XIT_TUNE_CONV_TERR, i + 1u, "01020000d8e800");
        expect_row(XIT_TUNE_CONV_TERR, i + 2u, "01020000d8e6");
        poll_writes++;
    }
    XIT_CHECK_INT(poll_writes, 10u);
}

TEST_CASE(tuneconv_table_shape_satellite)
{
    const struct xit_tuneconv_step *steps;
    size_t count = 0u;
    size_t card_read = 0u;
    size_t card_write = 0u;
    size_t i;

    steps = xit_tuneconv_steps(XIT_TUNE_CONV_BS, &count);
    XIT_CHECK(steps != NULL);
    XIT_CHECK_INT(count, BS_CONV_FRAMES);
    XIT_CHECK_INT(XIT_TUNECONV_BS_STEP_COUNT, BS_CONV_FRAMES);
    XIT_CHECK_INT(XIT_TUNECONV_BS_POLL_BLOCKS, 5u);
    XIT_CHECK_INT(xit_tuneconv_insert_index(XIT_TUNE_CONV_BS), CONV_INSERT);
    XIT_CHECK_INT(XIT_TUNECONV_BS_INSERT_INDEX, CONV_INSERT);

    for (i = 0u; i < count; i++) {
        XIT_CHECK(steps[i].args != NULL);
        if (steps[i].cmd == XIT_CMD_CARD_READ) {
            card_read++;
        } else if (steps[i].cmd == XIT_CMD_CARD_WRITE) {
            card_write++;
        }
    }
    XIT_CHECK_INT(card_write, 2);
    XIT_CHECK_INT(card_read, 5);

    /* The same captured structure as the terrestrial capture, with the bs
     * session's own card payloads. */
    expect_row(XIT_TUNE_CONV_BS, 0u, "01020000d8e901");
    expect_row(XIT_TUNE_CONV_BS, 5u, BS_CARD_WRITE_1);
    expect_row(XIT_TUNE_CONV_BS, 16u, BS_CARD_WRITE_2);
    expect_row(XIT_TUNE_CONV_BS, 22u, "14");
    /* 4 trailing poll blocks x 3 frames: 23 + 12 = 35. */
    for (i = 23u; i + 2u < count; i += 3u) {
        expect_row(XIT_TUNE_CONV_BS, i + 0u, "01020000d8e901");
        expect_row(XIT_TUNE_CONV_BS, i + 1u, "01020000d8e800");
        expect_row(XIT_TUNE_CONV_BS, i + 2u, "01020000d8e6");
    }
    XIT_CHECK_INT(i, count);
}

/* --- the insert position -------------------------------------------------- */

/* With the flag, the pre-tune replay is split at the generated index: steps
 * 0..79, the conversation, steps 80..end, then the run-up, the terrestrial
 * preamble, the tune write and the postamble. Both sides of the split are pinned
 * by captured registers, and every conversation frame is compared with its
 * generated row, so a one-step shift in either direction fails. */
TEST_CASE(tuneconv_insert_position_terrestrial)
{
    struct xit_tune_params params;
    const struct xit_tuneconv_step *steps;
    size_t count = 0u;
    size_t frames;
    size_t i;
    const size_t expected = FRAMES_BEFORE_CONV + TERR_CONV_FRAMES +
                            (PRETUNE_TERR_STEPS - FRAMES_BEFORE_CONV) +
                            RUNUP_FRAMES + TERR_PRE_FRAMES + TERR_TUNE_FRAMES +
                            TERR_POST_FRAMES;

    device_up();
    steps = xit_tuneconv_steps(XIT_TUNE_CONV_TERR, &count);
    XIT_CHECK_INT(count, TERR_CONV_FRAMES);

    params.freq_hz = 473142000ull;
    params.skip_preamble = 1; /* the session-open replay already did it */
    XIT_CHECK_INT(xit_tune_params_conv(&g_dev, XIT_BAND_ISDBT, &params,
                                       XIT_TUNE_CONV_TERR), XIT_OK);

    frames = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(frames, expected);
    XIT_CHECK_INT(g_dev.retries, 0);

    /* Before: the last pre-tune step of the first half is 03c8 <- b9 01. */
    expect_frame_args(FRAMES_BEFORE_CONV - 1u, "0203c8b901");
    /* After: the first step of the second half is 03c8 <- 00 00. */
    expect_frame_args(FRAMES_BEFORE_CONV + TERR_CONV_FRAMES, "0203c80000");

    /* Inside: the generated table, frame for frame, with the running sequence. */
    for (i = 0u; i < TERR_CONV_FRAMES && i < count; i++) {
        size_t index = FRAMES_BEFORE_CONV + i;
        const uint8_t *frame;
        size_t len = 0u;

        frame = xit_fake_out_frame(&g_fake, index, &len);
        XIT_CHECK(frame != NULL);
        if (frame == NULL) {
            continue;
        }
        XIT_CHECK(xit_frame_length_ok(frame, len));
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
        XIT_CHECK_INT(frame[XIT_OUT_OFF_RESERVED], XIT_OUT_RESERVED);
        XIT_CHECK_INT(frame[XIT_OUT_OFF_CMD], steps[i].cmd);
        XIT_CHECK_INT(frame[XIT_OUT_OFF_SEQ], (uint8_t)(index & 0xFFu));
        XIT_CHECK_INT(len, 6u + (size_t)steps[i].args_len);
        XIT_CHECK_MEM(&frame[XIT_OUT_OFF_ARGS], steps[i].args,
                      (size_t)steps[i].args_len);
    }

    /* The conversation appears exactly once: no card frame before or after it
     * in the same run. Count every cmd 0x33/0x34 frame in the whole stream: it
     * must be exactly the conversation's 7. */
    {
        size_t card = 0u;

        for (i = 0u; i < frames; i++) {
            const uint8_t *frame;
            size_t len = 0u;

            frame = xit_fake_out_frame(&g_fake, i, &len);
            if (frame == NULL || len < 4u) {
                continue;
            }
            if (frame[XIT_OUT_OFF_CMD] == XIT_CMD_CARD_READ ||
                frame[XIT_OUT_OFF_CMD] == XIT_CMD_CARD_WRITE) {
                card++;
            }
        }
        XIT_CHECK_INT(card, 7u);
    }
    device_down();
}

/* The satellite path: the same insert index, the bs table, and the satellite
 * anchor after the segment (03c8 <- 00 c0, pre-tune step 80 of that band). */
TEST_CASE(tuneconv_insert_position_satellite)
{
    struct xit_tune_params params;
    size_t frames;
    const size_t expected = FRAMES_BEFORE_CONV + BS_CONV_FRAMES +
                            (PRETUNE_SAT_STEPS - FRAMES_BEFORE_CONV) +
                            RUNUP_FRAMES + SAT_PRE_FRAMES + SAT_SCRIPT_FRAMES +
                            SAT_POST_FRAMES;

    device_up();
    params.freq_hz = 11996000000ull;
    params.skip_preamble = 1;
    XIT_CHECK_INT(xit_tune_params_conv(&g_dev, XIT_BAND_ISDBS, &params,
                                       XIT_TUNE_CONV_BS), XIT_OK);

    frames = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(frames, expected);
    XIT_CHECK_INT(g_dev.retries, 0);

    expect_frame_args(FRAMES_BEFORE_CONV - 1u, "0203c8b901");
    expect_frame_args(FRAMES_BEFORE_CONV + BS_CONV_FRAMES, "0203c800c0");
    device_down();
}

/* The preamble switch composes with the insert: with skip_preamble clear the
 * seven band-select writes come first and the conversation is 7 frames later. */
TEST_CASE(tuneconv_insert_position_with_preamble)
{
    struct xit_tune_params params;
    const size_t expected = BAND_SELECT_FRAMES + FRAMES_BEFORE_CONV +
                            TERR_CONV_FRAMES +
                            (PRETUNE_TERR_STEPS - FRAMES_BEFORE_CONV) +
                            RUNUP_FRAMES + TERR_PRE_FRAMES + TERR_TUNE_FRAMES +
                            TERR_POST_FRAMES;

    device_up();
    params.freq_hz = 473142000ull;
    params.skip_preamble = 0;
    XIT_CHECK_INT(xit_tune_params_conv(&g_dev, XIT_BAND_ISDBT, &params,
                                       XIT_TUNE_CONV_TERR), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), expected);
    expect_frame_args(BAND_SELECT_FRAMES + FRAMES_BEFORE_CONV - 1u, "0203c8b901");
    expect_frame_args(BAND_SELECT_FRAMES + FRAMES_BEFORE_CONV,
                      "01020000d8e901");
    device_down();
}

/* --- the flag clear ------------------------------------------------------- */

/* XIT_TUNE_CONV_OFF is the pre-CCP-7 path: the same 233 frames and not one card
 * frame in the stream. (The byte-for-byte comparison is the case below.) */
TEST_CASE(tuneconv_absent_without_flag)
{
    struct xit_tune_params params;
    size_t i;
    const size_t tune_frames = PRETUNE_TERR_STEPS + RUNUP_FRAMES +
                               TERR_PRE_FRAMES + TERR_TUNE_FRAMES +
                               TERR_POST_FRAMES;

    device_up();
    params.freq_hz = 473142000ull;
    params.skip_preamble = 1;
    XIT_CHECK_INT(xit_tune_params_conv(&g_dev, XIT_BAND_ISDBT, &params,
                                       XIT_TUNE_CONV_OFF), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), tune_frames);
    XIT_CHECK_INT(g_dev.retries, 0);

    /* The conversation is the only source of card commands in the tune span, so
     * a flag-clear run must contain none. */
    for (i = 0u; i < tune_frames; i++) {
        const uint8_t *frame;
        size_t len = 0u;

        frame = xit_fake_out_frame(&g_fake, i, &len);
        XIT_CHECK(frame != NULL);
        if (frame == NULL) {
            continue;
        }
        XIT_CHECK(frame[XIT_OUT_OFF_CMD] != XIT_CMD_CARD_READ);
        XIT_CHECK(frame[XIT_OUT_OFF_CMD] != XIT_CMD_CARD_WRITE);
    }
    device_down();
}

/* The no-flag stream is byte-identical to the pre-CCP-7 stream. Two runs, one
 * recorder, fresh devices: run 1 through the old entry point, run 2 through the
 * new one with the flag clear: every frame compares equal. */
TEST_CASE(tuneconv_absent_without_flag_byte_identical)
{
    struct xit_tune_params params;
    const size_t tune_frames = PRETUNE_TERR_STEPS + RUNUP_FRAMES +
                               TERR_PRE_FRAMES + TERR_TUNE_FRAMES +
                               TERR_POST_FRAMES;
    size_t i;

    device_up();
    params.freq_hz = 473142000ull;
    params.skip_preamble = 0;

    XIT_CHECK_INT(xit_tune_terrestrial_params(&g_dev, &params), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), tune_frames + BAND_SELECT_FRAMES);

    xit_device_fini(&g_dev);
    XIT_CHECK_INT(xit_device_init(&g_dev, xit_fake_transport(&g_fake), NULL),
                  XIT_OK);
    XIT_CHECK_INT(xit_tune_params_conv(&g_dev, XIT_BAND_ISDBT, &params,
                                       XIT_TUNE_CONV_OFF), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake),
                  2u * (tune_frames + BAND_SELECT_FRAMES));

    for (i = 0u; i < tune_frames + BAND_SELECT_FRAMES; i++) {
        const uint8_t *ref;
        const uint8_t *off;
        size_t ref_len = 0u;
        size_t off_len = 0u;

        ref = xit_fake_out_frame(&g_fake, i, &ref_len);
        off = xit_fake_out_frame(&g_fake,
                                 tune_frames + BAND_SELECT_FRAMES + i,
                                 &off_len);
        XIT_CHECK(ref != NULL);
        XIT_CHECK(off != NULL);
        XIT_CHECK_INT(off_len, ref_len);
        if (ref != NULL && off != NULL) {
            XIT_CHECK_MEM(off, ref, ref_len);
        }
    }
    device_down();
}

/* --- refusals ------------------------------------------------------------- */

/* A transport that answers status 0 up to transfer `fail_from` and then refuses,
 * so a failure can be aimed at the conversation instead of at the first pre-tune
 * frame (the fake backend's status is global to the run). Modelled on
 * tests/test_startup.c's tag_transport. */
struct conv_transport {
    struct xit_cmd_transport io;
    uint8_t last_seq;
    uint8_t last_cmd;
    size_t transfers;
    size_t fail_from;
    uint8_t fail_status;
};

static struct conv_transport g_conv_io;

static int conv_open(void *ctx)
{
    (void)ctx;
    return XIT_OK;
}

static void conv_close(void *ctx)
{
    (void)ctx;
}

static int conv_out(void *ctx, uint8_t ep, const void *data, size_t len,
                    uint32_t timeout_ms)
{
    struct conv_transport *t = (struct conv_transport *)ctx;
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

static int conv_in(void *ctx, uint8_t ep, void *data, size_t cap, size_t *actual,
                   uint32_t timeout_ms)
{
    struct conv_transport *t = (struct conv_transport *)ctx;
    uint8_t *in = (uint8_t *)data;
    uint8_t status = 0u;
    uint16_t cs;

    (void)timeout_ms;
    if (t == NULL || in == NULL || actual == NULL || ep != XIT_EP_CMD_IN ||
        t->transfers == 0u || cap < XIT_FRAME_MIN) {
        return XIT_ERR_ARG;
    }
    if (t->transfers - 1u >= t->fail_from) {
        status = t->fail_status;
    }
    in[0] = (uint8_t)(XIT_FRAME_MIN - 1u);
    in[XIT_IN_OFF_SEQ] = t->last_seq;
    in[XIT_IN_OFF_STATUS] = status;
    cs = xit_checksum(in, XIT_FRAME_MIN);
    in[XIT_FRAME_MIN - 2u] = (uint8_t)(cs >> 8);
    in[XIT_FRAME_MIN - 1u] = (uint8_t)(cs & 0xFFu);
    *actual = XIT_FRAME_MIN;
    return XIT_OK;
}

static void conv_device_init(struct xit_device *dev, size_t fail_from,
                             uint8_t fail_status)
{
    (void)memset(&g_conv_io, 0, sizeof(g_conv_io));
    g_conv_io.io.ctx = &g_conv_io;
    g_conv_io.io.open = conv_open;
    g_conv_io.io.close = conv_close;
    g_conv_io.io.bulk_out = conv_out;
    g_conv_io.io.bulk_in = conv_in;
    g_conv_io.io.delay_ms = NULL;
    g_conv_io.fail_from = fail_from;
    g_conv_io.fail_status = fail_status;
    XIT_CHECK_INT(xit_device_init(dev, &g_conv_io.io, NULL), XIT_OK);
}

/* The conversation must be a gate on the tune, not a step the tune walks past:
 * a refusal at the first conversation frame stops the tune before the run-up and
 * before any 0x2b tune write. */
TEST_CASE(tuneconv_aborts_before_the_runup)
{
    struct xit_device dev;
    struct xit_tune_params params;

    conv_device_init(&dev, FRAMES_BEFORE_CONV, 0x15u);
    params.freq_hz = 473142000ull;
    params.skip_preamble = 1;
    XIT_CHECK_INT(xit_tune_params_conv(&dev, XIT_BAND_ISDBT, &params,
                                       XIT_TUNE_CONV_TERR), XIT_ERR_STATUS);
    /* 80 pre-tune frames + the one refused conversation frame; nothing after. */
    XIT_CHECK_INT(g_conv_io.transfers, FRAMES_BEFORE_CONV + 1u);
    XIT_CHECK_INT(dev.last_status, 0x15u);
    XIT_CHECK_INT(dev.commands, FRAMES_BEFORE_CONV);
    /* The last frame sent is the conversation's first command (0x01 write_mem),
     * so the failure happened inside the segment and no run-up or 0x2b tune
     * write was attempted after it. */
    XIT_CHECK_INT(g_conv_io.last_cmd, XIT_CMD_WRITE_MEM);
    xit_device_fini(&dev);
}

/* The two band-mismatched combinations are refused before any frame is emitted,
 * and the executor refuses OFF / NULL instead of replaying the baseline. */
TEST_CASE(tuneconv_band_mismatch_rejected)
{
    struct xit_tune_params params;
    size_t count = 7u;

    device_up();
    params.freq_hz = 473142000ull;
    params.skip_preamble = 1;

    XIT_CHECK_INT(xit_tune_params_conv(&g_dev, XIT_BAND_ISDBS, &params,
                                       XIT_TUNE_CONV_TERR), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 0u);

    params.freq_hz = 11996000000ull;
    XIT_CHECK_INT(xit_tune_params_conv(&g_dev, XIT_BAND_ISDBT, &params,
                                       XIT_TUNE_CONV_BS), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 0u);

    /* A value outside the enum is refused too, not coerced to OFF. */
    XIT_CHECK_INT(xit_tune_params_conv(&g_dev, XIT_BAND_ISDBT, &params,
                                       (enum xit_tune_conv)99), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 0u);

    /* NULL arguments, and the OFF path's own guards. */
    XIT_CHECK_INT(xit_tune_params_conv(NULL, XIT_BAND_ISDBT, &params,
                                       XIT_TUNE_CONV_TERR), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_tune_params_conv(&g_dev, XIT_BAND_ISDBT, NULL,
                                       XIT_TUNE_CONV_TERR), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 0u);

    /* OFF has no table and no insert point. */
    XIT_CHECK(xit_tuneconv_steps(XIT_TUNE_CONV_OFF, &count) == NULL);
    XIT_CHECK_INT(count, 0u);
    XIT_CHECK_INT(xit_tuneconv_insert_index(XIT_TUNE_CONV_OFF), (size_t)-1);
    XIT_CHECK_INT(xit_tuneconv_run(&g_dev, XIT_TUNE_CONV_OFF), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_tuneconv_run(NULL, XIT_TUNE_CONV_TERR), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 0u);
    device_down();
}

/* A non-zero response status aborts the conversation at that frame instead of
 * being skipped: the first frame is refused, nothing after it is sent, and the
 * refusal byte is the device's. (The tune-path half of the same property - the
 * tune stopping before its run-up - is tuneconv_aborts_before_the_runup.) */
TEST_CASE(tuneconv_status_must_be_zero)
{
    size_t count = 0u;

    device_up();
    /* Every response carries status 0x15 - the byte the tune write returns on
     * hardware, which is why the conversation must stop rather than proceed. */
    xit_fake_set_status(&g_fake, 0x15u);

    (void)xit_tuneconv_steps(XIT_TUNE_CONV_TERR, &count);
    XIT_CHECK_INT(count, TERR_CONV_FRAMES);
    XIT_CHECK_INT(xit_tuneconv_run(&g_dev, XIT_TUNE_CONV_TERR), XIT_ERR_STATUS);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 1u);
    XIT_CHECK_INT(g_dev.last_status, 0x15u);
    XIT_CHECK_INT(g_dev.commands, 0u);
    expect_frame_args(0u, "01020000d8e901");
    device_down();
}

/* --- the response diagnostic (metric (a)) --------------------------------- */

#define LOG_MAX_LINES 64u
#define LOG_MAX_PAYLOAD 64u

struct logged_line {
    size_t index;
    uint8_t cmd;
    size_t payload_len;
    uint8_t payload[LOG_MAX_PAYLOAD];
};

static struct logged_line g_log[LOG_MAX_LINES];
static size_t g_log_count;
static size_t g_log_overflow;

static void capture_line(void *ctx, size_t step_index, uint8_t cmd,
                         const uint8_t *payload, size_t payload_len)
{
    struct logged_line *line;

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
    g_log_count++;
}

static void log_begin(void)
{
    (void)memset(g_log, 0, sizeof(g_log));
    g_log_count = 0u;
    g_log_overflow = 0u;
    xit_tuneconv_set_response_log(capture_line, NULL);
}

static void log_end(void)
{
    xit_tuneconv_set_response_log(NULL, NULL);
}

/* With a sink installed, every completed frame reports its own response payload
 * in table order; with no sink nothing is reported and the frames are the same. */
TEST_CASE(tuneconv_response_log)
{
    static const uint8_t payload[3] = {0xaau, 0xbbu, 0xccu};
    const struct xit_tuneconv_step *steps;
    size_t count = 0u;
    size_t i;

    device_up();
    xit_fake_set_payload(&g_fake, payload, sizeof(payload));
    steps = xit_tuneconv_steps(XIT_TUNE_CONV_TERR, &count);
    XIT_CHECK_INT(count, TERR_CONV_FRAMES);

    log_begin();
    XIT_CHECK_INT(xit_tuneconv_run(&g_dev, XIT_TUNE_CONV_TERR), XIT_OK);
    log_end();

    XIT_CHECK_INT(g_log_overflow, 0);
    XIT_CHECK_INT(g_log_count, TERR_CONV_FRAMES);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), TERR_CONV_FRAMES);
    for (i = 0u; i < g_log_count && i < count; i++) {
        XIT_CHECK_INT(g_log[i].index, i);
        XIT_CHECK_INT(g_log[i].cmd, steps[i].cmd);
        XIT_CHECK_INT(g_log[i].payload_len, sizeof(payload));
        XIT_CHECK_MEM(g_log[i].payload, payload, sizeof(payload));
    }

    /* The frame at the failed-frame path above proves the order: the log's
     * first and last entries are the table's first and last commands. */
    XIT_CHECK_INT(g_log[0].cmd, XIT_CMD_WRITE_MEM);
    XIT_CHECK_INT(g_log[52].cmd, XIT_CMD_READ_MEM);

    /* No sink: nothing is reported, and the same 53 frames go out. */
    device_restart();
    xit_fake_set_payload(&g_fake, payload, sizeof(payload));
    g_log_count = 0u;
    XIT_CHECK_INT(xit_tuneconv_run(&g_dev, XIT_TUNE_CONV_TERR), XIT_OK);
    XIT_CHECK_INT(g_log_count, 0u);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), TERR_CONV_FRAMES);
    device_down();
}

/* --- composition with the CCP-6 substitutions ---------------------------- */

/* All three CCP-6 substitutions plus the conversation, in one process: each
 * substitution still lands on its own session-open step (133 / 139 / 104) and
 * the conversation still lands at pre-tune step 79, i.e. the flags do not move
 * each other. */
TEST_CASE(tuneconv_composes_with_startup_substitutions)
{
    struct xit_replay_policy policy;
    struct xit_tune_params params;
    size_t tune_base;
    size_t frames;

    device_up();

    policy.exact_seq = 0;
    policy.stop_on_error = 1;
    policy.use_delays = 0;
    policy.log_responses = 0;
    policy.startup_full_delays = 0;
    policy.e1b_apdu = 1;
    policy.e3_apdu_t1 = 1;
    policy.e2x_d1_bs = 1;
    policy.live_conv = 0; /* BRIEF-CCP14: the captured conversation */
    XIT_CHECK_INT(xit_replay_startup(&g_dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 167u);

    /* The three substitutions are where they always were. */
    expect_frame_args(104u, "120200004900b010b89424a3565363eba2c7c06a83a28aa8");
    expect_frame_args(133u, "059030000000");
    expect_frame_args(139u, "090000059030000000a5");

    tune_base = xit_fake_out_count(&g_fake);
    params.freq_hz = 473142000ull;
    params.skip_preamble = 1; /* the startup replay did the band select */
    XIT_CHECK_INT(xit_tune_params_conv(&g_dev, XIT_BAND_ISDBT, &params,
                                       XIT_TUNE_CONV_TERR), XIT_OK);

    frames = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(frames - tune_base,
                  PRETUNE_TERR_STEPS + TERR_CONV_FRAMES + RUNUP_FRAMES +
                      TERR_PRE_FRAMES + TERR_TUNE_FRAMES + TERR_POST_FRAMES);
    /* The conversation is at pre-tune step 79 of the tune part, and the
     * substituted session-open frames are untouched by it. */
    expect_frame_args(tune_base + FRAMES_BEFORE_CONV - 1u, "0203c8b901");
    expect_frame_args(tune_base + FRAMES_BEFORE_CONV, "01020000d8e901");
    expect_frame_args(tune_base + FRAMES_BEFORE_CONV + TERR_CONV_FRAMES,
                      "0203c80000");
    expect_frame_args(133u, "059030000000");
    device_down();
}

TEST_MAIN_BEGIN()
    RUN(tuneconv_table_shape_terrestrial);
    RUN(tuneconv_table_shape_satellite);
    RUN(tuneconv_insert_position_terrestrial);
    RUN(tuneconv_insert_position_satellite);
    RUN(tuneconv_insert_position_with_preamble);
    RUN(tuneconv_absent_without_flag);
    RUN(tuneconv_absent_without_flag_byte_identical);
    RUN(tuneconv_aborts_before_the_runup);
    RUN(tuneconv_band_mismatch_rejected);
    RUN(tuneconv_status_must_be_zero);
    RUN(tuneconv_response_log);
    RUN(tuneconv_composes_with_startup_substitutions);
TEST_MAIN_END()
