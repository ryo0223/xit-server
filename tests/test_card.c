/* test_card.c - raw opaque card channel: length semantics only.
 *
 * There is deliberately nothing here about APDU, T=1, NAD, PCB or keys: the core
 * must not invent a card protocol (REVIEW-ARCH section 4.6, IMPLEMENTATION-NOTES 5).
 */
#include "test.h"

#include "xit/xit_card.h"
#include "xit/xit_commands.h"
#include "xit/xit_config.h"
#include "xit/xit_frame.h"
#include "xit/xit_protocol.h"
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

TEST_CASE(read_reports_and_copies_payload)
{
    static const uint8_t reply[13] = {0xf4, 0x6f, 0x4e, 0xa8, 0x8f, 0x9e, 0x0c,
                                      0xa0, 0x89, 0xb6, 0x73, 0x63, 0x48};
    uint8_t buf[32];
    size_t n = 13;
    const uint8_t *frame;
    size_t len = 0;

    device_up();
    xit_fake_set_payload(&g_fake, reply, sizeof(reply));
    XIT_CHECK_INT(xit_card_read(&g_dev, buf, sizeof(buf), &n), XIT_OK);
    XIT_CHECK_INT(n, 13);
    XIT_CHECK_MEM(buf, reply, 13);

    /* The request carries exactly one argument byte: the requested length. */
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 1);
    frame = xit_fake_out_frame(&g_fake, 0, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 7); /* 4 header + 1 n + 2 checksum */
        XIT_CHECK_INT(frame[2], XIT_CMD_CARD_READ);
        XIT_CHECK_INT(frame[4], 13);
    }
    device_down();
}

TEST_CASE(read_handles_a_longer_reply)
{
    /* The BS capture shows one 13-request / 14-response exchange [V1 2.1]: the
     * reply length is reported, never assumed equal to the request. */
    uint8_t reply[14];
    uint8_t buf[16];
    size_t n = 13;
    size_t i;

    for (i = 0; i < sizeof(reply); i++) {
        reply[i] = (uint8_t)(0x30u + i);
    }
    reply[0] = 0x03; /* the unexplained leading byte stays opaque data */

    device_up();
    xit_fake_set_payload(&g_fake, reply, sizeof(reply));
    XIT_CHECK_INT(xit_card_read(&g_dev, buf, sizeof(buf), &n), XIT_OK);
    XIT_CHECK_INT(n, 14);
    XIT_CHECK_INT(buf[0], 0x03);
    XIT_CHECK_MEM(buf, reply, sizeof(reply));
    device_down();
}

TEST_CASE(read_reports_space_when_the_reply_is_too_long)
{
    uint8_t reply[14];
    uint8_t buf[13];
    size_t n = 13;
    size_t i;

    for (i = 0; i < sizeof(reply); i++) {
        reply[i] = 0x5a;
    }
    device_up();
    xit_fake_set_payload(&g_fake, reply, sizeof(reply));
    XIT_CHECK_INT(xit_card_read(&g_dev, buf, sizeof(buf), &n), XIT_ERR_SPACE);
    XIT_CHECK_INT(n, 14); /* the caller learns the real length */
    device_down();
}

TEST_CASE(read_argument_checks)
{
    uint8_t buf[16];
    size_t n = 0;

    device_up();
    XIT_CHECK_INT(xit_card_read(&g_dev, buf, sizeof(buf), &n), XIT_ERR_RANGE);
    n = 100;
    XIT_CHECK_INT(xit_card_read(&g_dev, buf, sizeof(buf), &n), XIT_ERR_RANGE);
    n = 0;
    XIT_CHECK_INT(xit_card_read(&g_dev, buf, sizeof(buf), NULL), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_card_read(&g_dev, NULL, sizeof(buf), &n), XIT_ERR_ARG);
    n = 4;
    XIT_CHECK_INT(xit_card_read(&g_dev, buf, 2, &n), XIT_ERR_SPACE);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 0);
    device_down();
}

