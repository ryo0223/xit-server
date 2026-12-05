/* xit_scan.c - [FIX4] the terrestrial channel scan composition (channels
 * 13..52), shared by the runner and the C ABI layer; [FIX5] the same shape for
 * the BS and CS110 transponder plans.
 *
 * For each plan entry:
 *
 *   1. the shared core cold tune for the target's band, with the captured
 *      pre-tune pacing (XIT_PRETUNE_DELAYS_ON) and the caller's postamble
 *      settle (the runner's and the FFI's 55 ms). No band-select preamble is
 *      emitted when skip_preamble is set: the session-open replay (terrestrial)
 *      or xit_scan_target_begin() (satellite) already did it. [FIX3B] The
 *      pacing is part of the fix: without it the demod refuses pre-tune step 4
 *      (0x03cc <- 00 00) with status 0x15, which is exactly the bench's scan
 *      abort.
 *   2. the vendor's five-frame acquisition poll every interval_ms, stopping on
 *      the band's lock signature, with BOTH the caller's wall-clock window and
 *      the core's poll-count expression as a hard cap. The poll unit is the
 *      standard one (xit_lock_poll_once, one byte) for terrestrial and the
 *      vendor's 3-byte satellite page (xit_lock_poll_sat_page) for ISDB-S;
 *      only the loop's clock is supplied by the caller, because the portable
 *      core has no time source. The window is the target's: 1.2 s terrestrial
 *      (FIX3B), 3 s satellite (the normal satellite acquisition).
 *   3. [FIX3B] exactly ONE xit_lock_status_block() for the AGC byte (page[2]),
 *      and only when step 2 locked. On an unlocked demod the block's page
 *      select is refused with status 0x15 (FIX2B / INVESTIGATE-LOCK-R2), so a
 *      no-signal entry must not send it. A no-signal entry records agc = null.
 *      [FIX8] The satellite path does not send the terrestrial measurement
 *      block at all: its AGC is byte 2 of the acquisition page, already read by
 *      step 2, so a locked satellite row cannot be turned into an error row by
 *      a 0x03c0 page select the satellite demod need not accept.
 *
 * [FIX3B] A per-entry device error (tune, acquisition or status block) is
 * recorded on that row with lock state "error" and the failing step/status,
 * and the caller continues with the next entry. Only caller errors return
 * early; device open/init/session failures happen outside this module.
 *
 * No warm retune and no stream start are issued here. Service discovery (the
 * stream capture and PSI parse) is the caller's separate step, because it
 * needs the stream transport, which this portable module does not own.
 */
#include "xit/xit_scan.h"

#include <string.h>

#include "xit/xit_config.h"
#include "xit/xit_device.h"
#include "xit/xit_pretune_delay.h"
#include "xit/xit_tune.h"

/* The two satellite plans. The labels are the standard transponder names; the
 * frequencies are generated from the grids in the header. The tables exist so
 * the label and the transponder number have one definition. */
static const uint16_t bs_channels[XIT_SCAN_BS_COUNT] = {
    1u,  3u,  5u,  7u,  9u,  11u,
    13u, 15u, 17u, 19u, 21u, 23u
};
static const char *const bs_labels[XIT_SCAN_BS_COUNT] = {
    "BS-01", "BS-03", "BS-05", "BS-07", "BS-09", "BS-11",
    "BS-13", "BS-15", "BS-17", "BS-19", "BS-21", "BS-23"
};
static const uint16_t cs_channels[XIT_SCAN_CS_COUNT] = {
    2u,  4u,  6u,  8u,  10u, 12u,
    14u, 16u, 18u, 20u, 22u, 24u
};
static const char *const cs_labels[XIT_SCAN_CS_COUNT] = {
    "CS-2", "CS-4", "CS-6", "CS-8", "CS-10", "CS-12",
    "CS-14", "CS-16", "CS-18", "CS-20", "CS-22", "CS-24"
};
static const char *const terr_labels[XIT_SCAN_TERR_CHANNEL_COUNT] = {
    "ch13", "ch14", "ch15", "ch16", "ch17", "ch18", "ch19", "ch20",
    "ch21", "ch22", "ch23", "ch24", "ch25", "ch26", "ch27", "ch28",
    "ch29", "ch30", "ch31", "ch32", "ch33", "ch34", "ch35", "ch36",
    "ch37", "ch38", "ch39", "ch40", "ch41", "ch42", "ch43", "ch44",
    "ch45", "ch46", "ch47", "ch48", "ch49", "ch50", "ch51", "ch52"
};

