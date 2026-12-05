/* test_device.c - retry policy and error paths (acceptance matrix: zero-length,
 * timeout, wrong sequence, bad checksum, non-zero status).
 *
 * Everything here is white-box against the fake transport: no device is touched.
 */
#include "test.h"

#include "xit/xit_checksum.h"
#include "xit/xit_config.h"
#include "xit/xit_device.h"
#include "xit/xit_frame.h"
#include "xit/xit_protocol.h"
#include "xit_fake.h"

static struct xit_fake g_fake;
static struct xit_device g_dev;

static void device_up_with(const struct xit_device_config *cfg)
{
    xit_fake_init(&g_fake);
    XIT_CHECK_INT(xit_device_init(&g_dev, xit_fake_transport(&g_fake), cfg),
                  XIT_OK);
}

static void device_up(void)
{
    device_up_with(NULL);
}

static void device_down(void)
{
    xit_device_fini(&g_dev);
}

TEST_CASE(successful_exchange)
{
    uint8_t args[1] = {0x01};
    uint8_t data[8] = {0};
    size_t data_len = 0;
    const uint8_t *frame;
    size_t len = 0;

    device_up();
    XIT_CHECK_INT(xit_device_cmd(&g_dev, XIT_CMD_CTRL22, args, sizeof(args),
                                 data, sizeof(data), &data_len),
                  XIT_OK);
    XIT_CHECK_INT(g_dev.commands, 1);
    XIT_CHECK_INT(g_dev.retries, 0);
    XIT_CHECK_INT(g_dev.next_seq, 1);
    XIT_CHECK_INT(data_len, 0); /* default fake payload is empty */

    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 1);
    frame = xit_fake_out_frame(&g_fake, 0, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK(xit_frame_checksum_ok(frame, len));
        XIT_CHECK_INT(frame[2], XIT_CMD_CTRL22);
        XIT_CHECK_INT(frame[3], 0x00);
    }
    device_down();
}

TEST_CASE(zero_length_response_is_retried)
{
    device_up();
    XIT_CHECK_INT(xit_fake_push_zero_length(&g_fake), XIT_OK);
    XIT_CHECK_INT(xit_device_cmd(&g_dev, XIT_CMD_CTRL23, NULL, 0, NULL, 0, NULL),
                  XIT_OK);
    /* Two attempts: the capture shows the retry using the NEXT sequence byte. */
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 2);
    XIT_CHECK_INT(g_dev.retries, 1);
    XIT_CHECK_INT(g_dev.next_seq, 2);
    {
        const uint8_t *first = xit_fake_out_frame(&g_fake, 0, NULL);
        const uint8_t *second = xit_fake_out_frame(&g_fake, 1, NULL);

        XIT_CHECK(first != NULL && second != NULL);
        if (first != NULL && second != NULL) {
            XIT_CHECK_INT(first[3], 0x00);
            XIT_CHECK_INT(second[3], 0x01);
        }
    }
    device_down();
}

TEST_CASE(timeout_is_retried)
{
    device_up();
    XIT_CHECK_INT(xit_fake_push_error(&g_fake, XIT_ERR_TIMEOUT), XIT_OK);
    XIT_CHECK_INT(xit_device_cmd(&g_dev, XIT_CMD_CTRL23, NULL, 0, NULL, 0, NULL),
                  XIT_OK);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 2);
    XIT_CHECK_INT(g_dev.retries, 1);
    device_down();
}

TEST_CASE(io_error_is_not_retried)
{
    device_up();
    XIT_CHECK_INT(xit_fake_push_error(&g_fake, XIT_ERR_IO), XIT_OK);
    XIT_CHECK_INT(xit_device_cmd(&g_dev, XIT_CMD_CTRL23, NULL, 0, NULL, 0, NULL),
                  XIT_ERR_IO);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 1);
    XIT_CHECK_INT(g_dev.retries, 0);
    XIT_CHECK_INT(g_dev.commands, 0);
    device_down();
}

