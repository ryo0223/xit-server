/* xit_scan.h - [FIX4] the terrestrial channel scan composition (channels
 * 13..52), shared by the runner and the C ABI layer; [FIX5] the same shape for
 * the Japanese BS/CS110 transponder plans.
 *
 * FIX3 put the scan in src/runner/scan.c because its acquisition loop needs a
 * wall-clock bound and the portable core has no clock. FIX4 needs the same
 * composition behind the FFI, so the per-channel part moved here and takes its
 * clock as a caller-supplied function: the runner passes posix_time, the FFI
 * passes its monotonic millisecond helper. The channel plan, the tune
 * composition, the acquisition bounds and the error mapping therefore have one
 * definition, not two.
 *
 * [FIX5] One composition serves three scan targets: terrestrial (channels
 * 13..52), BS (the 12 BS transponders) and CS110 (the 12 CS transponders).
 * BS and CS share the ISDB-S tuning path; they differ only in their plan
 * tables and are reported as separate target sets. The per-target plan is
 * exposed as an index -> entry mapping so the runner and the server never
 * duplicate a frequency table.
 *
 * Frequency convention (the project's existing terrestrial one): the core
 * converts Hz to the wire field with khz = freq_hz / 1000, so the scan keeps
 * every centre an exact multiple of 1000 Hz. The Japanese ISDB-T UHF plan is
 * 6 MHz per physical channel with channel 13 at 473.142 MHz:
 *
 *     f(ch) = 473142 + (ch - 13) * 6000 kHz
 *
 * which puts the bench's two receivable channels on ch24 = 539.142 MHz and
 * ch22 = 527.142 MHz, and ch27 = 557.142 MHz (the value VERIFY-CCP15 uses for
 * UHF 27). See FIX3B-REPORT.md for the full 40-row table.
 *
 * [FIX5] The satellite plans are the standard Japanese BS/CS110 allocation:
 *
 *   BS:  BS-01..BS-23, odd channels, 38.36 MHz apart, BS-01 = 11.72748 GHz
 *        (the repo's own BS-01 example, and exactly the 38.36 MHz BS-IF grid
 *        the analysis document §9.4 establishes from two captures).
 *   CS:  CS-2..CS-24, even channels, 40 MHz apart, CS-2 = 12.291 GHz
 *        (the capture's 12.291 GHz / 12.331 GHz / 12.731 GHz tune targets all
 *        land on this grid; 12.731 GHz is the CS-257 service's transponder).
 *
 * The satellite wire field is the core's one conversion:
 * field = (freq_hz / 1000 - 10678000) / 4.
 *
 * [FIX3B] The scan's tune replays the captured pre-tune pacing
 * (XIT_PRETUNE_DELAYS_ON). That is not an experiment knob: CCP8-RESULTS proves
 * on hardware that without the 21 ms waits before pre-tune steps 2 and 3 the
 * demod refuses the first 0x2b (pre-tune step 4, 0x03cc <- 00 00) with status
 * 0x15, and that with the pacing the whole 184-step block is accepted.
 *
 * One entry is the unit of work. A whole scan is one call per plan entry: the
 * runner loops over them; the FFI exposes begin + one entry per call so the
 * server's actor can interleave the scan with its job queue and bound every
 * device call.
 */
#ifndef XIT_SCAN_H
#define XIT_SCAN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct xit_device;

/* The scanned terrestrial physical channels: 13..52 inclusive, 40 channels. */
#define XIT_SCAN_TERR_FIRST_CHANNEL 13u
#define XIT_SCAN_TERR_LAST_CHANNEL 52u
#define XIT_SCAN_TERR_CHANNEL_COUNT 40u

/* The channel plan, in kHz (see the formula above). */
#define XIT_SCAN_TERR_BASE_KHZ 473142u
#define XIT_SCAN_TERR_STEP_KHZ 6000u

/* [FIX5] The three scan targets. BS and CS are separate target sets that share
 * the ISDB-S tuning path. */
#define XIT_SCAN_TARGET_TERRESTRIAL 0u
#define XIT_SCAN_TARGET_BS 1u
#define XIT_SCAN_TARGET_CS 2u
#define XIT_SCAN_TARGET_COUNT 3u

/* [FIX5] The satellite plans. BS: 12 transponders, 38.36 MHz from 11.72748 GHz.
 * CS110: 12 transponders, 40 MHz from 12.291 GHz. Both counts and the grids
 * are pinned by tests/test_scan.c; BS-01's entry is the brief's cross-check. */
