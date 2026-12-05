/* xit_replay.h - replay tables and their executors.
 *
 * Three tables, all generated (src/core/generated, see tools/gen_tables.py):
 *   - the 186 captured 0x29 firmware block writes [A 4.5, A 5], [V1A];
 *   - the 408-step plug-in init sequence with its captured sequence bytes and
 *     trace-derived delays [A 5], artifacts/xit-init-trace.txt;
 *   - the 167-event session-open (startup phase) of an application session,
 *     replayed verbatim with the device's running sequence (BRIEF-CCP4),
 *     artifacts/ccp4-startup-app.txt;
 *   - the same 167 session-open steps with the capture's true, uncapped delays
 *     (BRIEF-CCP6 E1), artifacts/ccp6-startup-fulldelay.txt.
 *
 * The init table is the default bring-up path: exact replay, captured sequence
 * bytes, no invented commands. See docs/IMPLEMENTATION-NOTES.md sections 2 and 7.
 */
#ifndef XIT_REPLAY_H
#define XIT_REPLAY_H

#include <stddef.h>
#include <stdint.h>

#include "xit/xit_device.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One captured firmware block write. `flag` is carried verbatim, including the
 * 0x02 at block index 21 whose meaning is unknown [V1A]. `payload` points at
 * static data; it is never modified. */
struct xit_fw_block {
    uint16_t addr;
    uint8_t flag;
    uint8_t len;
    const uint8_t *payload;
};

/* One captured init command. `seq` is the sequence byte observed in the capture;
 * `delay_ms` is the gap to the previous step taken from the trace (0 where the
 * trace collapses the firmware burst). `args` points at static data and may be
 * NULL when args_len is 0. */
struct xit_init_step {
    uint8_t seq;
    uint8_t cmd;
    uint8_t args_len;
    uint16_t delay_ms;
    const uint8_t *args;
};