TEST_CASE(max_retries_zero_disables_retry)
{
    struct xit_device_config cfg;

    cfg.initial_seq = 0;
    cfg.max_retries = 0;
    cfg.command_timeout_ms = 0;
    device_up_with(&cfg);
    XIT_CHECK_INT(xit_fake_push_zero_length(&g_fake), XIT_OK);
    XIT_CHECK_INT(xit_device_cmd(&g_dev, XIT_CMD_CTRL23, NULL, 0, NULL, 0, NULL),
                  XIT_ERR_SHORT);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 1);
    device_down();
}

TEST_CASE(wrong_sequence_is_not_retried)
{
    device_up();
    xit_fake_set_seq_delta(&g_fake, 1);
    XIT_CHECK_INT(xit_device_cmd(&g_dev, XIT_CMD_CTRL23, NULL, 0, NULL, 0, NULL),
                  XIT_ERR_SEQ);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 1);
    XIT_CHECK_INT(g_dev.retries, 0);
    device_down();
}

TEST_CASE(bad_checksum_is_not_retried)
{
    device_up();
    xit_fake_set_checksum_corrupt(&g_fake, 1);
    XIT_CHECK_INT(xit_device_cmd(&g_dev, XIT_CMD_CTRL23, NULL, 0, NULL, 0, NULL),
                  XIT_ERR_CHECKSUM);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 1);
    device_down();
}

TEST_CASE(nonzero_status_is_not_retried)
{
    device_up();
    xit_fake_set_status(&g_fake, 0x05);
    XIT_CHECK_INT(xit_device_cmd(&g_dev, XIT_CMD_CTRL23, NULL, 0, NULL, 0, NULL),
                  XIT_ERR_STATUS);
    XIT_CHECK_INT(g_dev.last_status, 0x05);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 1);
    XIT_CHECK_INT(g_dev.retries, 0);
    device_down();
}

TEST_CASE(status_error_retains_raw_response)
{
    static const uint8_t payload[2] = {0xaa, 0xbb};
    uint8_t frame[XIT_FRAME_MAX];
    const uint8_t *retained;
    size_t frame_len;
    size_t len = 0u;

    device_up();

    /* Before any refusal nothing is retained, and a NULL device is safe. */
    XIT_CHECK(xit_device_last_response(&g_dev, &len) == NULL);
    XIT_CHECK_INT(len, 0);
    len = 99u;
    XIT_CHECK(xit_device_last_response(NULL, &len) == NULL);
    XIT_CHECK_INT(len, 0);

    /* A non-zero status retains the whole response frame. */
    xit_fake_set_status(&g_fake, 0x05);
    xit_fake_set_payload(&g_fake, payload, sizeof(payload));
    XIT_CHECK_INT(xit_device_cmd(&g_dev, XIT_CMD_CTRL23, NULL, 0, NULL, 0, NULL),
                  XIT_ERR_STATUS);
    XIT_CHECK_INT(g_dev.last_status, 0x05);
    len = 0u;
    retained = xit_device_last_response(&g_dev, &len);
    XIT_CHECK(retained != NULL);
    XIT_CHECK_INT(len, XIT_FRAME_MIN + sizeof(payload));
    if (retained != NULL) {
        XIT_CHECK_INT(retained[0], len - 1u);
        XIT_CHECK_INT(retained[XIT_IN_OFF_SEQ], 0x00);
        XIT_CHECK_INT(retained[XIT_IN_OFF_STATUS], 0x05);
        XIT_CHECK_MEM(&retained[XIT_IN_OFF_DATA], payload, sizeof(payload));
        XIT_CHECK(xit_checksum_verify(retained, len));
    }

    /* The next exchange clears it: a successful command leaves nothing, so a
     * retained frame can never be mistaken for the last command's response. */
    xit_fake_set_status(&g_fake, 0x00);
    XIT_CHECK_INT(xit_device_cmd(&g_dev, XIT_CMD_CTRL23, NULL, 0, NULL, 0, NULL),
                  XIT_OK);
    len = 99u;
    XIT_CHECK(xit_device_last_response(&g_dev, &len) == NULL);
    XIT_CHECK_INT(len, 0);

    /* A transport failure has no response frame to retain. */
    XIT_CHECK_INT(xit_fake_push_error(&g_fake, XIT_ERR_IO), XIT_OK);
    XIT_CHECK_INT(xit_device_cmd(&g_dev, XIT_CMD_CTRL23, NULL, 0, NULL, 0, NULL),
                  XIT_ERR_IO);
    len = 99u;
    XIT_CHECK(xit_device_last_response(&g_dev, &len) == NULL);
    XIT_CHECK_INT(len, 0);

    /* xit_device_exec_raw() goes through the same engine: a status refusal
     * there is retained too, with the verbatim frame. */
    xit_fake_set_payload(&g_fake, NULL, 0);
    xit_fake_set_status(&g_fake, 0x11);
    frame_len = xit_frame_build(frame, sizeof(frame), XIT_CMD_READ_MEM, 0x40,
                                NULL, 0);
    XIT_CHECK(frame_len != 0u);
    XIT_CHECK_INT(xit_device_exec_raw(&g_dev, frame, frame_len, NULL, 0, NULL),
                  XIT_ERR_STATUS);
    XIT_CHECK_INT(g_dev.last_status, 0x11);
    len = 0u;
    retained = xit_device_last_response(&g_dev, &len);
    XIT_CHECK(retained != NULL);
    XIT_CHECK_INT(len, XIT_FRAME_MIN);
    if (retained != NULL) {
        XIT_CHECK_INT(retained[XIT_IN_OFF_SEQ], 0x40);
        XIT_CHECK_INT(retained[XIT_IN_OFF_STATUS], 0x11);
        XIT_CHECK(xit_checksum_verify(retained, len));
    }
    xit_fake_set_status(&g_fake, 0x00);
    device_down();
}

