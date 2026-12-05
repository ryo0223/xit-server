/* xit_tune_tsid.c - [CCP-25] the curated satellite TSID table and its exact
 * lookup.
 *
 * DESIGN-CCP25 section 3.3 (option b) and Appendix B. The key is the 24-bit
 * wire field `(freq_hz/1000 - 10678000) / 4`, not RF and not a formula: the
 * audits disprove every affine/bit-slice relation in the field (E9 sections
 * 3.2-3.3; XVAL "not a function of frequency"). The table is a hand-curated
 * record table, deliberately NOT under src/core/generated/ and never
 * regenerated from a capture: adding a channel is one row plus its evidence.
 *
 * The value is the 16-bit TSID emitted as `e9 <hi> <lo> 00`. The flag byte is
 * always zero; no captured request uses flag 1 (E9 section 6.3, XVAL). */
#include "xit/xit_tune_tsid.h"

#include "xit/xit_config.h"

const struct xit_sat_tsid_entry xit_sat_tsid_table[XIT_SAT_TSID_COUNT] = {
    {262370u, 0x4011u} /* XVAL #2/#3 */,
    {271960u, 0x4030u} /* SATTSID P2 BS-3 */,
    {281550u, 0x4450u} /* SATTSID P2 BS-5 */,
    {300730u, 0x4090u} /* SATTSID P2 BS-9 */,
    {319910u, 0x40D0u} /* SATTSID P2 BS-13 */,
    {329500u, 0x40F1u} /* E9 section 2; XVAL #0/#1/#6-#9 */,
    {348680u, 0x4730u} /* SATTSID P2 BS-19 */,
    {358270u, 0x4750u} /* SATTSID P2 BS-21 */,
    {367860u, 0x4770u} /* SATTSID P2 BS-23 */,
    {403250u, 0x6020u} /* E9 section 2 */,
    {413250u, 0x7040u} /* E9 section 2 */,
    {423250u, 0x7060u} /* SATTSID P2 CS-6 */,
    {433250u, 0x6080u} /* SATTSID P2 CS-8 */,
    {443250u, 0x60A0u} /* SATTSID P2 CS-10 */,
    {453250u, 0x70C0u} /* SATTSID P2 CS-12 */,
    {463250u, 0x70E0u} /* SATTSID P2 CS-14 */,
    {473250u, 0x7100u} /* SATTSID P2 CS-16 */,
    {483250u, 0x7120u} /* SATTSID P2 CS-18 */,
    {493250u, 0x7140u} /* SATTSID P2 CS-20 */,
    {503250u, 0x7160u} /* SATTSID P2 CS-22 */,
    {513250u, 0x7180u} /* XVAL #4/#5 */
};

int xit_sat_tsid_lookup(uint32_t field, uint16_t *tsid)
{
    size_t i;

    if (tsid == NULL) {
        return XIT_ERR_ARG;
    }
    /* Sorted and five rows wide: stop as soon as the table passes the key, so
     * an unknown field is XIT_ERR_RANGE without a full scan. */
    for (i = 0u; i < (size_t)XIT_SAT_TSID_COUNT; i++) {
        if (xit_sat_tsid_table[i].field == field) {
            *tsid = xit_sat_tsid_table[i].tsid;
            return XIT_OK;
        }
        if (xit_sat_tsid_table[i].field > field) {
            break;
        }
    }
    return XIT_ERR_RANGE;
}