#define XIT_SCAN_BS_COUNT 12u
#define XIT_SCAN_CS_COUNT 12u
#define XIT_SCAN_BS_BASE_KHZ 11727480u
#define XIT_SCAN_BS_STEP_KHZ 38360u
#define XIT_SCAN_CS_BASE_KHZ 12291000u
#define XIT_SCAN_CS_STEP_KHZ 40000u

/* The per-channel acquisition bound. The core's xit_lock_acquire() expresses
 * its window as a poll count because the core has no clock; a caller that has
 * one (the runner's posix_time, the FFI's monotonic helper) additionally
 * enforces the same window as a wall-clock deadline, so a slow device cannot
 * stretch one channel past its window. The poll cap below is the same
 * expression the core uses and keeps a backend whose delay hook does not sleep
 * (the fake) from spinning for a wall-clock second.
 *
 * [FIX5] Terrestrial keeps FIX3B's 1.2 s (the bench's lock arrives well inside
 * it). The satellite plan uses the normal satellite acquisition's 3 s window:
 * the BS/CS tune is longer and the standard post-tune acquisition is 3 s. */
#define XIT_SCAN_ACQUIRE_WINDOW_MS 1200u
#define XIT_SCAN_ACQUIRE_INTERVAL_MS 10u
#define XIT_SCAN_SAT_ACQUIRE_WINDOW_MS 3000u

/* Per-channel lock state. ERROR is the third value: the channel was attempted
 * but one of its device commands failed, so its lock and AGC are unknown. A
 * per-channel error never aborts a scan. */
#define XIT_SCAN_LOCK_NO_SIGNAL 0
#define XIT_SCAN_LOCK_LOCKED 1
#define XIT_SCAN_LOCK_ERROR 2

/* Which per-channel step failed; meaningful only when lock == ERROR. */
enum xit_scan_error_step {
    XIT_SCAN_STEP_NONE = 0,
    XIT_SCAN_STEP_TUNE = 1,
    XIT_SCAN_STEP_ACQUIRE = 2,
    XIT_SCAN_STEP_STATUS_BLOCK = 3
};

/* Maps one physical channel to its centre frequency in Hz. Returns XIT_OK,
 * XIT_ERR_ARG for a NULL out, or XIT_ERR_RANGE outside 13..52. */
int xit_scan_terrestrial_freq_hz(unsigned channel, uint64_t *freq_hz);

/* [FIX5] One plan entry: what a scan tunes. `target` is XIT_SCAN_TARGET_*;
 * `channel` is the terrestrial physical channel (13..52) or the satellite
 * transponder number (BS odd 1..23, CS even 2..24); `wire_field` is the
 * satellite 24-bit field and 0 for terrestrial; `label` is a static string
 * ("ch13", "BS-01", "CS-2"). */
struct xit_scan_plan_entry {
    uint8_t target;
    uint16_t channel;
    uint64_t freq_hz;
    uint32_t wire_field;
    const char *label;
};

/* The number of entries in `target`'s plan: 40 / 12 / 12. Returns 0 for an
 * unknown target. */
unsigned xit_scan_target_count(unsigned target);

/* Maps (target, index) to its plan entry. Returns XIT_OK, XIT_ERR_ARG for a
 * NULL out or an unknown target, or XIT_ERR_RANGE for an index past the plan. */
int xit_scan_target_entry(unsigned target, unsigned index,
                          struct xit_scan_plan_entry *out);

/* One entry's result. `locked` is XIT_SCAN_LOCK_LOCKED when the acquisition
 * poll observed 0x03, XIT_SCAN_LOCK_NO_SIGNAL for every other terminal state
 * (0x00/0x02/0x10/unknown), and XIT_SCAN_LOCK_ERROR when a per-channel device
 * command failed. `agc` is the raw page[2] byte from the one status block and
 * is meaningful only when `have_agc` is 1: the status block is read only after
 * a lock, so a no-signal channel records agc as null. `acquire_ms` is
 * meaningful only when locked and is serialised as null otherwise.
 * `error_status`/`error_step` describe the first failing command on an ERROR
 * row (both zero otherwise); `error_device_status` carries the wire status byte
 * when the failure was a device refusal (XIT_ERR_STATUS). */