TEST_CASE(payload_copy_and_capacity)
{
    static const uint8_t payload[3] = {0xaa, 0xbb, 0xcc};
    uint8_t small[2] = {0};
    size_t data_len = 0;

    device_up();
    xit_fake_set_payload(&g_fake, payload, sizeof(payload));

    /* Too small: XIT_ERR_SPACE, but the caller still learns the length. */
    XIT_CHECK_INT(xit_device_cmd(&g_dev, XIT_CMD_REG_READ, NULL, 0, small,
                                 sizeof(small), &data_len),
                  XIT_ERR_SPACE);
    XIT_CHECK_INT(data_len, 3);

    /* data == NULL: length only, payload discarded. */
    data_len = 0;
    XIT_CHECK_INT(xit_device_cmd(&g_dev, XIT_CMD_REG_READ, NULL, 0, NULL, 0,
                                 &data_len),
                  XIT_OK);
    XIT_CHECK_INT(data_len, 3);

    /* Exact capacity: copied in full. */
    {
        uint8_t big[4] = {0};

        XIT_CHECK_INT(xit_device_cmd(&g_dev, XIT_CMD_REG_READ, NULL, 0, big,
                                     sizeof(big), &data_len),
                      XIT_OK);
        XIT_CHECK_INT(data_len, 3);
        XIT_CHECK_MEM(big, payload, sizeof(payload));
    }
    device_down();
}

