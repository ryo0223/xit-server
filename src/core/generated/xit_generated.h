/* GENERATED FILE - do not edit.
 * generator : tools/gen_tables.py 1.0.0
 * table     : counts and extern declarations
 * source    : artifacts/xit-fw-blocks.txt, artifacts/xit-init-trace.txt + artifacts/xit-fw-blocks.txt, docs/XIT-SQR100-usb-analysis.md 8.2/9.2, artifacts/ccp3-pretune-terrestrial.txt + artifacts/ccp3-pretune-satellite.txt, artifacts/ccp4-startup-app.txt + artifacts/ccp6-startup-fulldelay.txt
 */
#ifndef XIT_GENERATED_H
#define XIT_GENERATED_H

#include <stddef.h>
#include <stdint.h>

#include "xit/xit_replay.h"
#include "xit/xit_tune.h"

#define XIT_FW_BLOCK_COUNT 186u
extern const struct xit_fw_block xit_fw_table[XIT_FW_BLOCK_COUNT];

#define XIT_INIT_STEP_COUNT 408u
extern const struct xit_init_step xit_init_table[XIT_INIT_STEP_COUNT];

#define XIT_TERR_PRE_STEP_COUNT 22u
extern const struct xit_tune_step xit_terr_pre_table[XIT_TERR_PRE_STEP_COUNT];

#define XIT_TERR_TUNE_STEP_COUNT 1u
extern const struct xit_tune_step xit_terr_tune_table[XIT_TERR_TUNE_STEP_COUNT];

#define XIT_TERR_POST_STEP_COUNT 12u
extern const struct xit_tune_step xit_terr_post_table[XIT_TERR_POST_STEP_COUNT];

#define XIT_SAT_STEP_COUNT 17u
extern const struct xit_tune_step xit_sat_table[XIT_SAT_STEP_COUNT];

#define XIT_SAT_POST_STEP_COUNT 9u
extern const struct xit_tune_step xit_sat_post_table[XIT_SAT_POST_STEP_COUNT];

/* BRIEF-CCP3: the pre-tune demod block that follows band select and
 * precedes the run-up. It keeps its own step type for its per-band
 * artifact tables and the CCP-7 insert point. As of BRIEF-CCP9 the
 * tune step type covers all three command forms too: 0x2b register
 * writes, 0x2a register reads and 0x01 one-byte XDATA writes. */
enum xit_pretune_op {
    XIT_PRETUNE_REGW = 0,  /* 0x2b write of len bytes at addr      */
    XIT_PRETUNE_REGR = 1,  /* 0x2a read of len bytes; value dropped */
    XIT_PRETUNE_XDATA = 2  /* 0x01 write of data[0] at addr         */
};

struct xit_pretune_step {
    uint8_t op;
    uint16_t addr; /* every captured XDATA address fits 16 bits */
    uint8_t len;
    const uint8_t *data;
};

#define XIT_TERR_PRETUNE_STEP_COUNT 184u
extern const struct xit_pretune_step
xit_terr_pretune_table[XIT_TERR_PRETUNE_STEP_COUNT];

#define XIT_SAT_PRETUNE_STEP_COUNT 157u
extern const struct xit_pretune_step
xit_sat_pretune_table[XIT_SAT_PRETUNE_STEP_COUNT];

/* BRIEF-CCP4: the 167-event session-open (startup phase) replayed
 * verbatim from artifacts/ccp4-startup-app.txt after the init replay
 * and before band select. There is no captured sequence byte here
 * (`seq` in xit_init_step): the session-open replay reframes every
 * command with the device's running sequence, exactly as the
 * xit_replay_init() running-sequence path does. `args` points at static
 * data and is never NULL (every captured event carries args). */
struct xit_startup_step {
    uint8_t cmd;
    uint8_t args_len;
    uint16_t delay_ms;
    const uint8_t *args;
};

#define XIT_STARTUP_STEP_COUNT 167u
extern const struct xit_startup_step xit_startup_table[XIT_STARTUP_STEP_COUNT];

/* BRIEF-CCP6 E1: the full-delay (uncapped) variant of the same 167
 * steps. (cmd, args) are the capped table's byte for byte; only
 * delay_ms differs, at the three steps the CCP-4 artifact capped at
 * 250 ms (1 = 5009 ms, 157 = 551 ms, 160 = 631 ms). Selected by
 * xit_replay_policy.startup_full_delays (runner flag
 * --startup-full-delays). The values are honoured as written: the
 * replay path has no 250 ms cap, so this table is the only pacing
 * variable in the BRIEF-CCP6-PHASE2 E1 experiment. */
#define XIT_STARTUP_FULLDELAY_STEP_COUNT 167u
extern const struct xit_startup_step
xit_startup_table_fulldelay[XIT_STARTUP_FULLDELAY_STEP_COUNT];

#endif /* XIT_GENERATED_H */
