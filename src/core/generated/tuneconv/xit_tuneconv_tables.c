/* GENERATED FILE - do not edit.
 * generator : tools/ccp7_extract.py 1.0.0
 * table     : xit_tuneconv_tables (BRIEF-CCP7)
 * source    : artifacts/ccp7-tuneconv-terrestrial.txt
 *             artifacts/ccp7-tuneconv-satellite.txt
 *
 * Every row is one captured OUT frame: `cmd` is the captured command byte,
 * `args` the captured argument block (frame bytes 4..len-3) replayed verbatim,
 * `args_len` its length. No row carries a sequence byte: the conversation is
 * reframed with the device's running sequence, like the CCP-4 session-open
 * table. Identical argument blocks share one array. Prose about this table
 * lives in src/core/include/xit/xit_tuneconv.h.
 */
#include "xit_tuneconv_generated.h"

/* --- terrestrial (53 frames) --- */

static const uint8_t tuneconv_terr_args_1[] = {0x01u, 0x02u, 0x00u, 0x00u, 0xd8u, 0xe9u, 0x01u};
static const uint8_t tuneconv_terr_args_2[] = {0x01u, 0x02u, 0x00u, 0x00u, 0xd8u, 0xe8u, 0x00u};
static const uint8_t tuneconv_terr_args_3[] = {0x01u, 0x02u, 0x00u, 0x00u, 0xd8u, 0xe6u};
static const uint8_t tuneconv_terr_args_4[] = {0x01u, 0x02u, 0x00u, 0x00u, 0x49u, 0x53u, 0x00u};
static const uint8_t tuneconv_terr_args_5[] = {0x01u, 0x02u, 0x00u, 0x00u, 0x49u, 0x65u, 0x01u};
static const uint8_t tuneconv_terr_args_6[] = {0x09u, 0xcfu, 0x29u, 0xd8u, 0x94u, 0x1bu, 0x26u, 0x69u, 0x9bu, 0x80u};
static const uint8_t tuneconv_terr_args_7[] = {0x02u, 0x02u, 0x00u, 0x00u, 0x49u, 0x56u};
static const uint8_t tuneconv_terr_args_8[] = {0x03u, 0x02u, 0x00u, 0x00u, 0x49u, 0x00u, 0xb1u, 0x00u, 0x03u};
static const uint8_t tuneconv_terr_args_9[] = {0x03u};
static const uint8_t tuneconv_terr_args_10[] = {0x03u, 0x02u, 0x00u, 0x00u, 0x49u, 0x00u, 0xb1u, 0x00u, 0x3eu};
static const uint8_t tuneconv_terr_args_11[] = {0x30u};
static const uint8_t tuneconv_terr_args_12[] = {0x0eu};
static const uint8_t tuneconv_terr_args_13[] = {0x09u, 0x9fu, 0x49u, 0xd9u, 0x2bu, 0x26u, 0xa0u, 0x5cu, 0x65u, 0xecu};
static const uint8_t tuneconv_terr_args_14[] = {0x03u, 0x02u, 0x00u, 0x00u, 0x49u, 0x00u, 0xb1u, 0x00u, 0x14u};
static const uint8_t tuneconv_terr_args_15[] = {0x14u};

const struct xit_tuneconv_step
xit_tuneconv_terr_table[XIT_TUNECONV_TERR_STEP_COUNT] = {
    {0x01u, 7u, tuneconv_terr_args_1},
    {0x01u, 7u, tuneconv_terr_args_2},
    {0x00u, 6u, tuneconv_terr_args_3},
    {0x01u, 7u, tuneconv_terr_args_4},
    {0x01u, 7u, tuneconv_terr_args_5},
    {0x34u, 10u, tuneconv_terr_args_6},
    {0x00u, 6u, tuneconv_terr_args_7},
    {0x01u, 9u, tuneconv_terr_args_8},
    {0x33u, 1u, tuneconv_terr_args_9},
    {0x00u, 6u, tuneconv_terr_args_7},
    {0x00u, 6u, tuneconv_terr_args_7},
    {0x01u, 9u, tuneconv_terr_args_10},
    {0x33u, 1u, tuneconv_terr_args_11},
    {0x33u, 1u, tuneconv_terr_args_12},
    {0x01u, 7u, tuneconv_terr_args_4},
    {0x01u, 7u, tuneconv_terr_args_5},
    {0x34u, 10u, tuneconv_terr_args_13},
    {0x00u, 6u, tuneconv_terr_args_7},
    {0x01u, 9u, tuneconv_terr_args_8},
    {0x33u, 1u, tuneconv_terr_args_9},
    {0x00u, 6u, tuneconv_terr_args_7},
    {0x01u, 9u, tuneconv_terr_args_14},
    {0x33u, 1u, tuneconv_terr_args_15},
    {0x01u, 7u, tuneconv_terr_args_1},
    {0x01u, 7u, tuneconv_terr_args_2},
    {0x00u, 6u, tuneconv_terr_args_3},
    {0x01u, 7u, tuneconv_terr_args_1},
    {0x01u, 7u, tuneconv_terr_args_2},
    {0x00u, 6u, tuneconv_terr_args_3},
    {0x01u, 7u, tuneconv_terr_args_1},
    {0x01u, 7u, tuneconv_terr_args_2},
    {0x00u, 6u, tuneconv_terr_args_3},
    {0x01u, 7u, tuneconv_terr_args_1},
    {0x01u, 7u, tuneconv_terr_args_2},
    {0x00u, 6u, tuneconv_terr_args_3},
    {0x01u, 7u, tuneconv_terr_args_1},
    {0x01u, 7u, tuneconv_terr_args_2},
    {0x00u, 6u, tuneconv_terr_args_3},
    {0x01u, 7u, tuneconv_terr_args_1},
    {0x01u, 7u, tuneconv_terr_args_2},
    {0x00u, 6u, tuneconv_terr_args_3},
    {0x01u, 7u, tuneconv_terr_args_1},
    {0x01u, 7u, tuneconv_terr_args_2},
    {0x00u, 6u, tuneconv_terr_args_3},
    {0x01u, 7u, tuneconv_terr_args_1},
    {0x01u, 7u, tuneconv_terr_args_2},
    {0x00u, 6u, tuneconv_terr_args_3},
    {0x01u, 7u, tuneconv_terr_args_1},
    {0x01u, 7u, tuneconv_terr_args_2},
    {0x00u, 6u, tuneconv_terr_args_3},
    {0x01u, 7u, tuneconv_terr_args_1},
    {0x01u, 7u, tuneconv_terr_args_2},
    {0x00u, 6u, tuneconv_terr_args_3},
};

