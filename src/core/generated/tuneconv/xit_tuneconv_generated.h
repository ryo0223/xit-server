/* GENERATED FILE - do not edit.
 * generator : tools/ccp7_extract.py 1.0.0
 * table     : xit_tuneconv_tables (BRIEF-CCP7)
 * source    : artifacts/ccp7-tuneconv-terrestrial.txt
 *             artifacts/ccp7-tuneconv-satellite.txt
 *
 * Prose about this table lives in src/core/include/xit/xit_tuneconv.h; this
 * file is only the generated data contract (counts, insert indices, externs),
 * so that regenerating it is a byte-exact operation.
 */
#ifndef XIT_TUNECONV_GENERATED_H
#define XIT_TUNECONV_GENERATED_H

#include <stddef.h>
#include <stdint.h>

#include "xit/xit_tuneconv.h"

#define XIT_TUNECONV_TERR_INSERT_INDEX 79u
#define XIT_TUNECONV_BS_INSERT_INDEX 79u
#define XIT_TUNECONV_TERR_STEP_COUNT 53u
#define XIT_TUNECONV_BS_STEP_COUNT 35u
#define XIT_TUNECONV_TERR_POLL_BLOCKS 11u
#define XIT_TUNECONV_BS_POLL_BLOCKS 5u

extern const struct xit_tuneconv_step
xit_tuneconv_terr_table[XIT_TUNECONV_TERR_STEP_COUNT];
extern const struct xit_tuneconv_step
xit_tuneconv_bs_table[XIT_TUNECONV_BS_STEP_COUNT];

#endif /* XIT_TUNECONV_GENERATED_H */
