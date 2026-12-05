/* xit_replay.c - replay table accessors and executors.
 *
 * The data lives in the generated sources under src/core/generated (or the
 * build directory, when the tables are generated at build time). This file only walks the tables; it never
 * re-frames, re-addresses or otherwise "corrects" captured bytes.
 */
#include "xit/xit_replay.h"

#include <stddef.h>
#include <stdint.h>

#include "xit/xit_commands.h"
#include "xit/xit_config.h"
#include "xit/xit_frame.h"
#include "xit/xit_log.h"
#include "xit/xit_protocol.h"
#include "xit/xit_tuneconv.h" /* [CCP-14] xit_sessionconv_run_live() */

/* Emitted by tools/gen_tables.py. The counts are compile-time constants so an
 * empty table is visible at build time rather than at run time. */
#include "xit_generated.h"

const struct xit_fw_block *xit_fw_blocks(size_t *count)
{
    if (count != NULL) {
        *count = (size_t)XIT_FW_BLOCK_COUNT;
    }
    return xit_fw_table;
}

const struct xit_init_step *xit_init_steps(size_t *count)
{
    if (count != NULL) {
        *count = (size_t)XIT_INIT_STEP_COUNT;
    }
    return xit_init_table;
}

const struct xit_startup_step *xit_startup_steps(size_t *count)
{
    if (count != NULL) {
        *count = (size_t)XIT_STARTUP_STEP_COUNT;
    }
    return xit_startup_table;
}

/* BRIEF-CCP6 E1: the true-pacing twin of the table above. Both tables carry the
 * same 167 (cmd, args) steps; only delay_ms differs, so xit_replay_startup() has
 * exactly one thing to select. */
const struct xit_startup_step *xit_startup_fulldelay_steps(size_t *count)
{
    if (count != NULL) {
        *count = (size_t)XIT_STARTUP_FULLDELAY_STEP_COUNT;
    }
    return xit_startup_table_fulldelay;
}

const uint8_t *xit_replay_startup_last_delivery(void)
{
    const struct xit_startup_step *steps;
    const uint8_t *last = NULL;
    size_t count = 0u;
    size_t i;

    steps = xit_startup_steps(&count);
    if (steps == NULL) {
        return NULL;
    }
    /* The captured 0x4900 card-data argument block is 24 bytes:
     *   12 02 00 00 49 00 b0 10 <16-byte delivery>
     * The last such step is the one a tune job's replay leaves staged. */
    for (i = 0u; i < count; i++) {
        const struct xit_startup_step *st = &steps[i];

        if (st->cmd != 0x01u || st->args == NULL || st->args_len != 24u) {
            continue;
        }
        if (st->args[4] != 0x49u || st->args[5] != 0x00u ||
            st->args[6] != 0xb0u || st->args[7] != 0x10u) {
            continue;
        }
        last = st->args + 8u;
    }
    return last;
}

int xit_replay_init(struct xit_device *dev, const struct xit_replay_policy *policy)
{
    struct xit_replay_policy p;
    const struct xit_init_step *steps;
    size_t count = 0u;
    size_t i;
    int first_err = XIT_OK;

    if (dev == NULL) {
        return XIT_ERR_ARG;
    }
    steps = xit_init_steps(&count);
    if (steps == NULL || count == 0u) {
        return XIT_ERR_ARG; /* tables were not generated into this build */
    }

    if (policy != NULL) {
        p = *policy;
    } else {
        p.exact_seq = 1u;
        p.stop_on_error = 1u;
        p.use_delays = 0u;
    }

    for (i = 0u; i < count; i++) {
        const struct xit_init_step *st = &steps[i];
        uint8_t frame[XIT_FRAME_MAX];
        uint8_t seq;
        size_t frame_len;
        int rc;

        if (p.use_delays != 0u && st->delay_ms != 0u) {
            (void)xit_device_delay(dev, (uint32_t)st->delay_ms);
        }

        seq = (p.exact_seq != 0u) ? st->seq : dev->next_seq;
        frame_len = xit_frame_build(frame, sizeof(frame), st->cmd, seq, st->args,
                                    (size_t)st->args_len);
        if (frame_len == 0u) {
            rc = XIT_ERR_ARG;
        } else if (p.exact_seq != 0u) {
            rc = xit_device_exec_raw(dev, frame, frame_len, NULL, 0u, NULL);
        } else {
            rc = xit_device_cmd(dev, st->cmd, st->args, (size_t)st->args_len,
                                NULL, 0u, NULL);
        }

        xit_log_event(XIT_LOG_REPLAY, (int)i, (int)st->cmd);

        if (rc != XIT_OK) {
            xit_log_event(XIT_LOG_ERROR, rc, (int)i);
            if (first_err == XIT_OK) {
                first_err = rc;
            }
            if (p.stop_on_error != 0u) {
                return rc;
            }
        }
    }
    return first_err;
}