struct xit_replay_policy {
    uint8_t exact_seq;     /* 1 = use captured seq bytes, no retries (default) */
    uint8_t stop_on_error; /* 1 = abort on the first error                     */
    uint8_t use_delays;    /* 1 = honour per-step delay_ms                     */
    /* BRIEF-CCP6 (additive): 1 = report the response payload of every completed
     * session-open step to the sink installed with
     * xit_replay_set_response_log(). Read by xit_replay_startup() only;
     * xit_replay_init() ignores it. Zero-initialise the struct before setting
     * fields: the diagnostic is opt-in and, with policy == NULL, defaults to 0
     * (off). No wire byte, status check or return value depends on it. */
    uint8_t log_responses;
    /* BRIEF-CCP6 E1 (additive): 1 = xit_replay_startup() walks
     * xit_startup_fulldelay_steps() - the capture's TRUE, uncapped delays - instead
     * of the 250 ms-capped startup table. Same 167 steps and the same (cmd, args)
     * bytes (both tables point at one arg array set), so the only thing that
     * changes is per-step pacing: the D1->D2 window sums 1,781 ms instead of
     * 1,099 ms. Read by xit_replay_startup() only; xit_replay_init() ignores it.
     * Zero-initialise the struct before setting fields: with policy == NULL it
     * defaults to 0 (today's capped table). */
    uint8_t startup_full_delays;
    /* BRIEF-CCP6 E1b (additive): 1 = replace the payload of the FIRST cmd 0x34
     * (card write-in) session-open step with the published Initial Setting
     * Conditions APDU plaintext, 90 30 00 00 00 (ARIB STD-B25 Part 1; see
     * CCP6-PHASE1.md section 1), and replay every other step unchanged.
     *
     * The captured block is [length][data...]: the first 0x34 step of the
     * startup table carries 05 06 d9 d6 ef 9a, i.e. length byte 0x05 + five
     * data bytes. Only the five data bytes are replaced; the length prefix, the
     * argument length, the running sequence byte, the step order, the delays and
     * every other step stay exactly as captured. The substitution is one-shot and
     * applies at the first 0x34 step in artifact order, never at the two later
     * ones. A table whose first 0x34 step is not that 6-byte block, or a table
     * with no 0x34 step at all, is a hard XIT_ERR_ARG when this byte is set: the
     * experiment must fail loudly rather than silently replay the baseline.
     *
     * Read by xit_replay_startup() only; xit_replay_init() ignores it.
     * Zero-initialise the struct before setting fields: with policy == NULL it
     * defaults to 0 (byte-identical to the pre-E1b replay). */
    uint8_t e1b_apdu;
    /* BRIEF-CCP6 E3a (additive): 1 = replace the NINE data bytes of the FIRST
     * 9-byte cmd 0x34 (card write-in) session-open step with a standards T=1
     * I-block carrying the published Initial Setting Conditions APDU, and replay
     * every other step unchanged.
     *
     * The captured block is [length][data...]: the first 9-byte write-in of the
     * startup table carries 09 be 72 81 fb 10 5b 03 5c b7, i.e. length byte 0x09
     * + nine data bytes. Only those nine data bytes are replaced, with the T=1
     * block
     *
     *   00 00 05 90 30 00 00 00 a5
     *   NAD PCB LEN INF(90 30 00 00 00) EDC
     *
     * where EDC is the LRC, the XOR of the eight preceding block bytes:
     * 0x00 ^ 0x00 ^ 0x05 ^ 0x90 ^ 0x30 ^ 0x00 ^ 0x00 ^ 0x00 = 0xa5. The 0x09
     * length prefix, the argument length, the running sequence byte, the step
     * order, the delays and every other step stay exactly as captured. The
     * substitution is one-shot and applies at the first 0x34 step whose block has
     * nine data bytes: never the 5-byte slot, never the later 9-byte write-in.
     *
     * Independent of e1b_apdu: each byte selects only its own one-shot
     * substitution, so both may be set in the same replay and they then touch
     * two different steps (e1b's first 0x34, e3's first 9-byte 0x34). A table
     * with no 9-byte 0x34 step, or whose first one is not in the
     * [0x09][nine bytes] shape, is a hard XIT_ERR_ARG when this byte is set: the
     * experiment must fail loudly rather than silently replay the baseline.
     *
     * Read by xit_replay_startup() only; xit_replay_init() ignores it.
     * Zero-initialise the struct before setting fields: with policy == NULL it
     * defaults to 0 (byte-identical to the pre-E3a replay). */
    uint8_t e3_apdu_t1;
    /* BRIEF-CCP6 E2X (additive): 1 = replace the SIXTEEN session data bytes of
     * the FIRST cmd 0x4900 card-data delivery ("D1") in the session-open replay
     * with the bs capture's D1 payload, and replay every other step unchanged.
     *
     * The captured delivery block is [length prefix][space][addr32][b0 10][16
     * data bytes]: 24 argument bytes = the 0x12 length prefix, the constant
     * 02 00 00, the 4-byte address (little-endian 0x00004900), the two payload
     * head bytes b0 10 and the 16 session-specific data bytes. The app capture's
     * D1 payload is b0 87 61 a3 5e 40 26 eb aa d4 85 6a 8b b1 cf a8; the bs
     * capture's is b8 94 24 a3 56 53 63 eb a2 c7 c0 6a 83 a2 8a a8
     * (CCP6-E2-DESK P1/P4). Only those 16 bytes change: the framing/header
     * 12 02 00 00 49 00 b0 10, the argument length, the command byte, the
     * running sequence byte, the step order, the delays, the SECOND delivery
     * (D2) and every other step stay exactly as captured. The substitution is
     * one-shot and applies at the first delivery in artifact order, never at the
     * second one.
     *
     * A table with no 24-argument-byte cmd 0x01 step whose block begins
     * 12 02 00 00 49 00 b0 10, or whose first such step is not in that shape, is
     * a hard XIT_ERR_ARG when this byte is set: the experiment must fail loudly
     * rather than silently replay the baseline.
     *
     * Independent of e1b_apdu and e3_apdu_t1: each byte selects only its own
     * one-shot substitution and they touch three different steps, so all three
     * may be set in the same replay.
     *
     * Read by xit_replay_startup() only; xit_replay_init() ignores it.
     * Zero-initialise the struct before setting fields: with policy == NULL it
     * defaults to 0 (byte-identical to the pre-E2X replay). */
    uint8_t e2x_d1_bs;
    /* BRIEF-CCP14 (additive): 1 = replace the session-open card conversation
     * (startup steps 108..156: doorbells, card reset, ATR round, the 5-byte
     * control round and the two 9-byte APDU rounds) with the live
     * counter-driven driver of PCAP-ANALYSIS-R5-CONV section 5,
     * xit_sessionconv_run_live(). Steps 0..107 and 157..166 replay verbatim,
     * so both b0 10 deliveries stay captured data. Mutually exclusive with
     * startup_full_delays / e1b_apdu / e3_apdu_t1 / e2x_d1_bs (those policies
     * act on the segment being replaced, or on the table it is read from):
     * xit_replay_startup() refuses the combination with XIT_ERR_ARG.
     * Read by xit_replay_startup() only; xit_replay_init() ignores it.
     * Zero-initialise the struct before setting fields: with policy == NULL
     * it defaults to 0 (byte-identical to the pre-CCP14 replay). */
    uint8_t live_conv;
};

