/* test_commands.c - every typed constructor against the captured examples.
 *
 * The expected bytes below are quoted from docs/XIT-SQR100-usb-analysis.md
 * sections 4.1-4.9 and VERIFY-1.md section 2.1. A constructor that produces a
 * different frame is a bug in the constructor, never in the vector.
 */
#include "test.h"

#include "xit/xit_commands.h"
#include "xit/xit_config.h"
#include "xit/xit_frame.h"
#include "xit/xit_protocol.h"

#define XIT_EXPECT_FRAME(buf, total, want)                                    \
    do {                                                                      \
        XIT_CHECK_INT((total), sizeof(want));                                 \
        if ((total) == sizeof(want)) {                                        \
            XIT_CHECK_MEM((buf), (want), sizeof(want));                       \
        }                                                                     \
    } while (0)

/* 0x01 write 1 byte 0x01 @ 0x0000d8e9, seq 0xf8  [A 4.2]. */
static const uint8_t doc_write_mem[] = {0x0c, 0x00, 0x01, 0xf8, 0x01, 0x02, 0x00,
                                        0x00, 0xd8, 0xe9, 0x01, 0x1c, 0x24};

/* 0x04 read 1 byte from space 1 @ 0x010010, seq 0x99  [A 4.3]. */
static const uint8_t doc_read_space1[] = {0x0a, 0x00, 0x04, 0x99, 0x01, 0x01,
                                          0x01, 0x00, 0x10, 0x65, 0xe9};

/* 0x22 one data byte 0x01, seq 0x03  [A 4.4]. */
static const uint8_t doc_ctrl22[] = {0x06, 0x00, 0x22, 0x03, 0x01, 0xfc, 0xdc};

/* 0x23 no data, seq 0x04  [A 4.4]. */
static const uint8_t doc_ctrl23[] = {0x05, 0x00, 0x23, 0x04, 0xfb, 0xdc};

/* 0x2a read 1 byte from reg 0x03c0, seq 0x47  [A 4.6]. */
static const uint8_t doc_reg_read[] = {0x08, 0x00, 0x2a, 0x47, 0x01, 0x03, 0xc0,
                                       0xb5, 0x14};

/* 0x33 read 13 bytes, seq 0x19  [V1 2.1]. */
static const uint8_t doc_card_read[] = {0x06, 0x00, 0x33, 0x19, 0x0d, 0xe6, 0xbf};

/* 0x34 write 5 bytes, seq 0x1d  [V1 2.1]. */
static const uint8_t doc_card_write[] = {0x0b, 0x00, 0x34, 0x1d, 0x05, 0x06,
                                         0xd9, 0xd6, 0xef, 0x9a, 0x6a, 0xfe};

/* 0x35 one byte 0x01, seq 0x1a  [A 4.9]. */
static const uint8_t doc_ctrl35[] = {0x06, 0x00, 0x35, 0x1a, 0x01, 0xe5, 0xc9};

/* 0x37 one byte 0x02, seq 0xfe  [A 4.9]. */
static const uint8_t doc_ctrl37[] = {0x06, 0x00, 0x37, 0xfe, 0x02, 0x01, 0xc6};

/* First firmware block header, artifacts/xit-fw-blocks.txt line 3. */
static const uint8_t doc_block_payload[] = {
    0x03, 0x41, 0x80, 0x06, 0x41, 0x93, 0x1a, 0x02, 0x12, 0xbf, 0x02,
    0x41, 0x93, 0x22, 0x00, 0x00, 0xa2, 0xaf, 0xe4, 0x33, 0x90, 0x7d,
    0x00, 0xf0, 0xa2, 0xdd, 0xe4, 0x33, 0xa3, 0xf0, 0x7e, 0x4b, 0x7f,
    0xfc, 0x7c, 0x65, 0x7d, 0xee, 0x7b, 0x04, 0x12, 0xa1};

TEST_CASE(documented_memory_frames)
{
    uint8_t frame[XIT_FRAME_MAX];
    uint8_t one = 0x01;
    size_t total;

    total = xit_cmd_write_mem(frame, sizeof(frame), 0xf8, 0x0000D8E9u, &one, 1);
    XIT_EXPECT_FRAME(frame, total, doc_write_mem);

    total = xit_cmd_read_space1(frame, sizeof(frame), 0x99, 1, 0x010010u);
    XIT_EXPECT_FRAME(frame, total, doc_read_space1);
}

