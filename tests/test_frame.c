/* test_frame.c - frame builder and validator gates.
 *
 * For each documentary OUT vector the frame is rebuilt and compared WHOLE, so a
 * field-order error cannot hide behind a checksum-only test. The two documented
 * commands are additionally rebuilt through their typed constructors.
 */
#include "test.h"

#include "xit/xit_commands.h"
#include "xit/xit_config.h"
#include "xit/xit_frame.h"
#include "xit/xit_protocol.h"

/* docs/XIT-SQR100-usb-analysis.md 3.1: read 1 byte @ 0x0000496d, seq 0x9a. */
static const uint8_t doc_read_mem[] = {0x0b, 0x00, 0x00, 0x9a, 0x01,
                                       0x02, 0x00, 0x00, 0x49, 0x6d,
                                       0xf6, 0xb5};

/* docs/XIT-SQR100-usb-analysis.md 3.1: write 2 bytes @ reg 0x03cc, seq 0x43. */
static const uint8_t doc_reg_write[] = {0x0a, 0x00, 0x2b, 0x43, 0x02, 0x03,
                                        0xcc, 0x00, 0x00, 0xb9, 0x06};

static size_t load(const char *name, struct xit_test_vector *vectors,
                   size_t cap, int *ok)
{
    char path[512];

    snprintf(path, sizeof(path), "%s/%s", XIT_VECTOR_DIR, name);
    return xit_test_load_vectors(path, vectors, cap, ok);
}

TEST_CASE(rebuild_documented_out_frames)
{
    struct xit_test_vector vectors[8];
    int ok = 0;
    size_t count;
    size_t i;
    int rebuilt = 0;

    count = load("analysis_3_1.hex", vectors, 8, &ok);
    XIT_CHECK(ok);
    XIT_CHECK_INT(count, 4);

    for (i = 0; i < count; i++) {
        uint8_t built[XIT_FRAME_MAX];
        size_t args_len;
        size_t total;

        if (strcmp(vectors[i].direction, "out") != 0) {
            continue;
        }
        rebuilt++;
        args_len = vectors[i].len - XIT_FRAME_HDR - XIT_FRAME_CS;
        total = xit_frame_build(built, sizeof(built), vectors[i].bytes[2],
                                vectors[i].bytes[3], &vectors[i].bytes[4],
                                args_len);
        XIT_CHECK_INT(total, vectors[i].len);
        XIT_CHECK_MEM(built, vectors[i].bytes, vectors[i].len);
        XIT_CHECK(xit_frame_checksum_ok(built, total));
        XIT_CHECK_INT(built[1], 0x00);           /* reserved byte, [A 3.1] */
        XIT_CHECK_INT(built[2], vectors[i].bytes[2]); /* command at byte 2 */
        XIT_CHECK_INT(built[3], vectors[i].bytes[3]); /* sequence at byte 3 */
    }
    XIT_CHECK_INT(rebuilt, 2);
}

TEST_CASE(typed_constructors_match_documented_frames)
{
    uint8_t frame[XIT_FRAME_MAX];
    uint8_t data[2] = {0x00, 0x00};
    size_t total;

    total = xit_cmd_read_mem(frame, sizeof(frame), 0x9a, 1, 0x0000496Du);
    XIT_CHECK_INT(total, sizeof(doc_read_mem));
    XIT_CHECK_MEM(frame, doc_read_mem, sizeof(doc_read_mem));

    total = xit_cmd_reg_write(frame, sizeof(frame), 0x43, XIT_REG_AUX, data, 2);
    XIT_CHECK_INT(total, sizeof(doc_reg_write));
    XIT_CHECK_MEM(frame, doc_reg_write, sizeof(doc_reg_write));
}

TEST_CASE(builder_rejects_bad_arguments)
{
    uint8_t frame[XIT_FRAME_MAX];
    uint8_t args[XIT_ARGS_MAX + 1];
    size_t i;

    for (i = 0; i < sizeof(args); i++) {
        args[i] = 0x11;
    }

    /* Capacity smaller than the frame. */
    XIT_CHECK_INT(xit_frame_build(frame, 5, 0x23, 0x00, NULL, 0), 0);
    /* More arguments than the static frame bound allows. */
    XIT_CHECK_INT(xit_frame_build(frame, sizeof(frame), 0x23, 0x00, args,
                                  sizeof(args)), 0);
    /* NULL arguments with a non-zero length. */
    XIT_CHECK_INT(xit_frame_build(frame, sizeof(frame), 0x23, 0x00, NULL, 1), 0);
    /* NULL output. */
    XIT_CHECK_INT(xit_frame_build(NULL, sizeof(frame), 0x23, 0x00, NULL, 0), 0);
    /* No-argument frame is legal and is exactly 6 bytes. */
    XIT_CHECK_INT(xit_frame_build(frame, sizeof(frame), 0x23, 0x04, NULL, 0), 6);
    XIT_CHECK_INT(frame[0], 5);
    XIT_CHECK(xit_frame_checksum_ok(frame, 6));
}

TEST_CASE(length_and_checksum_validators)
{
    struct xit_test_vector vectors[8];
    int ok = 0;
    size_t count;
    size_t i;
    uint8_t copy[XIT_TEST_VECTOR_MAX];

    count = load("analysis_3_1.hex", vectors, 8, &ok);
    XIT_CHECK(ok);

    XIT_CHECK(!xit_frame_length_ok(NULL, 8));
    XIT_CHECK(!xit_frame_length_ok(vectors[0].bytes, 4));
    XIT_CHECK(!xit_frame_length_ok(vectors[0].bytes, 257));
    XIT_CHECK(xit_frame_checksum_ok(vectors[0].bytes, vectors[0].len));

    /* Wrong length byte. */
    memcpy(copy, vectors[0].bytes, vectors[0].len);
    copy[0] = (uint8_t)(copy[0] + 1);
    XIT_CHECK(!xit_frame_length_ok(copy, vectors[0].len));
    XIT_CHECK(!xit_frame_checksum_ok(copy, vectors[0].len));

    /* Truncated frame: the length byte no longer matches. */
    XIT_CHECK(!xit_frame_length_ok(vectors[0].bytes, vectors[0].len - 1));

    for (i = 0; i < count; i++) {
        XIT_CHECK(xit_frame_length_ok(vectors[i].bytes, vectors[i].len));
        XIT_CHECK(xit_frame_checksum_ok(vectors[i].bytes, vectors[i].len));
    }
}

TEST_MAIN_BEGIN()
    RUN(rebuild_documented_out_frames);
    RUN(typed_constructors_match_documented_frames);
    RUN(builder_rejects_bad_arguments);
    RUN(length_and_checksum_validators);
TEST_MAIN_END()