/* --- satellite (35 frames) --- */

static const uint8_t tuneconv_bs_args_1[] = {0x01u, 0x02u, 0x00u, 0x00u, 0xd8u, 0xe9u, 0x01u};
static const uint8_t tuneconv_bs_args_2[] = {0x01u, 0x02u, 0x00u, 0x00u, 0xd8u, 0xe8u, 0x00u};
static const uint8_t tuneconv_bs_args_3[] = {0x01u, 0x02u, 0x00u, 0x00u, 0xd8u, 0xe6u};
static const uint8_t tuneconv_bs_args_4[] = {0x01u, 0x02u, 0x00u, 0x00u, 0x49u, 0x53u, 0x00u};
static const uint8_t tuneconv_bs_args_5[] = {0x01u, 0x02u, 0x00u, 0x00u, 0x49u, 0x65u, 0x01u};
static const uint8_t tuneconv_bs_args_6[] = {0x09u, 0x80u, 0x00u, 0xb2u, 0x50u, 0xabu, 0xc5u, 0xeeu, 0x90u, 0xdeu};
static const uint8_t tuneconv_bs_args_7[] = {0x02u, 0x02u, 0x00u, 0x00u, 0x49u, 0x56u};
static const uint8_t tuneconv_bs_args_8[] = {0x03u, 0x02u, 0x00u, 0x00u, 0x49u, 0x00u, 0xb1u, 0x00u, 0x03u};
static const uint8_t tuneconv_bs_args_9[] = {0x03u};
static const uint8_t tuneconv_bs_args_10[] = {0x03u, 0x02u, 0x00u, 0x00u, 0x49u, 0x00u, 0xb1u, 0x00u, 0x3eu};
static const uint8_t tuneconv_bs_args_11[] = {0x30u};
static const uint8_t tuneconv_bs_args_12[] = {0x0eu};
static const uint8_t tuneconv_bs_args_13[] = {0x09u, 0xa7u, 0x88u, 0x49u, 0x52u, 0x55u, 0xfbu, 0x6eu, 0xa4u, 0x21u};
static const uint8_t tuneconv_bs_args_14[] = {0x03u, 0x02u, 0x00u, 0x00u, 0x49u, 0x00u, 0xb1u, 0x00u, 0x14u};
static const uint8_t tuneconv_bs_args_15[] = {0x14u};

const struct xit_tuneconv_step
xit_tuneconv_bs_table[XIT_TUNECONV_BS_STEP_COUNT] = {
    {0x01u, 7u, tuneconv_bs_args_1},
    {0x01u, 7u, tuneconv_bs_args_2},
    {0x00u, 6u, tuneconv_bs_args_3},
    {0x01u, 7u, tuneconv_bs_args_4},
    {0x01u, 7u, tuneconv_bs_args_5},
    {0x34u, 10u, tuneconv_bs_args_6},
    {0x00u, 6u, tuneconv_bs_args_7},
    {0x01u, 9u, tuneconv_bs_args_8},
    {0x33u, 1u, tuneconv_bs_args_9},
    {0x00u, 6u, tuneconv_bs_args_7},
    {0x00u, 6u, tuneconv_bs_args_7},
    {0x01u, 9u, tuneconv_bs_args_10},
    {0x33u, 1u, tuneconv_bs_args_11},
    {0x33u, 1u, tuneconv_bs_args_12},
    {0x01u, 7u, tuneconv_bs_args_4},
    {0x01u, 7u, tuneconv_bs_args_5},
    {0x34u, 10u, tuneconv_bs_args_13},
    {0x00u, 6u, tuneconv_bs_args_7},
    {0x01u, 9u, tuneconv_bs_args_8},
    {0x33u, 1u, tuneconv_bs_args_9},
    {0x00u, 6u, tuneconv_bs_args_7},
    {0x01u, 9u, tuneconv_bs_args_14},
    {0x33u, 1u, tuneconv_bs_args_15},
    {0x01u, 7u, tuneconv_bs_args_1},
    {0x01u, 7u, tuneconv_bs_args_2},
    {0x00u, 6u, tuneconv_bs_args_3},
    {0x01u, 7u, tuneconv_bs_args_1},
    {0x01u, 7u, tuneconv_bs_args_2},
    {0x00u, 6u, tuneconv_bs_args_3},
    {0x01u, 7u, tuneconv_bs_args_1},
    {0x01u, 7u, tuneconv_bs_args_2},
    {0x00u, 6u, tuneconv_bs_args_3},
    {0x01u, 7u, tuneconv_bs_args_1},
    {0x01u, 7u, tuneconv_bs_args_2},
    {0x00u, 6u, tuneconv_bs_args_3},
};
