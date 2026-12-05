/* xit_tune_retune.h - [CCP-20] the warm same-band retune composition and the
 * tune history that selects it.
 *
 * BRIEF-CCP20: the vendor does not re-run the cold tune composition on a
 * same-band retune. AUDIT-CCP19-A1 section 3 records the shortened terrestrial
 * path in 142 of the 144 terrestrial inter-tune gaps (sample gap #1, records
 * 3129-3303; identical in all of them): a six-op status bracket, the demod stop
 * 0x03c8 <- c3 01, a ten-step reduced register tail, the tune preamble without
 * its 81 FE step, the tune burst and the unchanged postamble. There is no card
 * conversation, no band select, no full pre-tune block, no run-up and no
 * 81 FE. The cold path (CCP-15's session-open plus the CCP-3/7/8 tune) stays
 * exactly as delivered for the first tune of a device session; this layer only
 * replaces the composition of a later same-band terrestrial tune.
 *
 * The decision is not in the core: "a tune has already completed since init" is
 * a session/job property, so the caller owns the history. The FFI job layer
 * keeps one struct xit_tune_history per context, clears it on xit_init and on a
 * device (re)open, and passes it to xit_tune_params_conv_delays_history()
 * instead of calling xit_tune_params_conv_delays() directly. The server crate
 * needs no change: the decision lives below the frozen 12-symbol ABI.
 *
 * Scope fence (BRIEF-CCP20): cross-band retunes stay on the cold composition.
 * [CCP-25] The satellite arm is now in scope: a same-band satellite retune whose
 * target wire field has a record-proven TSID (xit_tune_tsid.h) takes the
 * vendor's 35-frame fast composition. A target the static table does not know
 * keeps the cold composition byte for byte (with the legacy e9 40 f1 00 and a
 * fallback note), and cross-band retunes remain cold (DESIGN-CCP25 sections 2.2
 * and 4.3).
 */
#ifndef XIT_TUNE_RETUNE_H
#define XIT_TUNE_RETUNE_H

#include <stdint.h>

#include "xit/xit_device.h"
#include "xit/xit_pretune_delay.h" /* enum xit_pretune_delays, xit_tune.h */
#include "xit/xit_tune.h"