TEST_CASE(documented_control_frames)
{
    uint8_t frame[XIT_FRAME_MAX];
    size_t total;

    total = xit_cmd_ctrl22(frame, sizeof(frame), 0x03, 0x01);
    XIT_EXPECT_FRAME(frame, total, doc_ctrl22);

    total = xit_cmd_ctrl23(frame, sizeof(frame), 0x04);
    XIT_EXPECT_FRAME(frame, total, doc_ctrl23);

    total = xit_cmd_ctrl35(frame, sizeof(frame), 0x1a, 0x01);
    XIT_EXPECT_FRAME(frame, total, doc_ctrl35);

    total = xit_cmd_ctrl37(frame, sizeof(frame), 0xfe, 0x02);
    XIT_EXPECT_FRAME(frame, total, doc_ctrl37);
}

TEST_CASE(documented_register_frame)
{
    uint8_t frame[XIT_FRAME_MAX];
    size_t total;

    total = xit_cmd_reg_read(frame, sizeof(frame), 0x47, 1, XIT_REG_TUNER);
    XIT_EXPECT_FRAME(frame, total, doc_reg_read);
}

TEST_CASE(documented_card_frames)
{
    uint8_t frame[XIT_FRAME_MAX];
    uint8_t data[5] = {0x06, 0xd9, 0xd6, 0xef, 0x9a};
    size_t total;

    total = xit_cmd_card_read(frame, sizeof(frame), 0x19, 0x0d);
    XIT_EXPECT_FRAME(frame, total, doc_card_read);

    total = xit_cmd_card_write(frame, sizeof(frame), 0x1d, data, sizeof(data));
    XIT_EXPECT_FRAME(frame, total, doc_card_write);
}

TEST_CASE(block_write_layout)
{
    uint8_t frame[XIT_FRAME_MAX];
    size_t total;

    /* 42-byte payload: 54-byte frame, [A 4.5]. */
    total = xit_cmd_block_write(frame, sizeof(frame), 0x4a, XIT_FW_FLAG_FIRST,
                                0x4100u, doc_block_payload,
                                sizeof(doc_block_payload));
    XIT_CHECK_INT(total, 54);
    XIT_CHECK_INT(frame[0], 53);
    XIT_CHECK_INT(frame[1], 0x00);
    XIT_CHECK_INT(frame[2], XIT_CMD_BLOCK_WR);
    XIT_CHECK_INT(frame[3], 0x4a);
    XIT_CHECK_INT(frame[4], 0x03);
    XIT_CHECK_INT(frame[5], 0x00);
    XIT_CHECK_INT(frame[6], 0x00);
    XIT_CHECK_INT(frame[7], XIT_FW_FLAG_FIRST);
    XIT_CHECK_INT(frame[8], 0x41);
    XIT_CHECK_INT(frame[9], 0x00);
    XIT_CHECK_MEM(&frame[10], doc_block_payload, sizeof(doc_block_payload));
    XIT_CHECK(xit_frame_checksum_ok(frame, total));

    /* A 22-byte short block is legal: total = 12 + 22 = 34. */
    total = xit_cmd_block_write(frame, sizeof(frame), 0x00, XIT_FW_FLAG_NORMAL,
                                0x65FCu, doc_block_payload, 22);
    XIT_CHECK_INT(total, 34);
    XIT_CHECK(xit_frame_checksum_ok(frame, total));

    /* A 4-byte patch block is legal: total = 12 + 4 = 16. */
    total = xit_cmd_block_write(frame, sizeof(frame), 0x01, XIT_FW_FLAG_NORMAL,
                                0x4100u, doc_block_payload, 4);
    XIT_CHECK_INT(total, 16);
    XIT_CHECK(xit_frame_checksum_ok(frame, total));
}

