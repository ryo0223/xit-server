/* GENERATED FILE - do not edit.
 * generator : tools/ccp8_extract.py 1.0.0
 * table     : xit_pretune_delay_tables (BRIEF-CCP8)
 * source    : pcaps/xit_square_start_app_watch_5minutes.pcapng (isdbt, 184 steps)
 * source    : pcaps/bs-capture.pcapng (isdbs, 157 steps)
 * rule      : delay[i] is waited BEFORE pre-tune step i. It is
 *             round(gap_ms) when the gap from step i-1's OUT to
 *             step i's OUT is > 1.0 ms and no substantive
 *             (non-zero-length) command-channel OUT frame lies
 *             between them; otherwise 0. delay[0] = 0.
 * date      : 2026-11-05
 *
 * The values are capture data, not policy: only
 * xit_tune_params_conv_delays(..., XIT_PRETUNE_DELAYS_ON) reads
 * them. With XIT_PRETUNE_DELAYS_OFF the tune path makes no delay
 * call at all. Prose lives in
 * src/core/include/xit/xit_pretune_delay.h.
 */
#include "xit/xit_pretune_delay.h"
#include "xit_generated.h"

/* --- terrestrial (184 steps, 10 waits, 67 ms) --- */

static const uint16_t xit_pretune_delay_terrestrial[XIT_TERR_PRETUNE_STEP_COUNT] = {
    0u, 0u, 21u, 21u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 5u, 2u, 2u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    1u, 0u, 11u, 0u, 0u, 0u, 0u, 2u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 1u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u,
};

/* --- satellite (157 steps, 8 waits, 64 ms) --- */

static const uint16_t xit_pretune_delay_satellite[XIT_SAT_PRETUNE_STEP_COUNT] = {
    0u, 0u, 20u, 21u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 5u, 2u, 2u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    1u, 0u, 11u, 0u, 0u, 0u, 0u, 2u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u,
};

const uint16_t *xit_pretune_delay_table(enum xit_band band, size_t *count)
{
    switch (band) {
    case XIT_BAND_ISDBT:
        if (count != NULL) {
            *count = sizeof(xit_pretune_delay_terrestrial) /
                     sizeof(xit_pretune_delay_terrestrial[0]);
        }
        return xit_pretune_delay_terrestrial;
    case XIT_BAND_ISDBS:
        if (count != NULL) {
            *count = sizeof(xit_pretune_delay_satellite) /
                     sizeof(xit_pretune_delay_satellite[0]);
        }
        return xit_pretune_delay_satellite;
    default:
        if (count != NULL) {
            *count = 0u;
        }
        return NULL;
    }
}