/* BRIEF-CCP6: the optional session-open response sink. Process-wide like the log
 * hook in xit_log.c and installed once before the replay runs; the core takes no
 * locks, allocates nothing and never formats text (no stdio in the core). */
static xit_replay_response_fn g_response_log;
static void *g_response_log_ctx;

void xit_replay_set_response_log(xit_replay_response_fn fn, void *ctx)
{
    g_response_log = fn;
    g_response_log_ctx = ctx;
}

/* BRIEF-CCP6 E1b: the published Initial Setting Conditions APDU, plaintext:
 * CLA 0x90, INS 0x30, P1 0x00, P2 0x00, 0x00 (ARIB STD-B25 Part 1; the five
 * bytes are the command documented in CCP6-PHASE1.md section 1). It is carried
 * here, not in a generated table: the substitution is a replay-time policy and
 * the tables stay byte-identical to their artifacts. */
#define E1B_APDU_LEN 5u
static const uint8_t g_e1b_apdu[E1B_APDU_LEN] = {0x90u, 0x30u, 0x00u, 0x00u,
                                                 0x00u};

/* BRIEF-CCP6 E1b: builds the substituted argument block for the first 0x34 step.
 * The captured block is [length][data...] with length == args_len - 1, and the
 * first 0x34 step of the startup table carries 05 06 d9 d6 ef 9a: length byte
 * 0x05, five data bytes. Keeping the prefix and replacing exactly those five
 * bytes is the whole substitution - no re-framing, no padding, no length change.
 * A block of any other shape is refused (XIT_ERR_ARG) instead of being
 * reinterpreted, so the experiment cannot degrade into the baseline silently. */
static int e1b_apdu_args(uint8_t *out, size_t cap,
                         const struct xit_startup_step *st)
{
    size_t len = (size_t)st->args_len;
    size_t i;

    if (out == NULL || st->args == NULL || cap < len ||
        len != (size_t)E1B_APDU_LEN + 1u ||
        (size_t)st->args[0] != (size_t)E1B_APDU_LEN) {
        return XIT_ERR_ARG;
    }
    out[0] = st->args[0]; /* the captured length prefix, unchanged */
    for (i = 0u; i < (size_t)E1B_APDU_LEN; i++) {
        out[1u + i] = g_e1b_apdu[i];
    }
    return XIT_OK;
}

/* BRIEF-CCP6 E3a: the standards T=1 I-block the first 9-byte 0x34 write-in is
 * replaced with. A T=1 block is NAD | PCB | LEN | INF | EDC; here LEN is the
 * five-byte published Initial Setting Conditions APDU (the same bytes the E1b
 * path carries):
 *
 *   00 00 05 90 30 00 00 00 a5
 *   NAD PCB LEN INF(90 30 00 00 00) EDC
 *
 * EDC is the LRC, the XOR of the eight preceding block bytes:
 *   0x00 ^ 0x00 ^ 0x05 ^ 0x90 ^ 0x30 ^ 0x00 ^ 0x00 ^ 0x00 = 0xa5.
 * The builder derives that byte from the block it actually writes instead of
 * hard-coding it, so the emitted block cannot disagree with the published APDU;
 * the test pins the resulting 0xa5. The captured 0x09 argument length prefix is
 * kept (it is the 0x34 argument's own length byte, not part of the T=1 block),
 * so the argument block stays ten bytes and nothing re-frames. */
#define E3_T1_BLOCK_LEN 9u
#define E3_T1_INF_LEN 5u
#define E3_T1_NAD 0x00u
#define E3_T1_PCB 0x00u

