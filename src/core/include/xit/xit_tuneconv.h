/* xit_tuneconv.h - BRIEF-CCP7: the card conversation the vendor application
 * performs INSIDE the tune span, between pre-tune steps 79 and 80.
 *
 * CCP6-DESKDIFF-RESULTS.md found that every captured tune contains a full card
 * conversation between the pre-tune block and the tune write that this runner
 * never performed: the poll block (d8e9=01, d8e8=00, read d8e6), the card
 * channel writes 0x4953=00 / 0x4965=01, a 9-byte card write-in, 0x4956 counter
 * reads, the `b1 00 03` header + a 3-byte read-out, the `b1 00 3e` header + the
 * 48- and 14-byte read-outs, a second write-in, the second `b1 00 03` + 3-byte
 * read-out, the `b1 00 14` header + the 20-byte read-out, and the remaining
 * poll blocks. The same structure appears in the satellite capture.
 *
 * This layer replays that segment VERBATIM from two generated tables, at the
 * generated insert index, behind a band-matched flag - the same additive shape
 * as BRIEF-CCP6 E1b/E3a/E2X, which each added a policy byte and left every
 * other path alone:
 *
 *   BRIEF-CCP7 flags                core selection
 *   --tune-conv      (isdbt)         XIT_TUNE_CONV_TERR -> xit_tuneconv_terr_table
 *   --tune-conv-bs   (isdbs)         XIT_TUNE_CONV_BS   -> xit_tuneconv_bs_table
 *   neither                          XIT_TUNE_CONV_OFF  -> today's replay, byte for byte
 *
 * Hard rules this header exists to keep (BRIEF-CCP7 "Hard rules"):
 *   - struct xit_tune_params is NOT touched and neither is any existing tune
 *     entry point: the flag travels in its own enum, through ONE new function,
 *     xit_tune_params_conv(). Callers that do not use it get bit-identical
 *     behaviour.
 *   - no FFI change (xit_ffi.h stays frozen at 12 symbols; nothing here is
 *     exported through it).
 *   - the tables are generated data (tools/ccp7_extract.py) and are only ever
 *     read, never written back; the insert index is generated data too.
 */
#ifndef XIT_TUNECONV_H
#define XIT_TUNECONV_H

#include <stddef.h>
#include <stdint.h>

#include "xit/xit_device.h"
#include "xit/xit_replay.h" /* xit_replay_response_fn, the shared sink type */
#include "xit/xit_tune.h"   /* enum xit_band, struct xit_tune_params         */

