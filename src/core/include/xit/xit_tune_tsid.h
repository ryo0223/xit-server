/* xit_tune_tsid.h - [CCP-25] the satellite TSID table keyed by the 24-bit wire
 * field.
 *
 * BRIEF-CCP25 / DESIGN-CCP25 section 3.3 (option b): the satellite tune
 * composition carries one TSID word, `e9 <hi> <lo> 00`, in
 * xit_sat_pretune_table row 81. The generated row's placeholder is `40 f1`,
 * correct only for field 329500. The audits (AUDIT-SAT-E9.md,
 * AUDIT-SAT-E9-XVAL.md) disprove every affine/bit-slice relation between the
 * field and the word, so the five record-proven values are a hand-curated
 * table, not a formula and not a generated table.
 *
 * This layer sits below the frozen FFI ABI: no header under src/ffi/, no Rust
 * source and no XIT_FFI_VERSION change is needed for it (DESIGN-CCP25 3.3).
 */
#ifndef XIT_TUNE_TSID_H
#define XIT_TUNE_TSID_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One record-proven pair. `field` is the 24-bit satellite wire field produced by
 * xit_tune_field_satellite(): (freq_hz / 1000 - 10678000) / 4, integer
 * truncation. `tsid` is the 16-bit transport_stream_id emitted as
 * `e9 <hi> <lo> 00` (the flag byte is always zero). */
struct xit_sat_tsid_entry {
    uint32_t field;
    uint16_t tsid;
};

#define XIT_SAT_TSID_COUNT 21u

/* The five rows, sorted by field with no duplicates (T-TABLE-1). Exposed for
 * the table invariant test; the tune path only uses the lookup below.
 *
 * Provenance (DESIGN-CCP25 Appendix B; each row's record evidence):
 *   262370 -> 0x4011  AUDIT-SAT-E9-XVAL.md table #2/#3 (2/2)
 *   329500 -> 0x40F1  AUDIT-SAT-E9.md section 2; XVAL #0/#1/#6-#9
 *                     (6/6 across three visits)
 *   403250 -> 0x6020  AUDIT-SAT-E9.md section 2 (3/3)
 *   413250 -> 0x7040  AUDIT-SAT-E9.md section 2 (3/3)
 *   513250 -> 0x7180  AUDIT-SAT-E9-XVAL.md table #4/#5 (2/2)
 */
extern const struct xit_sat_tsid_entry
    xit_sat_tsid_table[XIT_SAT_TSID_COUNT];

/* Exact-match lookup by wire field. Returns XIT_OK and stores the TSID in *tsid
 * when the field is one of the five rows; XIT_ERR_RANGE when it is not
 * (DESIGN-CCP25 3.8: never synthesise a value from the field, RF, a previous
 * tune or a neighbouring row). XIT_ERR_ARG when tsid is NULL. */
int xit_sat_tsid_lookup(uint32_t field, uint16_t *tsid);

/* [CCP-25 D7] The unknown-field cold-path note. The core has no warning level;
 * the note goes through XIT_LOG_ERROR with this tag in `b` and the 24-bit field
 * in `a` (DESIGN-CCP25 4.3). The FFI installs no log hook by ABI rule, so the
 * server cannot show the reason; the runner/dry-run transcript can. */
#define XIT_TSID_LOG_TAG 0x54534944 /* ASCII "TSID" */

#ifdef __cplusplus
}
#endif

#endif /* XIT_TUNE_TSID_H */