/* The acquisition loop. The cap is the core's own window expression
 * (window/interval + 1); the caller's clock bounds a slow device, and the cap
 * bounds a backend whose delay hook records without sleeping (the fake). */
static int scan_acquire(struct xit_device *dev, int satellite,
                        uint32_t window_ms, uint32_t interval_ms,
                        xit_scan_clock_fn now_ms, void *clock_ctx,
                        struct xit_lock_status *out)
{
    uint32_t max_polls;
    uint32_t count = 0u;
    uint32_t t0 = 0u;
    enum xit_lock_state state = XIT_LOCKSTATE_UNKNOWN;
    int rc;

    max_polls = window_ms / interval_ms + 1u;
    if (max_polls == 0u) {
        max_polls = 1u;
    }
    (void)memset(out, 0, sizeof(*out));
    if (now_ms != NULL) {
        t0 = now_ms(clock_ctx);
    }

    for (;;) {
        count++;
        if (satellite != 0) {
            /* [FIX8] The vendor's 3-byte satellite unit, re-armed every poll. */
            rc = xit_lock_poll_sat_page(dev, out->sat_page, &state);
        } else {
            rc = xit_lock_poll_once(dev, &state);
        }
        if (rc != XIT_OK) {
            return rc;
        }
        out->lock_state = state;
        if (satellite != 0) {
            out->have_sat_page = 1u;
            out->lock_byte = out->sat_page[0];
        }
        if (state == XIT_LOCKSTATE_LOCKED) {
            break;
        }
        if (count >= max_polls) {
            break;
        }
        if (now_ms != NULL &&
            (uint32_t)(now_ms(clock_ctx) - t0) >= window_ms) {
            break;
        }
        (void)xit_device_delay(dev, interval_ms);
    }
    return XIT_OK;
}

/* [FIX3B] Turn one failed per-entry step into an ERROR row. The row is zeroed
 * first so a status-block failure after a successful acquisition cannot leave
 * a stale AGC or acquire_ms behind: the row's lock state is "error" and its
 * lock/AGC/acquire facts are unknown. */
static void scan_row_error(struct xit_scan_result *row,
                           const struct xit_device *dev,
                           const struct xit_scan_plan_entry *entry, int step,
                           int rc)
{
    (void)memset(row, 0, sizeof(*row));
    row->channel = entry->channel;
    row->freq_hz = entry->freq_hz;
    row->target = entry->target;
    row->wire_field = entry->wire_field;
    row->locked = XIT_SCAN_LOCK_ERROR;
    row->error_step = (uint8_t)step;
    row->error_status = rc;
    if (rc == XIT_ERR_STATUS && dev != NULL) {
        row->error_device_status = dev->last_status;
    }
}

int xit_scan_terrestrial_freq_hz(unsigned channel, uint64_t *freq_hz)
{
    uint64_t khz;

    if (freq_hz == NULL) {
        return XIT_ERR_ARG;
    }
    if (channel < XIT_SCAN_TERR_FIRST_CHANNEL ||
        channel > XIT_SCAN_TERR_LAST_CHANNEL) {
        return XIT_ERR_RANGE;
    }
    khz = (uint64_t)XIT_SCAN_TERR_BASE_KHZ +
          (uint64_t)(channel - XIT_SCAN_TERR_FIRST_CHANNEL) *
              (uint64_t)XIT_SCAN_TERR_STEP_KHZ;
    *freq_hz = khz * 1000ull;
    return XIT_OK;
}

unsigned xit_scan_target_count(unsigned target)
{
    switch (target) {
    case XIT_SCAN_TARGET_TERRESTRIAL:
        return XIT_SCAN_TERR_CHANNEL_COUNT;
    case XIT_SCAN_TARGET_BS:
        return XIT_SCAN_BS_COUNT;
    case XIT_SCAN_TARGET_CS:
        return XIT_SCAN_CS_COUNT;
    default:
        return 0u;
    }
}

int xit_scan_target_entry(unsigned target, unsigned index,
                          struct xit_scan_plan_entry *out)
{
    uint64_t khz;