#ifdef __cplusplus
extern "C" {
#endif

/* Which captured conversation a run may insert. OFF is the default everywhere
 * and is the pre-CCP-7 behaviour; the two band values are the flags. */
enum xit_tune_conv {
    XIT_TUNE_CONV_OFF = 0, /* no conversation: today's tune path             */
    XIT_TUNE_CONV_TERR = 1, /* --tune-conv:    the app capture's conversation  */
    XIT_TUNE_CONV_BS = 2,  /* --tune-conv-bs: the bs capture's conversation   */
    XIT_TUNE_CONV_LIVE_TERR = 3, /* --tune-live:    live counter-driven (CCP-13) */
    XIT_TUNE_CONV_LIVE_BS = 4    /* --tune-live-bs: live counter-driven (CCP-13) */
};

/* One captured conversation frame. `cmd` and `args` are the captured frame
 * bytes 2 and 4..len-3; `args` points at static data and is never NULL. Like
 * struct xit_startup_step it carries NO sequence byte: the capture's sequence
 * belongs to another session, so the conversation is reframed with the device's
 * RUNNING sequence, exactly as the session-open replay does. */
struct xit_tuneconv_step {
    uint8_t cmd;
    uint8_t args_len;
    const uint8_t *args;
};

/* Accessor for the generated table of `conv`. `*count` is set when count is
 * non-NULL; the pointer is static and never freed. Returns NULL for
 * XIT_TUNE_CONV_OFF (and for any value outside the enum). */
const struct xit_tuneconv_step *xit_tuneconv_steps(enum xit_tune_conv conv,
                                                   size_t *count);

/* The generated insert point of `conv`: the 0-based index of the LAST pre-tune
 * step that precedes the conversation, i.e. the replay runs steps [0 .. index],
 * then the conversation, then [index + 1 .. end]. 79 for both captured bands.
 * This value comes out of the generated table header; no hand-written code in
 * this project carries it. Returns (size_t)-1 for XIT_TUNE_CONV_OFF. */
size_t xit_tuneconv_insert_index(enum xit_tune_conv conv);

/* Runs the conversation of `conv`, once. For the CCP-7 values this is the
 * verbatim table replay described below, in table order. For the CCP-13
 * LIVE values it is the procedural counter-driven driver of
 * PCAP-ANALYSIS-R5-CONV.md (poll the 0x4956 fill counter, stage each read
 * at the offered size), which has no table: xit_tuneconv_steps() returns
 * NULL for the LIVE values.
 *
 * The per-step semantics are the session-open replay's, because the experiment
 * must measure the conversation and not a re-implementation of it: every frame
 * is built first (a malformed row fails before anything reaches the wire),
 * sent on the device's RUNNING sequence through the normal transport path with
 * its normal retry behaviour, and must come back with status 0. The first
 * non-zero status or transport error aborts the whole conversation at that
 * frame and is returned; no frame is skipped, retried or reordered. Response
 * payloads are discarded, never inspected or compared - they are live,
 * session-specific card data (the CCP-6 probe established that the device
 * answers our stale replay deterministically, which is the bet this experiment
 * repeats at tune time).
 *
 * The one diagnostic is opt-in: with a sink installed through
 * xit_tuneconv_set_response_log() every completed frame reports its response
 * payload, in table order, for the hardware run's metric (a). Nothing is
 * reported when no sink is installed, and no wire byte depends on it.
 *
 * Returns XIT_OK, the first error, or XIT_ERR_ARG for a NULL dev, an empty
 * table or XIT_TUNE_CONV_OFF. */
int xit_tuneconv_run(struct xit_device *dev, enum xit_tune_conv conv);

/* Installs (or clears, with NULL) the process-wide conversation response sink.
 * Same contract as xit_replay_set_response_log(): set it once, before the run;
 * the core takes no locks and calls it synchronously, in table order, from
 * xit_tuneconv_run(). `step_index` is the 0-based conversation-table index and
 * `payload`/`payload_len` the borrowed response bytes after the status byte and
 * before the checksum. Purely additive diagnostics. For the CCP-13 LIVE
 * values there is no table: `step_index` is the live driver's running frame
 * index, in wire order, and counter polls appear as their own frames. */
void xit_tuneconv_set_response_log(xit_replay_response_fn fn, void *ctx);

/* [CCP-14] The session-open live conversation (PCAP-ANALYSIS-R5-CONV
 * section 5): the procedural counterpart of startup steps 108..156,
 * called by xit_replay_startup() when the policy's live_conv byte is
 * set. Performs the two prologue doorbell blocks, the card reset
 * (cmd 0x35) and channel setup writes, the counter-gated ATR round
 * (13 bytes), the 5-byte control round (no header gate), and the two
 * 9-byte APDU rounds (fixed 3-byte headers, counter-gated 62/20-byte
 * messages in <=48-byte chunks) - the same live rules as the tune
 * conversation, with the session's own CARD_WRITE payloads. Frames
 * are reported through the REPLAY response sink passed in (fn/ctx,
 * either both NULL for no reporting), numbered from `base_index`
 * (108 in the walk) so the lines align with the startup step indices
 * around the segment. Returns XIT_OK or the first error; no frame is
 * retried or reordered except the counter polls, whose repetition is
 * the protocol. */
int xit_sessionconv_run_live(struct xit_device *dev,
                             xit_replay_response_fn fn, void *ctx,
                             size_t base_index);

/* The CCP-7 tune entry point (BRIEF-CCP7 S2/S3).
 *
 * XIT_TUNE_CONV_OFF is exactly the pre-CCP-7 dispatch: the band's
 * xit_tune_terrestrial_params() / xit_tune_satellite_params() call, with the
 * same preamble rule, the same frames and the same failure points.
 *
 * Otherwise the band's conversation is inserted between pre-tune step
 * insert_index() and the step after it, i.e. the pre-tune replay of that band
 * is split: [0 .. index] -> conversation -> [index + 1 .. end] -> run-up ->
 * preamble -> tune write. Everything else (preamble, run-up, tune write,
 * postamble, the failure semantics of each) is the pre-CCP-7 path.
 *
 * The flag is BAND-MATCHED: XIT_TUNE_CONV_TERR with XIT_BAND_ISDBS (and
 * XIT_TUNE_CONV_BS with XIT_BAND_ISDBT) is XIT_ERR_ARG, refused before a single
 * frame is emitted - the conversations are band-specific captures and
 * replaying one on the other band would not be the captured flow. The runner
 * turns the same mismatch into a usage error at parse time.
 *
 * params is required and is not modified. Returns XIT_OK or a negative
 * xit_status. */
int xit_tune_params_conv(struct xit_device *dev, enum xit_band band,
                         const struct xit_tune_params *params,
                         enum xit_tune_conv conv);

#ifdef __cplusplus
}
#endif

#endif /* XIT_TUNECONV_H */
