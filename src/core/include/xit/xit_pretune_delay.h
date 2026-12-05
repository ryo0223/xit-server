/* xit_pretune_delay.h - BRIEF-CCP8: the captured pacing of the pre-tune block.
 *
 * CCP7-TUNEHEAD-RESULTS.md measured the pre-tune head of both tune captures:
 * the vendor application waits ~21 ms after pre-tune step 1 and ~21 ms after
 * step 2, plus smaller waits deeper in the block, while our pre-tune path had
 * no delay mechanism at all.  The first post-session-open 0x2b (pre-tune
 * step 4) is refused on hardware; the working init twin of the same block is
 * bracketed by ~500 ms waits around its d8b7 toggle.  BRIEF-CCP8 replays the
 * captures' own pre-tune pacing to test whether that timing is the gate.
 *
 * The data is generated (tools/ccp8_extract.py) and lives in
 * src/core/generated/xit_pretune_delay_tables.c: two uint16_t profiles,
 * delay[i] = the wait BEFORE pre-tune step i, 184 terrestrial / 157 satellite.
 * The rule is the captures' timestamps; step 80 is zero in both bands because
 * the CCP-7 conversation sits between steps 79 and 80 and is not a wait.
 *
 * This layer keeps the BRIEF-CCP8 hard rules structural, exactly as CCP-7 did:
 *
 *   flag                      core selection
 *   (none)                    XIT_PRETUNE_DELAYS_OFF -> today's tune path,
 *                             no delay call at all, byte- and timing-identical
 *   --pretune-delays          XIT_PRETUNE_DELAYS_ON  -> the band's table is
 *                             waited inside tune_pretune_range(), before each
 *                             step, on the table-global index so the CCP-7
 *                             split ranges compose with it
 *
 *   - struct xit_tune_params is NOT touched and no existing tune entry point
 *     changes behaviour: the policy is its own enum, carried by ONE new
 *     function, xit_tune_params_conv_delays().  Its OFF case calls the
 *     existing xit_tune_params_conv() itself, so the no-flag path is the old
 *     path by construction.
 *   - no FFI change (src/ffi/xit_ffi.h stays frozen at 12 symbols; nothing
 *     here is exported through it).
 *   - the generated tables are only ever read, never written back.
 */
#ifndef XIT_PRETUNE_DELAY_H
#define XIT_PRETUNE_DELAY_H

#include <stddef.h>
#include <stdint.h>

#include "xit/xit_device.h"
#include "xit/xit_tune.h"     /* enum xit_band, struct xit_tune_params */
#include "xit/xit_tuneconv.h" /* enum xit_tune_conv                     */

#ifdef __cplusplus
extern "C" {
#endif

/* Which captured pre-tune pacing a run may replay.  OFF is the default
 * everywhere and is the pre-CCP-8 behaviour; ON is the runner's
 * --pretune-delays flag, meaningful only after a --session-open replay. */
enum xit_pretune_delays {
    XIT_PRETUNE_DELAYS_OFF = 0, /* no delay call at all                    */
    XIT_PRETUNE_DELAYS_ON = 1   /* the band's generated delay profile      */
};

/* The generated delay profile of `band`: `*count` receives its step count when
 * count is non-NULL.  The returned pointer is static and never freed; NULL is
 * returned for a band outside the enum (and *count is then 0). */
const uint16_t *xit_pretune_delay_table(enum xit_band band, size_t *count);

/* The CCP-8 tune entry point (BRIEF-CCP8 S2/S3).
 *
 * XIT_PRETUNE_DELAYS_OFF is exactly xit_tune_params_conv(): the same dispatch,
 * the same frames, the same failure points, and no delay call anywhere.
 *
 * XIT_PRETUNE_DELAYS_ON is xit_tune_params_conv() plus the band's generated
 * per-step waits: inside the pre-tune block, before step i is sent, delay[i]
 * (a uint16_t count of milliseconds) is waited via xit_device_delay().  The
 * band selects the table automatically - terrestrial for XIT_BAND_ISDBT,
 * satellite for XIT_BAND_ISDBS - so there is no per-band flag and no mismatch
 * to report.  The conversation segment itself gets no delays, the run-up,
 * preamble, band select and tune write are untouched, and a step whose
 * generated delay is 0 performs no delay call at all.  All band-matched
 * combinations with `conv` are legal; the conversation's own band matching is
 * xit_tune_params_conv()'s and is unchanged.
 *
 * params is required and is not modified.  Returns XIT_OK or a negative
 * xit_status (XIT_ERR_ARG for a NULL dev/params, a value outside either enum,
 * a band-mismatched conversation, or a generated table missing from the
 * build). */
int xit_tune_params_conv_delays(struct xit_device *dev, enum xit_band band,
                                const struct xit_tune_params *params,
                                enum xit_tune_conv conv,
                                enum xit_pretune_delays delays);

#ifdef __cplusplus
}
#endif

#endif /* XIT_PRETUNE_DELAY_H */