/* Table accessors. `*count` is set when count is non-NULL. The returned pointers
 * are static and never freed. */
const struct xit_fw_block *xit_fw_blocks(size_t *count);
const struct xit_init_step *xit_init_steps(size_t *count);

/* Executes the captured 408-step init sequence. policy may be NULL, which means
 * exact replay, stop on error, no delays.
 *
 * With exact_seq the frames are sent verbatim via xit_device_exec_raw() (no
 * retries); otherwise they are rebuilt with the device's running sequence and
 * sent with the normal retry policy. Returns XIT_OK, the first error, or
 * XIT_ERR_ARG when the generated table is empty (tables absent from the build). */
int xit_replay_init(struct xit_device *dev, const struct xit_replay_policy *policy);

/* Executes only the 186 firmware block writes, framed at runtime with the device's
 * running sequence (for a device that is already initialised up to the upload).
 * Returns XIT_OK, the first error, or XIT_ERR_ARG when the table is empty. */
int xit_replay_firmware(struct xit_device *dev);

/* Accessor for the session-open (startup phase) table. `*count` is set when count
 * is non-NULL. The returned pointer is static and never freed. The step type
 * (`struct xit_startup_step`) is declared in the generated header xit_generated.h,
 * because it belongs to the generated table like struct xit_init_step does; it has
 * no sequence byte. */
const struct xit_startup_step *xit_startup_steps(size_t *count);

/* BRIEF-CCP6 E1: accessor for the full-delay (true-pacing) startup table. It holds
 * the same 167 steps in the same order with the same (cmd, args) bytes as
 * xit_startup_steps(); only delay_ms differs, at the three steps the CCP-4 artifact
 * capped at 250 ms (1 = 5009 ms, 157 = 551 ms, 160 = 631 ms). `*count` is set when
 * count is non-NULL. The returned pointer is static and never freed. Selected by
 * xit_replay_policy.startup_full_delays; nothing here is honoured unless
 * policy->use_delays is also 1. */
const struct xit_startup_step *xit_startup_fulldelay_steps(size_t *count);

/* [TRANSFORM-DEBUG11] The 16-byte delivery payload of the LAST captured
 * `b0 10` write at 0x4900 in the session-open table (generated step 163), or
 * NULL when the table has none. The tune path replays that table after the
 * live card session, and this stale delivery used to be the last 0x4900
 * content before the tune, so the device latched it as its PSI epoch. The
 * returned pointer is into the static generated table and must not be freed. */
const uint8_t *xit_replay_startup_last_delivery(void);

/* BRIEF-CCP6: the response sink used by xit_replay_startup() when the replay
 * policy sets log_responses.
 *
 * The core cannot format text (no stdio in the core), so it hands the host the
 * borrowed payload instead of a line: `payload` points at the response bytes
 * after the status byte and before the checksum, `payload_len` is their count
 * (0 when the response carried no payload, in which case `payload` is NULL),
 * `step_index` is the 0-based startup-table index and `cmd` that step's command
 * byte. The view is borrowed for the duration of the call only; copy it to keep
 * it. The sink is never called when the policy does not set log_responses. */