TEST_CASE(write_matches_captured_frames)
{
    /* VERIFY-1 2.1: `0B 00 34 1D 05 06 D9 D6 EF 9A 6A FE`, seq 0x1d, 5 bytes. */
    static const uint8_t five[5] = {0x06, 0xd9, 0xd6, 0xef, 0x9a};
    static const uint8_t documented_five[] = {0x0b, 0x00, 0x34, 0x1d, 0x05, 0x06,
                                              0xd9, 0xd6, 0xef, 0x9a, 0x6a,
                                              0xfe};
    /* VERIFY-1 2.1: `0F 00 34 23 09 BE 72 81 FB 10 5B 03 5C B7 D1 9E`, 9 bytes. */
    static const uint8_t nine[9] = {0xbe, 0x72, 0x81, 0xfb, 0x10,
                                    0x5b, 0x03, 0x5c, 0xb7};
    static const uint8_t documented_nine[] = {0x0f, 0x00, 0x34, 0x23, 0x09, 0xbe,
                                              0x72, 0x81, 0xfb, 0x10, 0x5b, 0x03,
                                              0x5c, 0xb7, 0xd1, 0x9e};
    uint8_t frame[XIT_FRAME_MAX];
    const uint8_t *sent;
    size_t len = 0;

    /* 1. The constructor reproduces the captured frames byte for byte. */
    XIT_CHECK_INT(xit_cmd_card_write(frame, sizeof(frame), 0x1d, five,
                                     sizeof(five)),
                  (size_t)sizeof(documented_five));
    XIT_CHECK_MEM(frame, documented_five, sizeof(documented_five));
    XIT_CHECK_INT(xit_cmd_card_write(frame, sizeof(frame), 0x23, nine,
                                     sizeof(nine)),
                  (size_t)sizeof(documented_nine));
    XIT_CHECK_MEM(frame, documented_nine, sizeof(documented_nine));

    /* 2. The card API sends the same shape with the device's own sequence. */
    device_up();
    XIT_CHECK_INT(xit_card_write(&g_dev, five, sizeof(five)), XIT_OK);
    sent = xit_fake_out_frame(&g_fake, 0, &len);
    XIT_CHECK(sent != NULL);
    if (sent != NULL) {
        XIT_CHECK_INT(len, sizeof(documented_five));
        XIT_CHECK_INT(sent[2], XIT_CMD_CARD_WRITE);
        XIT_CHECK_INT(sent[4], 5);
        XIT_CHECK_MEM(&sent[5], five, sizeof(five));
        XIT_CHECK(xit_frame_checksum_ok(sent, len));
    }
    XIT_CHECK_INT(xit_card_write(&g_dev, nine, sizeof(nine)), XIT_OK);
    sent = xit_fake_out_frame(&g_fake, 1, &len);
    XIT_CHECK(sent != NULL);
    if (sent != NULL) {
        XIT_CHECK_INT(len, sizeof(documented_nine));
        XIT_CHECK_INT(sent[4], 9);
        XIT_CHECK_MEM(&sent[5], nine, sizeof(nine));
        XIT_CHECK(xit_frame_checksum_ok(sent, len));
    }
    device_down();
}

TEST_CASE(write_argument_checks)
{
    uint8_t one = 0x00;
    uint8_t many[XIT_CARD_MAX_WRITE + 1u];

    memset(many, 0x11, sizeof(many));
    device_up();
    XIT_CHECK_INT(xit_card_write(&g_dev, &one, 0), XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_card_write(&g_dev, many, sizeof(many)), XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_card_write(&g_dev, NULL, 1), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_card_write(&g_dev, many, 1), XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 1);
    device_down();
}

TEST_CASE(maximum_size_write_fits_the_frame_bound)
{
    uint8_t data[XIT_CARD_MAX_WRITE];
    const uint8_t *frame;
    size_t len = 0;

    memset(data, 0xa5, sizeof(data));
    device_up();
    XIT_CHECK_INT(xit_card_write(&g_dev, data, sizeof(data)), XIT_OK);
    frame = xit_fake_out_frame(&g_fake, 0, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 7u + sizeof(data));
        XIT_CHECK(len <= XIT_FRAME_MAX);
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
    }
    device_down();
}

TEST_MAIN_BEGIN()
    RUN(read_reports_and_copies_payload);
    RUN(read_handles_a_longer_reply);
    RUN(read_reports_space_when_the_reply_is_too_long);
    RUN(read_argument_checks);
    RUN(write_matches_captured_frames);
    RUN(write_argument_checks);
    RUN(maximum_size_write_fits_the_frame_bound);
TEST_MAIN_END()