#ifdef __cplusplus
extern "C" {
#endif

/* [CCP-20] The tune history the caller carries across tunes in one device
 * session. Zero-initialised is the cold state: no tune has completed yet.
 *
 * completed counts tunes that returned XIT_OK since the context was opened (or
 * since xit_init last ran). last_band/last_band_valid record the band of the
 * most recent completed tune. [CCP-25 D11] A failed tune does not increment
 * completed and clears last_band_valid for both bands, so the next tune is cold;
 * last_band keeps its last successful value but is ignored while invalid. This
 * is not wire data and is never persisted.
 *
 * [CCP-24] terr_conv_done records that a terrestrial tune has already run the
 * live card conversation in this device session: it is set when a terrestrial
 * tune completes (XIT_OK) via the COLD path with conv ==
 * XIT_TUNE_CONV_LIVE_TERR, and is cleared with the rest of the history (on
 * xit_init and on a device (re)open). The conversation completes at most once
 * per session (F3b/CCP-19 A2), so once this is set a terrestrial tune must run
 * XIT_TUNE_CONV_OFF instead of attempting it again. The warm-retune branch
 * never sets it (it runs no conversation at all), so a warm call must not be
 * read as having done so. */
struct xit_tune_history {
    uint32_t completed;      /* completed tunes since init/open               */
    uint8_t last_band;       /* XIT_BAND_* of the last completed tune         */
    uint8_t last_band_valid; /* 0 until the first completed tune              */
    uint8_t terr_conv_done;  /* 1 once a cold terrestrial LIVE tune completed */
};

/* [CCP-20] The vendor's warm same-band terrestrial retune (AUDIT-CCP19-A1
 * section 3), emitted unconditionally - no card conversation, no band select,
 * no full pre-tune block, no run-up and no 81 FE:
 *
 *   1. status bracket (6 ops): 03c8 <- 00 00 ; f424 <- 01 ; 03c8 <- a9 ;
 *      f424 <- 00 ; read 03c8 ; 03c8 <- 00 00 (the four middle ops are the
 *      run-up's ops 1-4; the two 00 00 writes are vendor framing);
 *   2. demod stop (1 op): 03c8 <- c3 01 (vendor-only: REPORT-CCP19-REA
 *      section 3.3, FUN_140091de8(...,0) on a same-system retune; our cold path
 *      never writes c3 = 1);
 *   3. reduced tail (10 ops): xit_terr_pretune_table[167..176], selected by
 *      index so those bytes stay single-sourced in the generated table;
 *   4. shortened preamble: xit_terr_pre_table[1..] (the cold 81 FE bus/repeater
 *      step is pre[0]);
 *   5. the tune burst carrying the requested frequency;
 *   6. the unchanged terrestrial postamble, whose last step is the c3 00 start.
 *
 * `delays` is the same policy enum as the cold path: XIT_PRETUNE_DELAYS_ON
 * waits the band's generated profile before the reduced tail's table-global
 * steps - of indices 167..176 only 170 carries a generated wait (1 ms) - and
 * OFF makes no delay call at all. No new delay is invented here.
 *
 * The caller decides that the tune is warm; this function does not consult any
 * history. Returns XIT_OK, XIT_ERR_ARG (NULL dev, a value outside the delays
 * enum, a missing table, or a table/policy length disagreement) or
 * XIT_ERR_RANGE for a frequency the band cannot encode (before any frame). */
int xit_tune_terrestrial_retune(struct xit_device *dev, uint64_t freq_hz,
                                enum xit_pretune_delays delays);

/* [FIX2C] The shared post-lock warm retune: the composition the vendor sends
 * after the first 0x03 and before the re-acquisition (RETUNE-ANALYSIS 5.6/5.7).
 * ISDB-T selects the CCP-20 terrestrial warm body with pretune pacing OFF.
 * ISDB-S returns XIT_ERR_UNSUPPORTED: the capture does not exercise a satellite
 * post-lock retune, so the caller must not get an invented sequence; use
 * xit_tune_satellite_retune() explicitly with a known TSID if needed.
 * Returns XIT_OK, XIT_ERR_ARG (NULL dev or an unknown band), XIT_ERR_UNSUPPORTED
 * (ISDB-S) or whatever the selected body returns. */
int xit_tune_retune_after_lock(struct xit_device *dev, enum xit_band band,
                               uint64_t freq_hz);

/* [CCP-25] The vendor's warm same-band satellite retune (DESIGN-CCP25 sections
 * 1.7 and 3.3), emitted unconditionally after the selector has validated the
 * field, looked up `tsid` and checked the satellite conversation:
 *
 *   prefix (9): xit_sat_pretune_table[80..83] with row 81 emitted exactly once
 *     as e9 <tsid_hi> <tsid_lo> 00, then run-up rows 1..3 (a9 ; f424 <- 00 ;
 *     read 03c8), then 03c8 <- 00 00 and 03c8 <- c3 01 (demod stop);
 *   script (17): all rows of xit_sat_table[0..16], row 13 carrying the field;
 *   postamble (9): all rows of xit_sat_post_table[0..8], ending c3 00.
 *
 * No band select, no 81 FE, no full pretune block, no run-up row 0 (row 83 is
 * already the f424 <- 01), no card conversation and no application TS-status
 * traffic. The 4-op table head is the only pretune range used; its generated
 * delay entries are all zero, so XIT_PRETUNE_DELAYS_ON adds no wait and no delay
 * is invented.
 *
 * `delays` follows the cold policy: ON uses the satellite profile (validated
 * against the table length; the 80..83 entries are zero), OFF makes no delay
 * call. Every argument and table-length check runs before the first frame.
 * Returns XIT_OK, XIT_ERR_ARG (NULL dev, a value outside the delays enum, a
 * missing/short table, or a profile length disagreement) or XIT_ERR_RANGE for a
 * frequency the band cannot encode. The caller owns the history and the TSID
 * lookup; this function consults neither. */
int xit_tune_satellite_retune(struct xit_device *dev, uint64_t freq_hz,
                              uint16_t tsid, enum xit_pretune_delays delays);

/* [CCP-20] The tune composition the FFI job layer runs: the warm same-band
 * retune rule on top of xit_tune_params_conv_delays().
 *
 * The call is a warm retune when all of the following hold:
 *   - history is non-NULL and history->completed > 0 (one tune has completed
 *     since the FFI context was opened or last initialised);
 *   - history->last_band_valid != 0 and history->last_band == band;
 *   - band == XIT_BAND_ISDBT (the CCP-20 51-frame terrestrial fast path); or
 *     band == XIT_BAND_ISDBS and the target frequency's 24-bit field is in
 *     xit_sat_tsid_table (the CCP-25 35-frame satellite fast path).
 * Otherwise the call is exactly xit_tune_params_conv_delays(), byte for byte,
 * including its band matching and its failure points. A satellite target whose
 * TSID is unknown, a cross-band call and the first tune of a session are cold.
 *
 * On a warm retune `conv` is band-checked and then ignored: the vendor's fast
 * path carries no card conversation. Terrestrial accepts XIT_TUNE_CONV_OFF,
 * XIT_TUNE_CONV_TERR and XIT_TUNE_CONV_LIVE_TERR and refuses a satellite
 * conversation; satellite accepts XIT_TUNE_CONV_OFF, XIT_TUNE_CONV_BS and
 * XIT_TUNE_CONV_LIVE_BS and refuses a terrestrial conversation. `delays` is
 * honoured exactly as on the cold path (the band's reduced range; see the two
 * retune functions above).
 *
 * [CCP-25 D11] A failed tune does not increment completed and clears
 * last_band_valid for both bands, so the next tune composes cold; terr_conv_done
 * is not cleared. On XIT_OK only, completed is incremented and the band is
 * recorded. A NULL history is XIT_ERR_ARG rather than an implicit cold tune: a
 * caller that forgot its history must fail loudly, not silently re-run the cold
 * composition on a warm retune. dev and params are required as in the base
 * entry point.
 *
 * [CCP-24] On the cold path only, a completed terrestrial tune with
 * conv == XIT_TUNE_CONV_LIVE_TERR sets history->terr_conv_done (see the struct
 * comment); the warm branch never sets it even when it was handed LIVE_TERR.
 * The caller uses that bit to pick XIT_TUNE_CONV_OFF for later terrestrial
 * tunes in the same session, because the live conversation completes at most
 * once per session (F3b/CCP-19 A2). */
int xit_tune_params_conv_delays_history(struct xit_device *dev,
                                        enum xit_band band,
                                        const struct xit_tune_params *params,
                                        enum xit_tune_conv conv,
                                        enum xit_pretune_delays delays,
                                        struct xit_tune_history *history);

#ifdef __cplusplus
}
#endif

#endif /* XIT_TUNE_RETUNE_H */