TEST_CASE(exec_raw_semantics)
{
    uint8_t frame[XIT_FRAME_MAX];
    uint8_t response[XIT_FRAME_MAX];
    size_t frame_len;
    size_t response_len = 0;
    static const uint8_t payload[2] = {0x01, 0x02};

    device_up();
    xit_fake_set_payload(&g_fake, payload, sizeof(payload));

    frame_len = xit_frame_build(frame, sizeof(frame), XIT_CMD_READ_MEM, 0x40,
                                NULL, 0);
    XIT_CHECK(frame_len != 0);

    XIT_CHECK_INT(xit_device_exec_raw(&g_dev, frame, frame_len, response,
                                      sizeof(response), &response_len),
                  XIT_OK);
    XIT_CHECK_INT(response_len, 5u + sizeof(payload));
    XIT_CHECK_INT(response[1], 0x40); /* echoed sequence */
    XIT_CHECK_INT(response[2], 0x00); /* status */
    XIT_CHECK_INT(g_dev.next_seq, 0x41);
    XIT_CHECK_INT(g_dev.commands, 1);

    /* A malformed frame must never reach the transport. */
    frame[frame_len - 1] ^= 0xFFu;
    {
        size_t before = xit_fake_out_count(&g_fake);

        XIT_CHECK_INT(xit_device_exec_raw(&g_dev, frame, frame_len, response,
                                          sizeof(response), &response_len),
                      XIT_ERR_CHECKSUM);
        XIT_CHECK_INT(xit_fake_out_count(&g_fake), before);
    }

    /* A length byte that lies is rejected too. */
    frame[0] = (uint8_t)(frame[0] + 3u);
    XIT_CHECK_INT(xit_device_exec_raw(&g_dev, frame, frame_len, response,
                                      sizeof(response), &response_len),
                  XIT_ERR_LENGTH);
    /* Responses smaller than a request frame are refused. */
    XIT_CHECK_INT(xit_device_exec_raw(&g_dev, frame, 5, response,
                                      sizeof(response), &response_len),
                  XIT_ERR_LENGTH);
    device_down();
}

TEST_CASE(reentrancy_returns_busy)
{
    device_up();
    g_dev.in_flight = 1; /* simulate a nested call from the same owner */
    XIT_CHECK_INT(xit_device_cmd(&g_dev, XIT_CMD_CTRL23, NULL, 0, NULL, 0, NULL),
                  XIT_ERR_BUSY);
    XIT_CHECK_INT(xit_fake_out_count(&g_fake), 0);
    g_dev.in_flight = 0;
    device_down();
}

TEST_CASE(device_lifecycle)
{
    struct xit_device_config cfg;

    cfg.initial_seq = 0x2a;
    cfg.max_retries = 1;
    cfg.command_timeout_ms = 50;
    device_up_with(&cfg);
    XIT_CHECK_INT(g_dev.next_seq, 0x2a);
    XIT_CHECK_INT(g_dev.timeout_ms, 50);
    XIT_CHECK_INT(g_fake.open_calls, 1);
    XIT_CHECK_INT(xit_device_delay(&g_dev, 7), XIT_OK);
    XIT_CHECK_INT(xit_fake_delay_total(&g_fake), 7);
    device_down();
    XIT_CHECK_INT(g_fake.close_calls, 1);

    /* fini on NULL is a no-op, and a closed device refuses commands. */
    xit_device_fini(NULL);
    XIT_CHECK_INT(xit_device_cmd(&g_dev, XIT_CMD_CTRL23, NULL, 0, NULL, 0, NULL),
                  XIT_ERR_ARG);
}

TEST_CASE(delay_without_transport_hook)
{
    struct xit_cmd_transport io;
    struct xit_device dev;

    memset(&io, 0, sizeof(io));
    io.bulk_out = NULL; /* rejected by init */
    XIT_CHECK_INT(xit_device_init(&dev, &io, NULL), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_device_init(NULL, NULL, NULL), XIT_ERR_ARG);
}

TEST_MAIN_BEGIN()
    RUN(successful_exchange);
    RUN(zero_length_response_is_retried);
    RUN(timeout_is_retried);
    RUN(io_error_is_not_retried);
    RUN(max_retries_zero_disables_retry);
    RUN(wrong_sequence_is_not_retried);
    RUN(bad_checksum_is_not_retried);
    RUN(nonzero_status_is_not_retried);
    RUN(status_error_retains_raw_response);
    RUN(payload_copy_and_capacity);
    RUN(exec_raw_semantics);
    RUN(reentrancy_returns_busy);
    RUN(device_lifecycle);
    RUN(delay_without_transport_hook);
TEST_MAIN_END()
