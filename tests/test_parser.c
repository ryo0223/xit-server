/* test_parser.c - IN frame parser: the capture layout, and every rejection path.
 *
 * The layout under test is [len][seq][status][payload][cs] (SESSION-DIGEST 3.2,
 * VERIFY-1 2.1), NOT the stale analysis 3.1 table that puts cmd at byte 2.
 */
#include "test.h"

#include "xit/xit_checksum.h"
#include "xit/xit_config.h"
#include "xit/xit_frame.h"
#include "xit/xit_protocol.h"

static size_t load(const char *name, struct xit_test_vector *vectors,
                   size_t cap, int *ok)
{
    char path[512];

    snprintf(path, sizeof(path), "%s/%s", XIT_VECTOR_DIR, name);
    return xit_test_load_vectors(path, vectors, cap, ok);
}

TEST_CASE(documentary_in_frames)
{
    struct xit_test_vector vectors[8];
    int ok = 0;
    size_t count;
    size_t i;
    int parsed = 0;

    count = load("analysis_3_1.hex", vectors, 8, &ok);
    XIT_CHECK(ok);
    XIT_CHECK_INT(count, 4);

    for (i = 0; i < count; i++) {
        struct xit_response response;
        int rc;

        if (strcmp(vectors[i].direction, "in") != 0) {
            continue;
        }
        parsed++;
        rc = xit_response_parse(vectors[i].bytes, vectors[i].len, &response);
        XIT_CHECK_INT(rc, XIT_OK);
        if (rc != XIT_OK) {
            continue;
        }
        /* seq is byte 1 and status is byte 2: the capture layout. */
        XIT_CHECK_INT(response.seq, vectors[i].bytes[1]);
        XIT_CHECK_INT(response.status, 0x00);
        XIT_CHECK_INT(response.data_len, vectors[i].len - 5);
        XIT_CHECK(response.data == &vectors[i].bytes[3]);
        if (response.data_len != 0) {
            XIT_CHECK_INT(response.data[0], vectors[i].bytes[3]);
        }
    }
    XIT_CHECK_INT(parsed, 2);
}

TEST_CASE(documented_values)
{
    /* `IN 05 9a 00 a8 bd ff` -> seq 0x9a, status 0x00, one payload byte 0xa8. */
    static const uint8_t with_data[] = {0x05, 0x9a, 0x00, 0xa8, 0xbd, 0xff};
    /* `IN 04 43 00 bc ff`    -> seq 0x43, status 0x00, no payload. */
    static const uint8_t no_data[] = {0x04, 0x43, 0x00, 0xbc, 0xff};
    struct xit_response response;
    int rc;

    rc = xit_response_parse(with_data, sizeof(with_data), &response);
    XIT_CHECK_INT(rc, XIT_OK);
    XIT_CHECK_INT(response.seq, 0x9a);
    XIT_CHECK_INT(response.status, 0x00);
    XIT_CHECK_INT(response.data_len, 1);
    XIT_CHECK_INT(response.data[0], 0xa8);

    rc = xit_response_parse(no_data, sizeof(no_data), &response);
    XIT_CHECK_INT(rc, XIT_OK);
    XIT_CHECK_INT(response.seq, 0x43);
    XIT_CHECK_INT(response.status, 0x00);
    XIT_CHECK_INT(response.data_len, 0);
}

TEST_CASE(rejections)
{
    static const uint8_t good[] = {0x05, 0x9a, 0x00, 0xa8, 0xbd, 0xff};
    struct xit_response response;
    uint8_t copy[8];

    /* NULL arguments. */
    XIT_CHECK_INT(xit_response_parse(NULL, sizeof(good), &response),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(xit_response_parse(good, sizeof(good), NULL), XIT_ERR_ARG);

    /* Shorter than the 5-byte minimum. */
    XIT_CHECK_INT(xit_response_parse(good, 4, &response), XIT_ERR_SHORT);

    /* Wrong length byte. */
    memcpy(copy, good, sizeof(good));
    copy[0] = 0x07;
    XIT_CHECK_INT(xit_response_parse(copy, sizeof(good), &response),
                  XIT_ERR_LENGTH);

    /* Corrupt checksum. */
    memcpy(copy, good, sizeof(good));
    copy[3] ^= 0x01;
    XIT_CHECK_INT(xit_response_parse(copy, sizeof(good), &response),
                  XIT_ERR_CHECKSUM);

    /* Truncated buffer that still claims the original length. */
    XIT_CHECK_INT(xit_response_parse(good, sizeof(good) - 1, &response),
                  XIT_ERR_LENGTH);
}

TEST_CASE(status_is_reported_not_swallowed)
{
    /* [len=5][seq=0x11][status=0x05][payload=0x00][cs][cs] */
    uint8_t frame[6] = {5, 0x11, 0x05, 0x00, 0x00, 0x00};
    struct xit_response response;
    int rc;
    uint16_t cs;

    cs = xit_checksum(frame, sizeof(frame));
    frame[4] = (uint8_t)(cs >> 8);
    frame[5] = (uint8_t)(cs & 0xFF);

    rc = xit_response_parse(frame, sizeof(frame), &response);
    XIT_CHECK_INT(rc, XIT_OK);
    XIT_CHECK_INT(response.status, 0x05);
    XIT_CHECK_INT(response.seq, 0x11);
    XIT_CHECK_INT(response.data_len, 1);
    XIT_CHECK_INT(response.data[0], 0x00);
}

TEST_MAIN_BEGIN()
    RUN(documentary_in_frames);
    RUN(documented_values);
    RUN(rejections);
    RUN(status_is_reported_not_swallowed);
TEST_MAIN_END()