static int e3_t1_args(uint8_t *out, size_t cap,
                      const struct xit_startup_step *st)
{
    size_t len = (size_t)st->args_len;
    size_t i;
    uint8_t edc = 0u;

    if (out == NULL || st->args == NULL ||
        cap < (size_t)E3_T1_BLOCK_LEN + 1u ||
        len != (size_t)E3_T1_BLOCK_LEN + 1u ||
        st->args[0] != (uint8_t)E3_T1_BLOCK_LEN) {
        return XIT_ERR_ARG;
    }
    out[0] = st->args[0]; /* captured 0x09 argument length prefix, unchanged */
    out[1] = E3_T1_NAD;
    out[2] = E3_T1_PCB;
    out[3] = (uint8_t)E3_T1_INF_LEN;
    for (i = 0u; i < (size_t)E3_T1_INF_LEN; i++) {
        out[4u + i] = g_e1b_apdu[i]; /* the published APDU, shared constant */
    }
    /* EDC/LRC over the eight block bytes before it (out[1] .. out[8]). */
    for (i = 1u; i < (size_t)E3_T1_BLOCK_LEN; i++) {
        edc = (uint8_t)(edc ^ out[i]);
    }
    out[E3_T1_BLOCK_LEN] = edc;
    return XIT_OK;
}

/* BRIEF-CCP6 E2X: the transplanted D1 payload - the bs capture's sixteen
 * session-specific delivery data bytes (CCP6-E2-DESK P1/P4: app D1
 * b0 87 61 a3 5e 40 26 eb aa d4 85 6a 8b b1 cf a8, bs D1
 * b8 94 24 a3 56 53 63 eb a2 c7 c0 6a 83 a2 8a a8). It is carried here, not in
 * a generated table: the transplant is a replay-time policy and the tables stay
 * byte-identical to their artifacts. */
#define E2X_D1_LEN 16u
static const uint8_t g_e2x_d1_bs[E2X_D1_LEN] = {
    0xb8u, 0x94u, 0x24u, 0xa3u, 0x56u, 0x53u, 0x63u, 0xebu,
    0xa2u, 0xc7u, 0xc0u, 0x6au, 0x83u, 0xa2u, 0x8au, 0xa8u,
};

/* BRIEF-CCP6 E2X: the delivery's framing/header, carried over unchanged. The
 * argument block of a cmd 0x4900 card-data delivery is 24 bytes:
 *
 *   12               argument length prefix (0x12 = 18 payload bytes)
 *   02 00 00         capture-constant header bytes
 *   49 00            the XDATA address 0x4900, little-endian
 *   b0 10            first two payload bytes, capture-constant
 *   <16 bytes>       the session-specific D1/D2 data - the only thing E2X swaps
 *
 * so "the framing/header 12 02 00 00 49 00 b0 10 is unchanged" is checked byte
 * by byte and the substitution has no other degree of freedom. */
#define E2X_D1_BLOCK_LEN 24u
#define E2X_D1_HDR_LEN 8u
static const uint8_t g_e2x_d1_hdr[E2X_D1_HDR_LEN] = {
    0x12u, 0x02u, 0x00u, 0x00u, 0x49u, 0x00u, 0xb0u, 0x10u,
};

/* BRIEF-CCP6 E2X: builds the transplanted argument block for the first 0x4900
 * delivery. The captured block is validated against g_e2x_d1_hdr first and then
 * copied header-for-header; only the last sixteen bytes are replaced. A block of
 * any other shape is refused (XIT_ERR_ARG) instead of being reinterpreted, so the
 * experiment cannot degrade into the baseline silently. */
static int e2x_d1_args(uint8_t *out, size_t cap,
                       const struct xit_startup_step *st)
{
    size_t len = (size_t)st->args_len;
    size_t i;

    if (out == NULL || st->args == NULL || cap < len ||
        len != (size_t)E2X_D1_BLOCK_LEN) {
        return XIT_ERR_ARG;
    }
    for (i = 0u; i < (size_t)E2X_D1_HDR_LEN; i++) {
        if (st->args[i] != g_e2x_d1_hdr[i]) {
            return XIT_ERR_ARG; /* not the delivery shape: do not guess */
        }
        out[i] = st->args[i]; /* framing/header, unchanged */
    }
    for (i = 0u; i < (size_t)E2X_D1_LEN; i++) {
        out[(size_t)E2X_D1_HDR_LEN + i] = g_e2x_d1_bs[i];
    }
    return XIT_OK;
}

