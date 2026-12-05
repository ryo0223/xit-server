/* scan.h - [FIX3] the terrestrial channel scan (channels 13..52): the runner's
 * loop, its JSON serialiser and its human-readable table.
 *
 * [FIX4] The channel plan, the result struct, the error mapping and the
 * per-entry composition (tune, acquisition, status block) moved to the core
 * (xit/xit_scan.h) so the C ABI layer can run the same scan behind the FFI.
 * [FIX5] The same core composition now serves the BS and CS110 transponder
 * plans; this header adds the runner-level row (the core result plus the
 * service list the capture found) and the per-target document writer.
 *
 * The scan is a runner composition, not a new core command sequence: for every
 * entry it calls the same core entry points the normal tune path calls and
 * records their results. No warm retune is issued. Service discovery is a
 * separate, caller-supplied capture step: this module owns the plan walk, not
 * the stream transport.
 */
#ifndef XIT_RUNNER_SCAN_H
#define XIT_RUNNER_SCAN_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "xit/xit_device.h"
#include "xit/xit_psi.h"
#include "xit/xit_scan.h"
#include "xit/xit_stream.h"

#include "stream_ring.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One entry's runner row: the core's lock/AGC facts plus what the service
 * capture found on that frequency. A locked entry with no parseable tables has
 * service_count 0, which is not an error. */
struct xit_scan_row {
    struct xit_scan_result result;
    unsigned plan_index;   /* index in the target's plan */
    char label[16];        /* "ch13" / "BS-01" / "CS-2"  */
    uint8_t have_tsid;
    uint16_t tsid;
    size_t service_count;
    struct xit_psi_service services[XIT_PSI_MAX_SERVICES];
};

/* Configuration for one runner scan. A NULL config selects every default below
 * and in xit_scan_channel_config. `progress`, when non-NULL, receives one line
 * per completed entry. */
struct xit_scan_config {
    uint32_t window_ms;   /* per-entry wall-clock window; 0 = target default */
    uint32_t interval_ms; /* gap between polls; 0 = 10                      */
    uint32_t settle_ms;   /* tune postamble settle; 0 = 0 (caller sets 55)  */
    uint8_t skip_preamble;/* 1 after a completed session-open replay         */
    uint8_t pretune_delays;/* 1 = replay the captured pre-tune pacing       */
    FILE *progress;
};

/* The service capture: called for each locked entry. It starts the stream on
 * the just-tuned frequency, parses up to cap_ms, stops the stream and fills
 * `out`. Returning non-OK is non-fatal: the row keeps an empty service list. */
typedef int (*xit_scan_capture_fn)(void *ctx, unsigned target,
                                   const struct xit_scan_plan_entry *entry,
                                   struct xit_psi_result *out,
                                   uint32_t *elapsed_ms);

/* Runs one target's plan on an already opened device. The caller has performed
 * init, the session-open replay once, and xit_scan_target_begin() for the
 * target; this function only tunes and reads. It does not re-open, re-init,
 * warm-retune or start a stream itself.
 *
 * [FIX3B] A per-entry device error (tune, acquisition or status block) is
 * recorded on that row and the scan continues with the next entry. Only a
 * caller error (NULL arguments, a too-small rows array) or the defensive
 * plan failure returns early; device open/init/session failures are outside
 * this function and abort the runner before the scan starts. The scan makes
 * no re-init/session retry after a per-entry error: a device that is wedged
 * for the rest of the run then produces one ERROR row per remaining entry,
 * and the scan still completes and returns XIT_OK.
 *
 * rows must have room for xit_scan_target_count(target) entries; a smaller cap
 * returns XIT_ERR_SPACE before the first frame. *count receives the completed
 * rows. *failed_entry (when non-NULL) receives the first entry whose
 * per-entry sequence reported an error, for diagnostics; the scan continues
 * and still returns XIT_OK. */
int xit_scan_run_target(struct xit_device *dev, unsigned target,
                        const struct xit_scan_config *cfg,
                        xit_scan_capture_fn capture, void *capture_ctx,
                        struct xit_scan_row *rows, size_t cap, size_t *count,
                        unsigned *failed_entry);

/* [FIX4] The terrestrial 40-channel loop, kept for the FIX4 callers and tests:
 * exactly xit_scan_run_target(XIT_SCAN_TARGET_TERRESTRIAL, ...) without a
 * capture step, writing the core result rows. */
int xit_scan_run(struct xit_device *dev, const struct xit_scan_config *cfg,
                 struct xit_scan_result *rows, size_t cap, size_t *count,
                 unsigned *failed_channel);

/* The capture loop over an already-started stream: drains `ring` into a PSI
 * parser, pumps the backend through `pump`, and stops early once PAT + PMT +
 * SDT are collected and the SDT has named at least one service ([FIX10]) or
 * `cap_ms` has elapsed. `pump` may be NULL for a stream
 * that is being driven elsewhere. Returns XIT_OK, XIT_ERR_ARG for a NULL ring
 * or out. `elapsed_ms` (optional) receives the wall clock the capture actually
 * took. */
typedef int (*xit_scan_pump_fn)(void *ctx, uint32_t slice_ms);
int xit_scan_capture_ring(struct xit_stream_ring *ring,
                          xit_scan_pump_fn pump, void *pump_ctx,
                          uint32_t cap_ms, struct xit_psi_result *out,
                          uint32_t *elapsed_ms);

/* The machine-readable form of the FIX4 core rows: a top-level JSON array, one
 * object per channel, exactly {channel, freq_hz, lock, agc, acquire_ms}. `agc`
 * is null unless the status block ran (locked channel); `acquire_ms` is null
 * unless the channel locked. An ERROR row additionally carries
 * {"error":{"step":..., "status":..., "device_status":..., "name":...}}.
 * Returns XIT_OK or XIT_ERR_IO when the stream reports an error. */
int xit_scan_write_json(FILE *out, const struct xit_scan_result *rows,
                        size_t count);

/* [FIX5] Writes one target section (no enclosing braces): the FIX5 row schema
 * with plan/band/label, the optional satellite wire_field and TSID, and the
 * services[] list. Used inside the runner's per-target document. Returns
 * XIT_OK or XIT_ERR_IO. */
int xit_scan_write_target_json(FILE *out, unsigned target,
                               const struct xit_scan_row *rows, size_t count);

/* The human-readable form printed on stdout by the runner. */
void xit_scan_print_table(FILE *out, const struct xit_scan_result *rows,
                          size_t count);
void xit_scan_print_summary(FILE *out, const struct xit_scan_result *rows,
                            size_t count);

/* [FIX5] The FIX5 table: one line per entry with its services after the note.
 * The first columns are the FIX4 table's, so a log reader keeps the same
 * shape. */
void xit_scan_print_rows_table(FILE *out, unsigned target,
                               const struct xit_scan_row *rows, size_t count);
void xit_scan_print_rows_summary(FILE *out, unsigned target,
                                 const struct xit_scan_row *rows, size_t count);

#ifdef __cplusplus
}
#endif

#endif /* XIT_RUNNER_SCAN_H */