struct xit_scan_result {
    unsigned channel;
    uint64_t freq_hz;
    uint8_t locked;
    uint8_t have_agc;
    uint8_t agc;
    uint8_t have_acquire_ms;
    uint32_t acquire_ms;
    uint8_t error_step; /* enum xit_scan_error_step */
    int error_status;   /* XIT_* code of the failing command */
    uint8_t error_device_status; /* device status byte when error_status is
                                  * XIT_ERR_STATUS, else 0 */
    /* [FIX5] Which plan produced the row and, for satellite, its wire field. */
    uint8_t target;      /* XIT_SCAN_TARGET_* */
    uint32_t wire_field; /* satellite: (RF_kHz - 10678000) / 4, else 0 */
    /* [FIX8] The raw 3-byte 0x03c8 acquisition page for an ISDB-S entry (the
     * last poll's value, locked or not). have_lock_page is 0 for terrestrial
     * rows and for an entry whose acquisition never completed a poll. For a
     * locked satellite row, `agc` is byte 2 of this page: the vendor's signal
     * level, which is the same quantity the 0x03c0 AGC page reports and needs
     * no extra measurement block on the satellite path. */
    uint8_t lock_page[3];
    uint8_t have_lock_page;
};

/* "locked" / "no_signal" / "error". Never NULL. */
const char *xit_scan_lock_name(int locked);

/* "none" / "tune" / "acquire" / "status_block". Never NULL. */
const char *xit_scan_error_step_name(int step);

/* "terrestrial" / "bs" / "cs". Never NULL; an unknown value is
 * "terrestrial". */
const char *xit_scan_target_name(unsigned target);

/* The clock the acquisition deadline reads: monotonic milliseconds. A NULL
 * function selects the poll-count bound only (the runner and the FFI both pass
 * one, so the wall-clock bound is always active in production). */
typedef uint32_t (*xit_scan_clock_fn)(void *clock_ctx);

/* One entry's composition. A NULL config selects every default:
 * window_ms 0 (the target's default: 1200 terrestrial, 3000 satellite),
 * interval_ms 10, settle_ms 0, skip_preamble 1, pretune_delays 1.
 * `settle_ms` is stored with xit_tune_set_postamble_delay_ms() before the
 * tune, so it applies to every entry the caller runs (0 keeps the pre-FIX1
 * zero-gap timing). */
struct xit_scan_channel_config {
    uint32_t window_ms;   /* per-entry wall-clock window; 0 = target default  */
    uint32_t interval_ms; /* gap between polls; 0 = 10                      */
    uint32_t settle_ms;   /* tune postamble settle                          */
    uint8_t skip_preamble;/* 1 after a completed session-open replay         */
    uint8_t pretune_delays;/* 1 = replay the captured pre-tune pacing       */
};

/* [FIX5] Prepares the already-open session for a satellite target: selects
 * the ISDB-S band once (the session-open replay already performed the
 * terrestrial band select at its captured position). A terrestrial target is a
 * no-op: its band select is part of the session-open replay. Returns XIT_OK,
 * XIT_ERR_ARG for a NULL device or an unknown target, or the band select's
 * status. No tune and no stream are issued. */
int xit_scan_target_begin(struct xit_device *dev, unsigned target);

/* Runs ONE plan entry on an already opened device. The caller has performed
 * init and, for the post-session composition, the session-open replay once;
 * this function only tunes and reads. It does not re-open, re-init, warm-
 * retune or start a stream.
 *
 * A per-entry device error (tune, acquisition or status block) is recorded on
 * the row and XIT_OK is returned: the entry was attempted, and the scan is
 * expected to continue with the next one (the FIX3B rule). A negative return
 * is a caller error only: XIT_ERR_ARG for a NULL dev/out or an unknown target,
 * or XIT_ERR_RANGE for an index past the plan. On a negative return `out` is
 * zeroed and must not be recorded as a row.
 *
 * `now_ms` may be NULL, in which case the acquisition is bounded by the poll
 * count only and a locked entry reports acquire_ms 0. */
int xit_scan_entry_run(struct xit_device *dev, unsigned target, unsigned index,
                       const struct xit_scan_channel_config *cfg,
                       xit_scan_clock_fn now_ms, void *clock_ctx,
                       struct xit_scan_result *out);

/* [FIX4] The terrestrial convenience wrapper: channel 13..52, index
 * channel - 13. Kept because the FIX4 tests and callers use it; it is exactly
 * xit_scan_entry_run(XIT_SCAN_TARGET_TERRESTRIAL, channel - 13, ...). */
int xit_scan_channel_run(struct xit_device *dev, unsigned channel,
                         const struct xit_scan_channel_config *cfg,
                         xit_scan_clock_fn now_ms, void *clock_ctx,
                         struct xit_scan_result *out);

#ifdef __cplusplus
}
#endif

#endif /* XIT_SCAN_H */