TEST_CASE(constructors_reject_bad_arguments)
{
    uint8_t frame[XIT_FRAME_MAX];
    uint8_t data[8] = {0};

    XIT_CHECK_INT(xit_cmd_read_mem(frame, sizeof(frame), 0, 0, 0x1222), 0);
    XIT_CHECK_INT(xit_cmd_read_mem(frame, 4, 0, 1, 0x1222), 0);
    XIT_CHECK_INT(xit_cmd_write_mem(frame, sizeof(frame), 0, 0x1222, NULL, 1), 0);
    XIT_CHECK_INT(xit_cmd_write_mem(frame, sizeof(frame), 0, 0x1222, data, 0), 0);
    XIT_CHECK_INT(xit_cmd_read_space1(frame, sizeof(frame), 0, 1, 0x1000000u), 0);
    XIT_CHECK_INT(xit_cmd_reg_read(frame, sizeof(frame), 0, 0, 0x03c0), 0);
    XIT_CHECK_INT(xit_cmd_card_read(frame, sizeof(frame), 0, 0), 0);
    XIT_CHECK_INT(xit_cmd_card_write(frame, sizeof(frame), 0, NULL, 1), 0);
    XIT_CHECK_INT(xit_cmd_block_write(frame, sizeof(frame), 0, 1, 0x4100, NULL,
                                      1), 0);
}

TEST_CASE(round_trip_all_constructors)
{
    uint8_t data[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    uint8_t commands[12] = {
        XIT_CMD_READ_MEM,  XIT_CMD_WRITE_MEM, XIT_CMD_READ_SP1,
        XIT_CMD_CTRL22,    XIT_CMD_CTRL23,    XIT_CMD_BLOCK_WR,
        XIT_CMD_REG_READ,  XIT_CMD_REG_WRITE, XIT_CMD_CARD_READ,
        XIT_CMD_CARD_WRITE, XIT_CMD_CTRL35,   XIT_CMD_CTRL37};
    size_t i;

    for (i = 0; i < 12; i++) {
        uint8_t frame[XIT_FRAME_MAX];
        uint8_t rebuilt[XIT_FRAME_MAX];
        size_t total = 0;
        uint8_t seq = (uint8_t)(0x10u + i);

        switch (i) {
        case 0:
            total = xit_cmd_read_mem(frame, sizeof(frame), seq, 2, 0x00004956u);
            break;
        case 1:
            total = xit_cmd_write_mem(frame, sizeof(frame), seq, 0x0000D8BCu,
                                      data, 2);
            break;
        case 2:
            total = xit_cmd_read_space1(frame, sizeof(frame), seq, 1,
                                        0x010010u);
            break;
        case 3:
            total = xit_cmd_ctrl22(frame, sizeof(frame), seq, 0x77);
            break;
        case 4:
            total = xit_cmd_ctrl23(frame, sizeof(frame), seq);
            break;
        case 5:
            total = xit_cmd_block_write(frame, sizeof(frame), seq,
                                        XIT_FW_FLAG_NORMAL, 0x41ADu, data, 6);
            break;
        case 6:
            total = xit_cmd_reg_read(frame, sizeof(frame), seq, 4,
                                     XIT_REG_STATUS);
            break;
        case 7:
            total = xit_cmd_reg_write(frame, sizeof(frame), seq, XIT_REG_AUX,
                                      data, 3);
            break;
        case 8:
            total = xit_cmd_card_read(frame, sizeof(frame), seq, 20);
            break;
        case 9:
            total = xit_cmd_card_write(frame, sizeof(frame), seq, data, 6);
            break;
        case 10:
            total = xit_cmd_ctrl35(frame, sizeof(frame), seq, 0x00);
            break;
        default:
            total = xit_cmd_ctrl37(frame, sizeof(frame), seq, 0x05);
            break;
        }

        XIT_CHECK(total >= 6);
        if (total < 6) {
            continue;
        }
        XIT_CHECK(xit_frame_length_ok(frame, total));
        XIT_CHECK(xit_frame_checksum_ok(frame, total));
        XIT_CHECK_INT(frame[2], commands[i]);
        XIT_CHECK_INT(frame[3], seq);

        /* Rebuild from the parsed header and argument block: identical bytes. */
        {
            size_t args_len = total - 6;
            size_t again = xit_frame_build(rebuilt, sizeof(rebuilt), frame[2],
                                           frame[3], &frame[4], args_len);

            XIT_CHECK_INT(again, total);
            XIT_CHECK_MEM(rebuilt, frame, total);
        }
    }
}

TEST_MAIN_BEGIN()
    RUN(documented_memory_frames);
    RUN(documented_control_frames);
    RUN(documented_register_frame);
    RUN(documented_card_frames);
    RUN(block_write_layout);
    RUN(constructors_reject_bad_arguments);
    RUN(round_trip_all_constructors);
TEST_MAIN_END()
