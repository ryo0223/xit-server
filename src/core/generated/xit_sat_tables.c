/* GENERATED FILE - do not edit.
 * generator : tools/gen_tables.py 1.0.0
 * table     : 17-command satellite tune script
 * source    : docs/XIT-SQR100-usb-analysis.md 9.2
 * document  : docs/XIT-SQR100-usb-analysis.md section 9.2
 * cross-check: artifacts/xit-bs-tune-trace.txt (two identical captured passes, non-frequency bytes byte-identical)
 * note      : frequency is LE24 at data offset 2, field = (RF_kHz - 10678000) / 4
 */

#include "xit_generated.h"

static const uint8_t sat_0[2] = {
    0x08, 0x01,
};

static const uint8_t sat_1[2] = {
    0x15, 0x02,
};

static const uint8_t sat_2[2] = {
    0x43, 0xc0,
};

static const uint8_t sat_3[2] = {
    0x01, 0x01,
};

static const uint8_t sat_4[2] = {
    0x6b, 0x00,
};

static const uint8_t sat_5[2] = {
    0x40, 0x06,
};

static const uint8_t sat_6[9] = {
    0x04, 0x84, 0x40, 0x01, 0x8a, 0x38, 0x1e, 0x02, 0x24,
};

static const uint8_t sat_7[2] = {
    0x44, 0x01,
};

static const uint8_t sat_8[2] = {
    0x7c, 0x01,
};

static const uint8_t sat_9[4] = {
    0x0c, 0x7f, 0x02, 0x9e,
};

static const uint8_t sat_10[2] = {
    0x7c, 0x00,
};

static const uint8_t sat_11[2] = {
    0x1e, 0xa4,
};

static const uint8_t sat_12[2] = {
    0x0c, 0xff,
};

static const uint8_t sat_13[8] = {
    0x0f, 0x16, 0x00, 0x00, 0x00, 0xff, 0x00, 0x01,
};

static const uint8_t sat_14[2] = {
    0x05, 0x00,
};

static const uint8_t sat_15[2] = {
    0x04, 0x80,
};

static const uint8_t sat_16[2] = {
    0x08, 0x00,
};

const struct xit_tune_step xit_sat_table[XIT_SAT_STEP_COUNT] = {
    {XIT_TUNE_WRITE, 0x03ccu, 2u, 0xFFu, sat_0},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, sat_1},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, sat_2},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, sat_3},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, sat_4},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, sat_5},
    {XIT_TUNE_WRITE, 0x03c0u, 9u, 0xFFu, sat_6},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, sat_7},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, sat_8},
    {XIT_TUNE_WRITE, 0x03c0u, 4u, 0xFFu, sat_9},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, sat_10},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, sat_11},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, sat_12},
    {XIT_TUNE_WRITE, 0x03c0u, 8u, 2u, sat_13},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, sat_14},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, sat_15},
    {XIT_TUNE_WRITE, 0x03ccu, 2u, 0xFFu, sat_16},
};

/* BRIEF-CCP10: the fixed 9-step satellite postamble that follows
 * the 17-step script (the second fence of analysis 9.2): six 0x2b
 * writes to 0x03c8, the two one-byte 0x01 XDATA toggles of 0xf424
 * and one discarded 0x2a read. It is the tail both BS captures
 * carry after the script's last step, 0x03cc = 08 00. */

static const uint8_t satpost_0[2] = {
    0x00, 0x00,
};

static const uint8_t satpost_1[2] = {
    0xfe, 0x01,
};

static const uint8_t satpost_2[2] = {
    0x00, 0x00,
};

static const uint8_t satpost_3[1] = {
    0x01,
};

static const uint8_t satpost_4[1] = {
    0xa9,
};

static const uint8_t satpost_5[1] = {
    0x00,
};

static const uint8_t satpost_7[2] = {
    0x00, 0x00,
};

static const uint8_t satpost_8[2] = {
    0xc3, 0x00,
};

const struct xit_tune_step xit_sat_post_table[XIT_SAT_POST_STEP_COUNT] = {
    {XIT_TUNE_WRITE, 0x03c8u, 2u, 0xFFu, satpost_0},
    {XIT_TUNE_WRITE, 0x03c8u, 2u, 0xFFu, satpost_1},
    {XIT_TUNE_WRITE, 0x03c8u, 2u, 0xFFu, satpost_2},
    {XIT_TUNE_XDATA, 0xf424u, 1u, 0xFFu, satpost_3},
    {XIT_TUNE_WRITE, 0x03c8u, 1u, 0xFFu, satpost_4},
    {XIT_TUNE_XDATA, 0xf424u, 1u, 0xFFu, satpost_5},
    {XIT_TUNE_READ, 0x03c8u, 1u, 0xFFu, NULL},
    {XIT_TUNE_WRITE, 0x03c8u, 2u, 0xFFu, satpost_7},
    {XIT_TUNE_WRITE, 0x03c8u, 2u, 0xFFu, satpost_8},
};