    if (out == NULL) {
        return XIT_ERR_ARG;
    }
    (void)memset(out, 0, sizeof(*out));
    if (index >= xit_scan_target_count(target)) {
        return (target >= XIT_SCAN_TARGET_COUNT) ? XIT_ERR_ARG
                                                 : XIT_ERR_RANGE;
    }
    out->target = (uint8_t)target;
    switch (target) {
    case XIT_SCAN_TARGET_TERRESTRIAL:
        out->channel = (uint16_t)(XIT_SCAN_TERR_FIRST_CHANNEL + index);
        out->label = terr_labels[index];
        return xit_scan_terrestrial_freq_hz(out->channel, &out->freq_hz);
    case XIT_SCAN_TARGET_BS:
        khz = (uint64_t)XIT_SCAN_BS_BASE_KHZ +
              (uint64_t)index * (uint64_t)XIT_SCAN_BS_STEP_KHZ;
        out->channel = bs_channels[index];
        out->label = bs_labels[index];
        break;
    case XIT_SCAN_TARGET_CS:
        khz = (uint64_t)XIT_SCAN_CS_BASE_KHZ +
              (uint64_t)index * (uint64_t)XIT_SCAN_CS_STEP_KHZ;
        out->channel = cs_channels[index];
        out->label = cs_labels[index];
        break;
    default:
        return XIT_ERR_ARG;
    }
    out->freq_hz = khz * 1000ull;
    {
        uint32_t field = 0u;

        if (xit_tune_field_satellite(out->freq_hz, &field) == XIT_OK) {
            out->wire_field = field;
        }
    }
    return XIT_OK;
}

const char *xit_scan_target_name(unsigned target)
{
    switch (target) {
    case XIT_SCAN_TARGET_BS:
        return "bs";
    case XIT_SCAN_TARGET_CS:
        return "cs";
    case XIT_SCAN_TARGET_TERRESTRIAL:
    default:
        return "terrestrial";
    }
}

const char *xit_scan_lock_name(int locked)
{
    switch (locked) {
    case XIT_SCAN_LOCK_LOCKED:
        return "locked";
    case XIT_SCAN_LOCK_ERROR:
        return "error";
    case XIT_SCAN_LOCK_NO_SIGNAL:
    default:
        return "no_signal";
    }
}

const char *xit_scan_error_step_name(int step)
{
    switch (step) {
    case XIT_SCAN_STEP_TUNE:
        return "tune";
    case XIT_SCAN_STEP_ACQUIRE:
        return "acquire";
    case XIT_SCAN_STEP_STATUS_BLOCK:
        return "status_block";
    case XIT_SCAN_STEP_NONE:
    default:
        return "none";
    }
}

int xit_scan_target_begin(struct xit_device *dev, unsigned target)
{
    if (dev == NULL) {
        return XIT_ERR_ARG;
    }
    switch (target) {
    case XIT_SCAN_TARGET_TERRESTRIAL:
        /* The session-open replay performed the terrestrial band select at its
         * captured position (CCP-4 startup steps 115-121). Re-emitting it here
         * would duplicate frames the capture does not have. */
        return XIT_OK;
    case XIT_SCAN_TARGET_BS:
    case XIT_SCAN_TARGET_CS:
        /* One ISDB-S band select for the satellite session; the satellite
         * tune body then runs with skip_preamble set. */
        return xit_band_select(dev, XIT_BAND_ISDBS);
    default:
        return XIT_ERR_ARG;
    }
}

int xit_scan_entry_run(struct xit_device *dev, unsigned target, unsigned index,
                       const struct xit_scan_channel_config *cfg,
                       xit_scan_clock_fn now_ms, void *clock_ctx,
                       struct xit_scan_result *out)
{
    struct xit_scan_plan_entry entry;
    uint32_t window_ms;
    uint32_t interval_ms = XIT_SCAN_ACQUIRE_INTERVAL_MS;
    uint32_t settle_ms = 0u;
    int skip_preamble = 1;
    int pretune_delays = 1;
    enum xit_band band;
    struct xit_tune_params params;
    struct xit_lock_status acq;
    struct xit_lock_status status;
    uint32_t t0 = 0u;
    uint32_t t1 = 0u;
    int rc;

    if (dev == NULL || out == NULL) {
        return XIT_ERR_ARG;
    }
    (void)memset(out, 0, sizeof(*out));
    rc = xit_scan_target_entry(target, index, &entry);
    if (rc != XIT_OK) {
        return rc;
    }
    band = (target == XIT_SCAN_TARGET_TERRESTRIAL) ? XIT_BAND_ISDBT
                                                   : XIT_BAND_ISDBS;
    window_ms = (target == XIT_SCAN_TARGET_TERRESTRIAL)
                    ? XIT_SCAN_ACQUIRE_WINDOW_MS
                    : XIT_SCAN_SAT_ACQUIRE_WINDOW_MS;
    if (cfg != NULL) {
        if (cfg->window_ms != 0u) {
            window_ms = cfg->window_ms;
        }
        if (cfg->interval_ms != 0u) {
            interval_ms = cfg->interval_ms;
        }
        settle_ms = cfg->settle_ms;
        skip_preamble = (cfg->skip_preamble != 0u) ? 1 : 0;
        pretune_delays = (cfg->pretune_delays != 0u) ? 1 : 0;
    }

