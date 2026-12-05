/* GENERATED FILE - do not edit.
 * generator : tools/gen_tables.py 1.0.0
 * table     : terrestrial tune script (fixed preamble, parameterised tune, postamble)
 * source    : docs/XIT-SQR100-usb-analysis.md 8.2
 * document  : docs/XIT-SQR100-usb-analysis.md section 8.2
 * note      : the analysis calls this 'the 21 commands before the tune'; the block lists 22 entries (21 writes + 1 read), replayed in order
 * note      : the 18-byte tune write carries LE24 kHz at data offset 9
 */

#include "xit_generated.h"

static const uint8_t terr_pre_0[2] = {
    0x81, 0xfe,
};

static const uint8_t terr_pre_1[2] = {
    0x08, 0x01,
};

static const uint8_t terr_pre_2[2] = {
    0x01, 0x00,
};

static const uint8_t terr_pre_3[2] = {
    0x74, 0x02,
};

static const uint8_t terr_pre_4[3] = {
    0x87, 0x84, 0x40,
};

static const uint8_t terr_pre_5[4] = {
    0x3c, 0xfc, 0x9c, 0x8f,
};

static const uint8_t terr_pre_6[2] = {
    0x52, 0x00,
};

static const uint8_t terr_pre_7[2] = {
    0x8b, 0x75,
};

static const uint8_t terr_pre_8[2] = {
    0x8d, 0x01,
};

static const uint8_t terr_pre_9[3] = {
    0x91, 0x0a, 0x0c,
};

static const uint8_t terr_pre_10[3] = {
    0x9c, 0x8c, 0x01,
};

static const uint8_t terr_pre_11[2] = {
    0x7c, 0x01,
};

static const uint8_t terr_pre_12[4] = {
    0x5e, 0x6e, 0x02, 0x9e,
};

static const uint8_t terr_pre_13[2] = {
    0x7c, 0x00,
};

static const uint8_t terr_pre_14[2] = {
    0x1e, 0xa4,
};

static const uint8_t terr_pre_15[2] = {
    0x5e, 0xee,
};

static const uint8_t terr_pre_16[7] = {
    0x61, 0x66, 0x01, 0x38, 0x1e, 0x02, 0x24,
};

static const uint8_t terr_pre_17[1] = {
    0x01,
};

static const uint8_t terr_pre_18[1] = {
    0x67,
};

static const uint8_t terr_pre_19[1] = {
    0x00,
};

static const uint8_t terr_pre_21[2] = {
    0x67, 0x00,
};

static const uint8_t terr_tune_0[18] = {
    0x68, 0x00, 0x86, 0x00, 0x0e, 0x33, 0x00, 0x17, 0x1b, 0x00, 0x00, 0x00,
    0xff, 0x00, 0xf1, 0x0f, 0x06, 0x03,
};

static const uint8_t terr_post_0[2] = {
    0x88, 0x00,
};

static const uint8_t terr_post_1[2] = {
    0x87, 0x80,
};

static const uint8_t terr_post_2[2] = {
    0x08, 0x00,
};

static const uint8_t terr_post_3[2] = {
    0x00, 0x00,
};

static const uint8_t terr_post_4[2] = {
    0xfe, 0x01,
};

static const uint8_t terr_post_5[2] = {
    0x00, 0x00,
};

static const uint8_t terr_post_6[1] = {
    0x01,
};

static const uint8_t terr_post_7[1] = {
    0xa9,
};

static const uint8_t terr_post_8[1] = {
    0x00,
};

static const uint8_t terr_post_10[2] = {
    0x00, 0x00,
};

static const uint8_t terr_post_11[2] = {
    0xc3, 0x00,
};

const struct xit_tune_step xit_terr_pre_table[XIT_TERR_PRE_STEP_COUNT] = {
    {XIT_TUNE_WRITE, 0x03c8u, 2u, 0xFFu, terr_pre_0},
    {XIT_TUNE_WRITE, 0x03ccu, 2u, 0xFFu, terr_pre_1},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, terr_pre_2},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, terr_pre_3},
    {XIT_TUNE_WRITE, 0x03c0u, 3u, 0xFFu, terr_pre_4},
    {XIT_TUNE_WRITE, 0x03c0u, 4u, 0xFFu, terr_pre_5},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, terr_pre_6},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, terr_pre_7},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, terr_pre_8},
    {XIT_TUNE_WRITE, 0x03c0u, 3u, 0xFFu, terr_pre_9},
    {XIT_TUNE_WRITE, 0x03c0u, 3u, 0xFFu, terr_pre_10},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, terr_pre_11},
    {XIT_TUNE_WRITE, 0x03c0u, 4u, 0xFFu, terr_pre_12},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, terr_pre_13},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, terr_pre_14},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, terr_pre_15},
    {XIT_TUNE_WRITE, 0x03c0u, 7u, 0xFFu, terr_pre_16},
    {XIT_TUNE_XDATA, 0xf424u, 1u, 0xFFu, terr_pre_17},
    {XIT_TUNE_WRITE, 0x03c0u, 1u, 0xFFu, terr_pre_18},
    {XIT_TUNE_XDATA, 0xf424u, 1u, 0xFFu, terr_pre_19},
    {XIT_TUNE_READ, 0x03c0u, 1u, 0xFFu, NULL},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, terr_pre_21},
};

const struct xit_tune_step xit_terr_tune_table[XIT_TERR_TUNE_STEP_COUNT] = {
    {XIT_TUNE_WRITE, 0x03c0u, 18u, 9u, terr_tune_0},
};

const struct xit_tune_step xit_terr_post_table[XIT_TERR_POST_STEP_COUNT] = {
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, terr_post_0},
    {XIT_TUNE_WRITE, 0x03c0u, 2u, 0xFFu, terr_post_1},
    {XIT_TUNE_WRITE, 0x03ccu, 2u, 0xFFu, terr_post_2},
    {XIT_TUNE_WRITE, 0x03c8u, 2u, 0xFFu, terr_post_3},
    {XIT_TUNE_WRITE, 0x03c8u, 2u, 0xFFu, terr_post_4},
    {XIT_TUNE_WRITE, 0x03c8u, 2u, 0xFFu, terr_post_5},
    {XIT_TUNE_XDATA, 0xf424u, 1u, 0xFFu, terr_post_6},
    {XIT_TUNE_WRITE, 0x03c8u, 1u, 0xFFu, terr_post_7},
    {XIT_TUNE_XDATA, 0xf424u, 1u, 0xFFu, terr_post_8},
    {XIT_TUNE_READ, 0x03c8u, 1u, 0xFFu, NULL},
    {XIT_TUNE_WRITE, 0x03c8u, 2u, 0xFFu, terr_post_10},
    {XIT_TUNE_WRITE, 0x03c8u, 2u, 0xFFu, terr_post_11},
};