int xit_replay_startup(struct xit_device *dev,
                       const struct xit_replay_policy *policy)
{
    struct xit_replay_policy p;
    const struct xit_startup_step *steps;
    size_t count = 0u;
    size_t i;
    size_t e1b_step;
    size_t e3_step;
    size_t e2x_step;
    int report;

    if (dev == NULL) {
        return XIT_ERR_ARG;
    }

    if (policy != NULL) {
        p = *policy;
    } else {
        p.exact_seq = 0u;
        p.stop_on_error = 1u;
        p.use_delays = 0u;
        p.log_responses = 0u;
        p.startup_full_delays = 0u;
        p.e1b_apdu = 0u;
        p.e3_apdu_t1 = 0u;
        p.e2x_d1_bs = 0u;
        p.live_conv = 0u;
    }

    /* BRIEF-CCP6 E1: the pacing policy selects the table, and nothing else does.
     * Both tables hold the same 167 steps in the same order with the same
     * (cmd, args) bytes, so switching tables cannot change a wire byte; the
     * per-step values are used exactly as written, because this path and the
     * device layer apply no cap (the 250 ms figure belonged to the CCP-4
     * artifact, not to the replay). */
    steps = (p.startup_full_delays != 0u) ? xit_startup_fulldelay_steps(&count)
                                          : xit_startup_steps(&count);
    if (steps == NULL || count == 0u) {
        return XIT_ERR_ARG; /* tables were not generated into this build */
    }

    /* BRIEF-CCP14: the live conversation replaces steps 108..156 wholesale,
     * so it cannot compose with the policies that act on that segment (the
     * two APDU substitutions), on the first delivery's neighbourhood
     * (E2X), or on the choice of table (full delays): refuse the
     * combination rather than guess. The split itself is validated here,
     * before anything is sent: step 108 must be the prologue doorbell
     * write and step 156 the conversation's last CARD_READ (20 bytes),
     * in the captured shapes; a regenerated table that disagrees fails
     * loudly instead of being half-replaced. */
    if (p.live_conv != 0u) {
        static const uint8_t first_args[7] = {0x01u, 0x02u, 0x00u, 0x00u,
                                              0xd8u, 0xe9u, 0x01u};
        size_t k;
        int shape_ok = 1;

        if (p.startup_full_delays != 0u || p.e1b_apdu != 0u ||
            p.e3_apdu_t1 != 0u || p.e2x_d1_bs != 0u) {
            return XIT_ERR_ARG;
        }
        if (count <= 156u) {
            return XIT_ERR_ARG;
        }
        if (steps[108].cmd != XIT_CMD_WRITE_MEM ||
            (size_t)steps[108].args_len != sizeof(first_args)) {
            shape_ok = 0;
        } else {
            for (k = 0u; k < sizeof(first_args); k++) {
                if (steps[108].args[k] != first_args[k]) {
                    shape_ok = 0;
                    break;
                }
            }
        }
        /* Interior spot-pins: the ATR read (step 129) and the first
         * CARD_WRITE (step 133) bracket the segment's own structure, so a
         * regeneration that shifts the segment's interior is caught too. */
        if (steps[129].cmd != XIT_CMD_CARD_READ ||
            (size_t)steps[129].args_len != 1u || steps[129].args[0] != 0x0du ||
            steps[133].cmd != XIT_CMD_CARD_WRITE ||
            (size_t)steps[133].args_len != 6u) {
            shape_ok = 0;
        }
        if (steps[156].cmd != XIT_CMD_CARD_READ ||
            (size_t)steps[156].args_len != 1u || steps[156].args[0] != 0x14u) {
            shape_ok = 0;
        }
        if (shape_ok == 0) {
            return XIT_ERR_ARG;
        }
    }

    /* BRIEF-CCP6 E1b: locate the one step the substitution applies to BEFORE
     * anything is sent. The rule is "the first cmd 0x34 step in artifact order",
     * not a baked-in index, so it keeps holding if the table is ever
     * regenerated; a table with no 0x34 step cannot run this experiment and is
     * refused rather than replayed as the baseline. The block shape is validated
     * here for the same reason: refusing inside the loop would waste the 133
     * steps before it. */
    e1b_step = (size_t)-1;
    if (p.e1b_apdu != 0u) {
        uint8_t check[XIT_ARGS_MAX];

        for (i = 0u; i < count; i++) {
            if (steps[i].cmd == XIT_CMD_CARD_WRITE) {
                e1b_step = i;
                break;
            }
        }
        if (e1b_step == (size_t)-1 ||
            e1b_apdu_args(check, sizeof(check), &steps[e1b_step]) != XIT_OK) {
            return XIT_ERR_ARG;
        }
    }

    /* BRIEF-CCP6 E3a: locate the first cmd 0x34 step carrying a NINE-byte data
     * block (argument length 10 = the 0x09 prefix + nine data bytes) BEFORE
     * anything is sent. The 5-byte slot (argument length 6) is deliberately not a
     * candidate, so e1b_apdu's step can never be selected by this flag; the later
     * 9-byte write-in is skipped by the one-shot break. A table with no such step,
     * or whose first one is not in the [0x09][nine bytes] shape, is refused
     * rather than replayed as the baseline. The two pre-scans are independent:
     * either flag may be used alone or both together, and each then refuses only
     * on its own step. */
    e3_step = (size_t)-1;
    if (p.e3_apdu_t1 != 0u) {
        uint8_t check[XIT_ARGS_MAX];

        for (i = 0u; i < count; i++) {
            if (steps[i].cmd == XIT_CMD_CARD_WRITE &&
                (size_t)steps[i].args_len == (size_t)E3_T1_BLOCK_LEN + 1u) {
                e3_step = i;
                break;
            }
        }
        if (e3_step == (size_t)-1 ||
            e3_t1_args(check, sizeof(check), &steps[e3_step]) != XIT_OK) {
            return XIT_ERR_ARG;
        }
    }

    /* BRIEF-CCP6 E2X: locate the FIRST cmd 0x4900 card-data delivery BEFORE
     * anything is sent, exactly as the two pre-scans above do. The rule is "the
     * first delivery in artifact order", not a baked-in index, so it keeps
     * holding if the table is ever regenerated; the 24-argument-byte filter rules
     * out every step that is not a card-data delivery, and the one-shot break makes
     * the FIRST delivery (D1) the only candidate, so the second one (D2) can never
     * be selected. A table without such a step, or whose first one is not in the
     * [0x12][02 00 00][49 00][b0 10][16 bytes] shape, is refused rather than
     * replayed as the baseline. The three pre-scans are independent: any flag may
     * be used alone or together with the others, and each then refuses only on its
     * own step. */
    e2x_step = (size_t)-1;
    if (p.e2x_d1_bs != 0u) {
        uint8_t check[XIT_ARGS_MAX];

        for (i = 0u; i < count; i++) {
            if (steps[i].cmd == XIT_CMD_WRITE_MEM &&
                (size_t)steps[i].args_len == (size_t)E2X_D1_BLOCK_LEN) {
                e2x_step = i;
                break;
            }
        }
        if (e2x_step == (size_t)-1 ||
            e2x_d1_args(check, sizeof(check), &steps[e2x_step]) != XIT_OK) {
            return XIT_ERR_ARG;
        }
    }

    /* BRIEF-CCP6: the payload is only copied out of the command engine when the
     * host both asked for it (policy flag) and installed a sink; otherwise this
     * replay runs exactly the pre-CCP6 path with data == NULL. */
    report = (p.log_responses != 0u && g_response_log != NULL) ? 1 : 0;

    for (i = 0u; i < count; i++) {
        const struct xit_startup_step *st = &steps[i];
        uint8_t frame[XIT_FRAME_MAX];
        uint8_t payload[XIT_FRAME_MAX];
        uint8_t subst[XIT_ARGS_MAX];
        const uint8_t *args = st->args;
        size_t args_len = (size_t)st->args_len;
        size_t payload_len = 0u;
        size_t frame_len;
        int rc;

        if (p.live_conv != 0u && i == 108u) {
            /* BRIEF-CCP14: the conversation segment runs procedurally and
             * the walk resumes at step 157. The driver reports through
             * this replay's own sink (when one is installed and the
             * policy asked for it), numbered from the split index so
             * its lines align with the table steps around it. */
            rc = xit_sessionconv_run_live(dev,
                                          (report != 0) ? g_response_log
                                                        : NULL,
                                          g_response_log_ctx, i);
            if (rc != XIT_OK) {
                xit_log_event(XIT_LOG_ERROR, rc, (int)i);
                return rc;
            }
            i = 156u;
            continue;
        }

        if (p.use_delays != 0u && st->delay_ms != 0u) {
            (void)xit_device_delay(dev, (uint32_t)st->delay_ms);
        }

        if (i == e1b_step) {
            /* BRIEF-CCP6 E1b: the one-shot payload substitution. It swaps the
             * argument bytes only: the command, the running sequence byte, the
             * argument length, the delay and the position in the replay are all
             * the captured ones. Nothing is written back to the table. */
            rc = e1b_apdu_args(subst, sizeof(subst), st);
            if (rc != XIT_OK) {
                xit_log_event(XIT_LOG_ERROR, rc, (int)i);
                return rc;
            }
            args = subst;
        }

        if (i == e3_step) {
            /* BRIEF-CCP6 E3a: the one-shot T=1 substitution at the first 9-byte
             * card write-in. Like E1b it swaps the argument bytes only: the
             * command, the running sequence byte, the argument length (ten
             * bytes), the delay and the position in the replay are the captured
             * ones, and nothing is written back to the table. */
            rc = e3_t1_args(subst, sizeof(subst), st);
            if (rc != XIT_OK) {
                xit_log_event(XIT_LOG_ERROR, rc, (int)i);
                return rc;
            }
            args = subst;
        }

        if (i == e2x_step) {
            /* BRIEF-CCP6 E2X: the one-shot D1 transplant. Like the two
             * substitutions above it swaps argument bytes only: the command, the
             * running sequence byte, the argument length (24 bytes), the delay
             * and the position in the replay are the captured ones, and nothing
             * is written back to the table. The builder re-derives the block from
             * the table (not from `subst`), so it cannot compose with another
             * substitution's bytes even if all three flags are set. */
            rc = e2x_d1_args(subst, sizeof(subst), st);
            if (rc != XIT_OK) {
                xit_log_event(XIT_LOG_ERROR, rc, (int)i);
                return rc;
            }
            args = subst;
        }

        /* Build first, exactly as the running-sequence path of
         * xit_replay_init() does, so a malformed step fails before anything
         * reaches the wire; the transport then frames the identical bytes with
         * the same running sequence byte. */
        frame_len = xit_frame_build(frame, sizeof(frame), st->cmd, dev->next_seq,
                                    args, args_len);
        if (frame_len == 0u) {
            rc = XIT_ERR_ARG;
        } else if (report != 0) {
            /* BRIEF-CCP6: keep the response payload for the diagnostic. The
             * buffer is the full frame bound, so a legal payload cannot fail
             * with XIT_ERR_SPACE and the returned rc is the same as below. */
            rc = xit_device_cmd(dev, st->cmd, args, args_len,
                                payload, sizeof(payload), &payload_len);
        } else {
            /* data == NULL: the response payload is discarded, not inspected. */
            rc = xit_device_cmd(dev, st->cmd, args, args_len,
                                NULL, 0u, NULL);
        }

        xit_log_event(XIT_LOG_REPLAY, (int)i, (int)st->cmd);

        if (rc != XIT_OK) {
            /* A non-zero response status is XIT_ERR_STATUS with the byte in
             * dev->last_status; a transport error is that error. Either way the
             * experiment stops here: no step may be skipped, retried or
             * reordered, and no response line is reported for it (the CCP-5
             * `last response` diagnostic owns the refusal frame). */
            xit_log_event(XIT_LOG_ERROR, rc, (int)i);
            return rc;
        }

        if (report != 0) {
            g_response_log(g_response_log_ctx, i, st->cmd,
                           (payload_len != 0u) ? payload : NULL, payload_len);
        }
    }
    return XIT_OK;
}

int xit_replay_firmware(struct xit_device *dev)
{
    const struct xit_fw_block *blocks;
    size_t count = 0u;
    size_t i;

    if (dev == NULL) {
        return XIT_ERR_ARG;
    }
    blocks = xit_fw_blocks(&count);
    if (blocks == NULL || count == 0u) {
        return XIT_ERR_ARG;
    }

    for (i = 0u; i < count; i++) {
        const struct xit_fw_block *b = &blocks[i];
        uint8_t frame[XIT_FRAME_MAX];
        size_t frame_len;
        int rc;

        frame_len = xit_cmd_block_write(frame, sizeof(frame), dev->next_seq,
                                        b->flag, b->addr, b->payload,
                                        (size_t)b->len);
        if (frame_len == 0u) {
            return XIT_ERR_ARG;
        }
        rc = xit_device_exec_raw(dev, frame, frame_len, NULL, 0u, NULL);
        if (rc != XIT_OK) {
            xit_log_event(XIT_LOG_ERROR, rc, (int)i);
            return rc;
        }
    }
    return XIT_OK;
}