typedef void (*xit_replay_response_fn)(void *ctx, size_t step_index,
                                       uint8_t cmd, const uint8_t *payload,
                                       size_t payload_len);

/* Installs (or clears, with NULL) the process-wide session-open response sink.
 * Like the log hook it is meant to be set once before the replay runs: the core
 * takes no locks and calls it synchronously, in step order, from
 * xit_replay_startup(). Purely additive diagnostics: no wire byte, status check,
 * delay or return value depends on it. */
void xit_replay_set_response_log(xit_replay_response_fn fn, void *ctx);

/* BRIEF-CCP4: replays the 167 captured session-open events verbatim, once, in
 * artifact order, between the init replay and band select.
 *
 * Every step is rebuilt with the device's RUNNING sequence byte and executed with
 * the normal transport path (the same retry behaviour the running-sequence path of
 * xit_replay_init() has). The response status must be 0: a non-zero status or a
 * transport error aborts the whole replay at that step and is returned. Response
 * payloads are discarded, never inspected or compared: the card/SP1 read-outs
 * return live, session-specific data, and the two captured 0x4900 card-data
 * deliveries are knowingly stale. The exception is the BRIEF-CCP6 diagnostic
 * below, which copies the payload out to the host's sink without acting on it.
 *
 * policy may be NULL, which means no delays. When policy->use_delays is 1 each
 * step's delay_ms is honoured before the step is sent. policy->exact_seq and
 * policy->stop_on_error are ignored: this replay always runs on the device's
 * sequence and always stops at the first failure (the experiment must not skip or
 * reorder a step). policy->startup_full_delays (BRIEF-CCP6 E1) selects the table:
 * 0, the default, walks the 250 ms-capped captured table; 1 walks the full-delay
 * variant, whose per-step values are the capture's true gaps. Either way the delay
 * reaches the transport as written: neither this function nor the device layer
 * clamps it, so the 250 ms figure was a property of the CCP-4 artifact, not of the
 * replay path. policy->log_responses (BRIEF-CCP6) reports the payload of every
 * step that completed with status 0 to the sink installed by
 * xit_replay_set_response_log(); a step that fails reports nothing, because the
 * replay aborts there and the refusal frame belongs to the CCP-5 `last response`
 * diagnostic. policy->e1b_apdu (BRIEF-CCP6 E1b) substitutes the published APDU
 * plaintext 90 30 00 00 00 for the five data bytes of the first cmd 0x34 step and
 * changes nothing else (see the field's comment): no reordering, no re-framing,
 * no delay change, and the generated table is only read, never written.
 * policy->e3_apdu_t1 (BRIEF-CCP6 E3a) substitutes a standards T=1 I-block
 * (00 00 05 90 30 00 00 00 a5) for the nine data bytes of the first 9-byte cmd
 * 0x34 step and changes nothing else: one shot, at that step only, independent of
 * e1b_apdu (see the field's comment). The generated table is read, never written.
 * policy->e2x_d1_bs (BRIEF-CCP6 E2X) substitutes the bs capture's D1 payload for
 * the sixteen data bytes of the first cmd 0x4900 card-data delivery and changes
 * nothing else: one shot, at that delivery only, no re-framing, no delay change,
 * the second delivery untouched, and independent of e1b_apdu/e3_apdu_t1 (see the
 * field's comment). The generated table is read, never written.
 * Returns XIT_OK, the first error, or XIT_ERR_ARG when the table is empty, dev is
 * NULL, e1b_apdu is set and the first 0x34 step is not the expected 6-byte block,
 * e3_apdu_t1 is set and the first 9-byte 0x34 step is not the expected
 * [0x09][nine bytes] block, or e2x_d1_bs is set and the first 0x4900 delivery is
 * not the expected 24-byte block. */
int xit_replay_startup(struct xit_device *dev,
                       const struct xit_replay_policy *policy);

#ifdef __cplusplus
}
#endif

#endif /* XIT_REPLAY_H */