    /* Store the settle once per entry: the core applies it inside both band
     * bodies, so a caller that runs a whole plan gets the same gap on every
     * entry. Zero stores zero and makes the body skip the delay call. */
    (void)xit_tune_set_postamble_delay_ms(dev, settle_ms);

    params.freq_hz = entry.freq_hz;
    params.skip_preamble = (uint8_t)((skip_preamble != 0) ? 1u : 0u);
    /* [FIX3B] The captured pacing every working post-session hardware tune
     * uses; see the header comment. OFF is the byte-for-byte pre-FIX1 body. */
    rc = xit_tune_params_conv_delays(
        dev, band, &params, XIT_TUNE_CONV_OFF,
        (pretune_delays != 0) ? XIT_PRETUNE_DELAYS_ON : XIT_PRETUNE_DELAYS_OFF);
    if (rc != XIT_OK) {
        scan_row_error(out, dev, &entry, XIT_SCAN_STEP_TUNE, rc);
        return XIT_OK;
    }

    if (now_ms != NULL) {
        t0 = now_ms(clock_ctx);
    }
    rc = scan_acquire(dev, (band == XIT_BAND_ISDBS) ? 1 : 0, window_ms,
                      interval_ms, now_ms, clock_ctx, &acq);
    if (now_ms != NULL) {
        t1 = now_ms(clock_ctx);
    }
    if (rc != XIT_OK) {
        scan_row_error(out, dev, &entry, XIT_SCAN_STEP_ACQUIRE, rc);
        return XIT_OK;
    }

    out->channel = entry.channel;
    out->freq_hz = entry.freq_hz;
    out->target = entry.target;
    out->wire_field = entry.wire_field;
    if (acq.have_sat_page != 0u) {
        (void)memcpy(out->lock_page, acq.sat_page, sizeof(out->lock_page));
        out->have_lock_page = 1u;
    }
    out->locked = (uint8_t)((acq.lock_state == XIT_LOCKSTATE_LOCKED)
                                ? XIT_SCAN_LOCK_LOCKED
                                : XIT_SCAN_LOCK_NO_SIGNAL);
    if (out->locked == XIT_SCAN_LOCK_LOCKED) {
        out->have_acquire_ms = 1u;
        out->acquire_ms = (uint32_t)(t1 - t0);

        if (band == XIT_BAND_ISDBS) {
            /* [FIX8] The satellite AGC is the acquisition page's signal level
             * (byte 2), already read. No terrestrial measurement block. */
            out->agc = out->lock_page[2];
            out->have_agc = 1u;
        } else {
            /* [FIX3B] The status block is the measurement composition, and its
             * page select is refused with 0x15 on an unlocked demod. It is sent
             * only after a lock, so a no-signal entry never reaches it and
             * records agc = null. Its own leading lock poll is not the
             * acquisition verdict; the acquisition's terminal state is. */
            rc = xit_lock_status_block(dev, &status);
            if (rc != XIT_OK) {
                scan_row_error(out, dev, &entry, XIT_SCAN_STEP_STATUS_BLOCK,
                               rc);
                return XIT_OK;
            }
            out->agc = status.status_page[XIT_STATUS_PAGE_AGC_INDEX];
            out->have_agc = 1u;
        }
    }
    return XIT_OK;
}

int xit_scan_channel_run(struct xit_device *dev, unsigned channel,
                         const struct xit_scan_channel_config *cfg,
                         xit_scan_clock_fn now_ms, void *clock_ctx,
                         struct xit_scan_result *out)
{
    if (dev == NULL || out == NULL) {
        return XIT_ERR_ARG;
    }
    if (channel < XIT_SCAN_TERR_FIRST_CHANNEL ||
        channel > XIT_SCAN_TERR_LAST_CHANNEL) {
        (void)memset(out, 0, sizeof(*out));
        return XIT_ERR_RANGE;
    }
    return xit_scan_entry_run(dev, XIT_SCAN_TARGET_TERRESTRIAL,
                              channel - XIT_SCAN_TERR_FIRST_CHANNEL, cfg,
                              now_ms, clock_ctx, out);
}
