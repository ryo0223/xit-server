/* test_replay.c - exact replay of the captured init sequence and firmware upload.
 *
 * The replay is checked frame by frame against the fake transport: sequence bytes
 * must be the captured ones, every frame must be a valid frame, and the 186 block
 * writes must match the generated table by index and by payload.
 */
#include "test.h"

#include "xit/xit_commands.h"
#include "xit/xit_config.h"
#include "xit/xit_device.h"
#include "xit/xit_frame.h"
#include "xit/xit_protocol.h"
#include "xit/xit_replay.h"
#include "xit_fake.h"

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

TEST_CASE(full_init_replay_is_exact)
{
    const struct xit_init_step *steps;
    size_t step_count = 0;
    size_t frames;
    size_t i;
    size_t blocks_seen = 0;

    device_up();
    steps = xit_init_steps(&step_count);
    XIT_CHECK_INT(step_count, 408);

    XIT_CHECK_INT(xit_replay_init(&g_dev, NULL), XIT_OK);
    frames = xit_fake_out_count(&g_fake);
    XIT_CHECK_INT(frames, 408);

    for (i = 0; i < frames && i < step_count; i++) {
        const uint8_t *frame;
        size_t len = 0;

        frame = xit_fake_out_frame(&g_fake, i, &len);
        XIT_CHECK(frame != NULL);
        if (frame == NULL) {
            continue;
        }
        XIT_CHECK(xit_frame_length_ok(frame, len));
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
        /* Exact replay: the captured sequence byte and command code. */
        XIT_CHECK_INT(frame[3], steps[i].seq);
        XIT_CHECK_INT(frame[2], steps[i].cmd);
        XIT_CHECK_INT(len, steps[i].args_len + 6u);
        if (frame[2] == XIT_CMD_BLOCK_WR) {
            blocks_seen++;
        }
    }
    XIT_CHECK_INT(blocks_seen, 186);
    device_down();
}

TEST_CASE(firmware_blocks_match_the_table)
{
    const struct xit_fw_block *blocks;
    size_t count = 0;
    size_t i;

    device_up();
    blocks = xit_fw_blocks(&count);
    XIT_CHECK_INT(count, 186);

    XIT_CHECK_INT(xit_replay_firmware(&g_dev), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), count);

    for (i = 0; i < count; i++) {
        const uint8_t *frame;
        size_t len = 0;

        frame = xit_fake_out_frame(&g_fake, i, &len);
        XIT_CHECK(frame != NULL);
        if (frame == NULL) {
            continue;
        }
        XIT_CHECK_INT(frame[2], XIT_CMD_BLOCK_WR);
        XIT_CHECK_INT(frame[7], blocks[i].flag);
        XIT_CHECK_INT(frame[8], blocks[i].addr >> 8);
        XIT_CHECK_INT(frame[9], blocks[i].addr & 0xFF);
        XIT_CHECK_INT(len, 12u + blocks[i].len);
        XIT_CHECK_MEM(&frame[10], blocks[i].payload, blocks[i].len);
    }
    device_down();
}

TEST_CASE(init_table_frames_equal_firmware_table)
{
    const struct xit_fw_block *blocks;
    size_t count = 0;
    size_t i;

    device_up();
    blocks = xit_fw_blocks(&count);
    XIT_CHECK_INT(xit_replay_init(&g_dev, NULL), XIT_OK);

    /* The burst starts at step 74 (after the 74 pre-burst commands). */
    for (i = 0; i < count; i++) {
        const uint8_t *frame;
        size_t len = 0;

        frame = xit_fake_out_frame(&g_fake, 74 + i, &len);
        XIT_CHECK(frame != NULL);
        if (frame == NULL) {
            continue;
        }
        XIT_CHECK_INT(len, 12u + blocks[i].len);
        XIT_CHECK_INT(frame[7], blocks[i].flag);
        XIT_CHECK_INT(frame[8], blocks[i].addr >> 8);
        XIT_CHECK_INT(frame[9], blocks[i].addr & 0xFF);
        XIT_CHECK_MEM(&frame[10], blocks[i].payload, blocks[i].len);
    }
    device_down();
}

TEST_CASE(runtime_sequence_mode)
{
    device_up();
    {
        struct xit_replay_policy policy;

        policy.exact_seq = 0; /* reframe at runtime with the running sequence */
        policy.stop_on_error = 1;
        policy.use_delays = 0;
        policy.log_responses = 0; /* BRIEF-CCP6: init replay never reports */
        policy.startup_full_delays = 0; /* BRIEF-CCP6 E1: init replay ignores it */
        policy.e1b_apdu = 0; /* BRIEF-CCP6 E1b: init replay ignores it */
        policy.e3_apdu_t1 = 0; /* BRIEF-CCP6 E3a: init replay ignores it */
        policy.e2x_d1_bs = 0; /* BRIEF-CCP6 E2X: init replay ignores it */
        policy.live_conv = 0; /* BRIEF-CCP14: init replay ignores it */
        XIT_CHECK_INT(xit_replay_init(&g_dev, &policy), XIT_OK);
        XIT_CHECK_INT(xit_fake_out_count(&g_fake), 408);
        {
            size_t i;

            for (i = 0; i < xit_fake_out_count(&g_fake); i++) {
                const uint8_t *frame = xit_fake_out_frame(&g_fake, i, NULL);

                XIT_CHECK(frame != NULL);
                if (frame != NULL) {
                    XIT_CHECK_INT(frame[3], (uint8_t)i);
                }
            }
        }
    }
    device_down();
}

TEST_CASE(replay_stops_on_first_error)
{
    device_up();
    XIT_CHECK_INT(xit_fake_push_error(&g_fake, XIT_ERR_TIMEOUT), XIT_OK);
    XIT_CHECK_INT(xit_replay_init(&g_dev, NULL), XIT_ERR_TIMEOUT);
    /* Exact replay does not retry, so exactly one frame was sent. */
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 1);
    XIT_CHECK_INT(g_dev.retries, 0);
    device_down();
}

TEST_CASE(replay_honours_delays)
{
    struct xit_replay_policy policy;

    device_up();
    policy.exact_seq = 1;
    policy.stop_on_error = 1;
    policy.use_delays = 1;
    policy.log_responses = 0; /* BRIEF-CCP6: init replay never reports */
    policy.startup_full_delays = 0; /* BRIEF-CCP6 E1: init replay ignores it */
    policy.e1b_apdu = 0; /* BRIEF-CCP6 E1b: init replay ignores it */
    policy.e3_apdu_t1 = 0; /* BRIEF-CCP6 E3a: init replay ignores it */
    policy.e2x_d1_bs = 0; /* BRIEF-CCP6 E2X: init replay ignores it */
    policy.live_conv = 0; /* BRIEF-CCP14: init replay ignores it */
    XIT_CHECK_INT(xit_replay_init(&g_dev, &policy), XIT_OK);
    /* The trace starts at 0.0208 s and the first gap alone is 21 ms; with 408
     * steps the accumulated table delay must be well above zero. */
    XIT_CHECK(xit_fake_delay_total(&g_fake) > 20u);
    device_down();
}

TEST_MAIN_BEGIN()
    RUN(full_init_replay_is_exact);
    RUN(firmware_blocks_match_the_table);
    RUN(init_table_frames_equal_firmware_table);
    RUN(runtime_sequence_mode);
    RUN(replay_stops_on_first_error);
    RUN(replay_honours_delays);
TEST_MAIN_END()
