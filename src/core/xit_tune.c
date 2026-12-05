/* xit_tune.c - band select, the pre-tune demod block, tune procedures, frequency
 * fields and lock status.
 *
 * All wire bytes come from the generated tables (analysis 8.2 / 9.2 and the
 * BRIEF-CCP3 artifacts/ccp3-pretune-*.txt). The only computed bytes are the
 * three frequency bytes, at exactly one place per band, and - since CCP-25 - the
 * two TSID bytes of the satellite pretune's e9 row, at the single patch point in
 * tune_pretune_range(). The TSID is not derived from the frequency: it is a
 * curated table value selected by the 24-bit field (xit_tune_tsid.h).
 *
 * [CCP-5] Each tune procedure has two entry points over one shared block-onward
 * body: the two-argument pre-CCP-5 form (block onward, no band select) and the
 * parameter-struct form whose skip_preamble flag selects whether the seven-write
 * band-select preamble is emitted first. Both forms emit identical bytes for the
 * block itself; the flag changes nothing below it (BRIEF-CCP5 section 1).
 */
#include "xit/xit_tune.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "xit/xit_config.h"
#include "xit/xit_device.h"
#include "xit/xit_log.h"
#include "xit/xit_protocol.h"
#include "xit/xit_tuneconv.h" /* BRIEF-CCP7: the tune-span card conversation */
#include "xit/xit_pretune_delay.h" /* BRIEF-CCP8: pre-tune pacing policy */
#include "xit/xit_tune_retune.h" /* BRIEF-CCP20: warm same-band retune */
#include "xit/xit_tune_tsid.h"   /* BRIEF-CCP25: satellite TSID table/lookup */

/* Generated tables; see src/core/generated/xit_terr_tables.c,
 * xit_sat_tables.c and xit_pretune_tables.c. */
#include "xit_generated.h"

int xit_tune_field_terrestrial(uint64_t freq_hz, uint32_t *khz)
{
    uint64_t value;

    if (khz == NULL) {
        return XIT_ERR_ARG;
    }
    if (freq_hz == 0u) {
        return XIT_ERR_RANGE;
    }
    value = freq_hz / 1000u;
    if (value > (uint64_t)XIT_TUNE_FIELD_MAX) {
        return XIT_ERR_RANGE;
    }
    *khz = (uint32_t)value;
    return XIT_OK;
}

int xit_tune_field_satellite(uint64_t freq_hz, uint32_t *field)
{
    uint64_t khz;
    uint64_t value;

    if (field == NULL) {
        return XIT_ERR_ARG;
    }
    khz = freq_hz / 1000u;
    if (khz <= (uint64_t)XIT_SAT_IF_OFFSET_KHZ) {
        return XIT_ERR_RANGE;
    }
    value = (khz - (uint64_t)XIT_SAT_IF_OFFSET_KHZ) / (uint64_t)XIT_SAT_DIVISOR;
    if (value > (uint64_t)XIT_TUNE_FIELD_MAX) {
        return XIT_ERR_RANGE;
    }
    *field = (uint32_t)value;
    return XIT_OK;
}

static const struct xit_tune_step *terr_preamble(size_t *n)
{
    if (n != NULL) {
        *n = (size_t)XIT_TERR_PRE_STEP_COUNT;
    }
    return xit_terr_pre_table;
}

static const struct xit_tune_step *terr_tune(size_t *n)
{
    if (n != NULL) {
        *n = (size_t)XIT_TERR_TUNE_STEP_COUNT;
    }
    return xit_terr_tune_table;
}

static const struct xit_tune_step *terr_postamble(size_t *n)
{
    if (n != NULL) {
        *n = (size_t)XIT_TERR_POST_STEP_COUNT;
    }
    return xit_terr_post_table;
}

static const struct xit_tune_step *sat_script(size_t *n)
{
    if (n != NULL) {
        *n = (size_t)XIT_SAT_STEP_COUNT;
    }
    return xit_sat_table;
}

/* [CCP-10] The fixed 9-step satellite postamble that follows the script; see
 * src/core/generated/xit_sat_tables.c. */
static const struct xit_tune_step *sat_postamble(size_t *n)
{
    if (n != NULL) {
        *n = (size_t)XIT_SAT_POST_STEP_COUNT;
    }
    return xit_sat_post_table;
}

/* [CCP-3] Per-band pre-tune demod block tables; see xit_pretune_tables.c. */
static const struct xit_pretune_step *terr_pretune(size_t *n)
{
    if (n != NULL) {
        *n = (size_t)XIT_TERR_PRETUNE_STEP_COUNT;
    }
    return xit_terr_pretune_table;
}

static const struct xit_pretune_step *sat_pretune(size_t *n)
{
    if (n != NULL) {
        *n = (size_t)XIT_SAT_PRETUNE_STEP_COUNT;
    }
    return xit_sat_pretune_table;
}

const struct xit_tune_step *xit_terr_preamble(size_t *count)
{
    return terr_preamble(count);
}

const struct xit_tune_step *xit_terr_tune(size_t *count)
{
    return terr_tune(count);
}

const struct xit_tune_step *xit_terr_postamble(size_t *count)
{
    return terr_postamble(count);
}

const struct xit_tune_step *xit_sat_script(size_t *count)
{
    return sat_script(count);
}

/* [CCP-10] The satellite postamble table, exposed for the table conformance
 * tests, mirroring xit_terr_postamble(). */
const struct xit_tune_step *xit_sat_postamble(size_t *count)
{
    return sat_postamble(count);
}

/* Sends one 0x2b write of `n` data bytes to a register window. */
static int reg_write_cmd(struct xit_device *dev, uint16_t addr,
                         const uint8_t *data, size_t n)
{
    uint8_t args[XIT_ARGS_MAX];

    if (data == NULL || n == 0u || n > (size_t)(XIT_ARGS_MAX - 3u)) {
        return XIT_ERR_ARG;
    }
    args[0] = (uint8_t)n;
    args[1] = (uint8_t)(addr >> 8);
    args[2] = (uint8_t)(addr & 0xFFu);
    (void)memcpy(&args[3], data, n);
    return xit_device_cmd(dev, XIT_CMD_REG_WRITE, args, 3u + n, NULL, 0u, NULL);
}

/* Sends one 0x2a read of `n` bytes; the value is discarded (tune side effect). */
static int reg_read_discard(struct xit_device *dev, uint16_t addr, size_t n)
{
    uint8_t args[3];

    if (n == 0u || n > 255u) {
        return XIT_ERR_ARG;
    }
    args[0] = (uint8_t)n;
    args[1] = (uint8_t)(addr >> 8);
    args[2] = (uint8_t)(addr & 0xFFu);
    return xit_device_cmd(dev, XIT_CMD_REG_READ, args, sizeof(args), NULL, 0u,
                          NULL);
}

/* Sends one 0x01 one-byte XDATA write (used by band select). */
static int write_mem_u8(struct xit_device *dev, uint32_t addr, uint8_t value)
{
    uint8_t args[7];

    args[0] = 1u;
    args[1] = XIT_MEM_SPACE;
    args[2] = (uint8_t)(addr >> 24);
    args[3] = (uint8_t)(addr >> 16);
    args[4] = (uint8_t)(addr >> 8);
    args[5] = (uint8_t)(addr & 0xFFu);
    args[6] = value;
    return xit_device_cmd(dev, XIT_CMD_WRITE_MEM, args, sizeof(args), NULL, 0u,
                          NULL);
}

/* Runs one table step, optionally patching the LE24 frequency field. */
static int run_step(struct xit_device *dev, const struct xit_tune_step *st,
                    uint32_t field, int have_field)
{
    uint8_t args[XIT_ARGS_MAX];
    size_t data_off;

    if (st->op == XIT_TUNE_READ) {
        return reg_read_discard(dev, st->addr, st->len == 0u ? 1u : (size_t)st->len);
    }
    /* [CCP-9] An XDATA step is a 0x01 WRITE_MEM, not a 0x2b register write: the
     * capture's two 0xf424 toggles are one-byte XDATA writes and the register
     * form of them is refused with status 0x15 on hardware (CCP8-RESULTS). It
     * reuses the run-up's primitive, so the frame is byte-identical to the
     * captured one. A length other than one byte is a table/code disagreement
     * and fails loudly before any frame is sent. */
    if (st->op == XIT_TUNE_XDATA) {
        if (st->data == NULL || st->len != 1u) {
            return XIT_ERR_ARG;
        }
        return write_mem_u8(dev, (uint32_t)st->addr, st->data[0]);
    }
    if (st->data == NULL || st->len == 0u ||
        (size_t)st->len > (size_t)(XIT_ARGS_MAX - 3u)) {
        return XIT_ERR_ARG;
    }

    args[0] = st->len;
    args[1] = (uint8_t)(st->addr >> 8);
    args[2] = (uint8_t)(st->addr & 0xFFu);
    (void)memcpy(&args[3], st->data, (size_t)st->len);

    data_off = 3u;
    if (have_field != 0 && st->freq_off != 0xFFu) {
        if ((size_t)st->freq_off + 3u > (size_t)st->len) {
            return XIT_ERR_ARG; /* table and code disagree: fail loudly */
        }
        args[data_off + (size_t)st->freq_off + 0u] = (uint8_t)(field & 0xFFu);
        args[data_off + (size_t)st->freq_off + 1u] = (uint8_t)((field >> 8) & 0xFFu);
        args[data_off + (size_t)st->freq_off + 2u] = (uint8_t)((field >> 16) & 0xFFu);
    }

    return xit_device_cmd(dev, XIT_CMD_REG_WRITE, args, 3u + (size_t)st->len, NULL,
                          0u, NULL);
}

static int run_table(struct xit_device *dev, const struct xit_tune_step *steps,
                     size_t count, uint32_t field, int have_field)
{
    size_t i;
    int rc;

    if (steps == NULL || count == 0u) {
        return XIT_ERR_ARG; /* generated tables missing from this build */
    }
    for (i = 0u; i < count; i++) {
        rc = run_step(dev, &steps[i], field, have_field);
        if (rc != XIT_OK) {
            xit_log_event(XIT_LOG_ERROR, rc, (int)i);
            return rc;
        }
    }
    return XIT_OK;
}

/* [FIX1] The optional settle between the 18-byte tune write and the postamble.
 * Zero (the default, and the pre-FIX1 value) makes no call at all, so the
 * transport delay hook is never reached and the wire sequence and timing are
 * unchanged. A non-zero value waits through the transport's own delay hook,
 * exactly like the generated pre-tune pacing: a delay failure is not a tune
 * failure, and the postamble still runs. */
static void tune_postamble_settle(struct xit_device *dev)
{
    if (dev->tune_postamble_delay_ms != 0u) {
        (void)xit_device_delay(dev, dev->tune_postamble_delay_ms);
    }
}

int xit_tune_set_postamble_delay_ms(struct xit_device *dev, uint32_t delay_ms)
{
    if (dev == NULL) {
        return XIT_ERR_ARG;
    }
    dev->tune_postamble_delay_ms = delay_ms;
    return XIT_OK;
}

uint32_t xit_tune_postamble_delay_ms(const struct xit_device *dev)
{
    return (dev != NULL) ? dev->tune_postamble_delay_ms : 0u;
}

/* [SATPROBE] The satellite script's vendor wait placement. It is a timing-only
 * variant of the 17-row script: row 13 is the frequency burst, row 16 is the
 * 03cc 08 00 tuner-window close. The vendor capture waits 10.7-11.7 ms after the
 * burst and 50.5-51.5 ms before the close; 11 and 51 are the midpoints of those
 * two measured intervals. No row is added, removed, reordered or changed. */
int xit_tune_set_sat_vendor_waits(struct xit_device *dev, int on)
{
    if (dev == NULL) {
        return XIT_ERR_ARG;
    }
    dev->tune_sat_vendor_waits = (on != 0) ? 1u : 0u;
    return XIT_OK;
}

static int run_sat_script(struct xit_device *dev,
                          const struct xit_tune_step *steps, size_t count,
                          uint32_t field, int vendor_waits)
{
    size_t i;
    int rc;

    if (steps == NULL || count == 0u) {
        return XIT_ERR_ARG;
    }
    for (i = 0u; i < count; i++) {
        if (vendor_waits != 0 && i == 16u) {
            (void)xit_device_delay(dev, XIT_SAT_VENDOR_WAIT_BEFORE_CLOSE_MS);
        }
        rc = run_step(dev, &steps[i], field, 1);
        if (rc != XIT_OK) {
            xit_log_event(XIT_LOG_ERROR, rc, (int)i);
            return rc;
        }
        if (vendor_waits != 0 && i == 13u) {
            (void)xit_device_delay(dev, XIT_SAT_VENDOR_WAIT_AFTER_BURST_MS);
        }
    }
    return XIT_OK;
}

/* [CCP-2 §B] The fixed 14-command XDATA/0x03c8 run-up that immediately precedes
 * every captured cold tune (app frames 807-834; channel_scan 772-795,
 * 92324-92347, 93126-93149; bs102 702-730; bs-capture 716-744). The read values
 * vary between captures (00/a1/a2/ff) and are discarded. There is no delay in
 * this run-up: its own captured gaps are sub-millisecond. (The pre-tune block
 * BEFORE it is a different story: CCP7-TUNEHEAD-RESULTS.md measured ~21 ms
 * waits at its head, replayed by the BRIEF-CCP8 policy.) The pulses and
 * register accesses are reproduced verbatim from the captures; the read values
 * are not interpreted. */
static int tune_runup(struct xit_device *dev)
{
    static const uint8_t one = 0x01u;
    static const uint8_t zero = 0x00u;
    static const uint8_t a9[1] = {0xA9u};
    static const uint8_t c4[1] = {0xC4u};
    static const uint8_t x81[1] = {0x81u};
    static const uint8_t pair00[2] = {0x00u, 0x00u};
    int rc;

    /* 1-4: f424=01 ; 03c8 <- a9 ; f424=00 ; read 03c8 (discarded). */
    rc = write_mem_u8(dev, 0x0000F424u, one);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = reg_write_cmd(dev, 0x03C8u, a9, sizeof(a9));
    if (rc != XIT_OK) {
        return rc;
    }
    rc = write_mem_u8(dev, 0x0000F424u, zero);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = reg_read_discard(dev, 0x03C8u, 1u);
    if (rc != XIT_OK) {
        return rc;
    }

    /* 5-9: 03c8 <- 00 00 ; f424=01 ; 03c8 <- c4 ; f424=00 ; read (discarded). */
    rc = reg_write_cmd(dev, 0x03C8u, pair00, sizeof(pair00));
    if (rc != XIT_OK) {
        return rc;
    }
    rc = write_mem_u8(dev, 0x0000F424u, one);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = reg_write_cmd(dev, 0x03C8u, c4, sizeof(c4));
    if (rc != XIT_OK) {
        return rc;
    }
    rc = write_mem_u8(dev, 0x0000F424u, zero);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = reg_read_discard(dev, 0x03C8u, 1u);
    if (rc != XIT_OK) {
        return rc;
    }

    /* 10-14: 03c8 <- 00 00 ; f424=01 ; 03c8 <- 81 ; f424=00 ; read (discarded). */
    rc = reg_write_cmd(dev, 0x03C8u, pair00, sizeof(pair00));
    if (rc != XIT_OK) {
        return rc;
    }
    rc = write_mem_u8(dev, 0x0000F424u, one);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = reg_write_cmd(dev, 0x03C8u, x81, sizeof(x81));
    if (rc != XIT_OK) {
        return rc;
    }
    rc = write_mem_u8(dev, 0x0000F424u, zero);
    if (rc != XIT_OK) {
        return rc;
    }
    return reg_read_discard(dev, 0x03C8u, 1u);
}

/* [CCP-3] The per-band pre-tune demod block: the register-programming sequence
 * that every capture carries between band select and the 14-command run-up
 * (CCP3-ANALYSIS.md; artifacts/ccp3-pretune-terrestrial.txt, 184 events, and
 * artifacts/ccp3-pretune-satellite.txt, 157 events, replayed byte for byte).
 * The three step kinds use the same primitives as the rest of the tune path:
 * XDATA -> write_mem_u8, REGW -> reg_write_cmd, REGR -> reg_read_discard. Every
 * step is error-checked and a failure aborts the tune, exactly like the run-up.
 * The REGR values captured in the artifacts are evidence only and are discarded
 * here. [CCP-20/CCP-25] This is a range runner, not a cold-only block: the warm
 * terrestrial retune runs rows 167..176 through it, and the warm satellite
 * retune runs rows 80..83 (with the row-81 TSID patch below). The full
 * 0..count range is the cold-tune path.
 *
 * [CCP-7] This function runs one contiguous range of it, `begin` inclusive to
 * `end` exclusive: the whole table on the default path, the two halves around
 * the inserted card conversation otherwise. The table-global index is what a
 * failure logs, so the split changes no diagnostic either.
 *
 * [CCP-8] The block is NOT delay-free in the captures. The old claim here (and
 * in the CCP-3 note) that every captured gap in this block is sub-millisecond
 * is contradicted by
 * CCP7-TUNEHEAD-RESULTS.md: both tune captures wait ~21 ms after step 1 and
 * ~21 ms after step 2, plus smaller waits deeper in the block, and the first
 * REGW (step 4) is issued ~42 ms after step 0. `delays` is the band's generated
 * profile (tools/ccp8_extract.py; delay[i] is waited BEFORE step i) or NULL.
 * With NULL this function makes no delay call at all - the pre-CCP-8 timing,
 * byte for byte. With a table, only a non-zero delay[i] reaches
 * xit_device_delay(), and `i` is the table-global index, so the two CCP-7 split
 * ranges compose with the profile without an offset. The conversation segment
 * itself is not part of this range and gets no delay.
 *
 * [CCP-25] `tsid_valid` enables the one computed non-frequency wire value: the
 * satellite pretune's e9 row - the REGW to 0x03c8, len 4, whose first data byte
 * is 0xE9 - is emitted as `e9 <hi> <lo> 00` built from `tsid` instead of the
 * generated placeholder. T-TABLE-2 pins that row 81 is the only match in
 * xit_sat_pretune_table and that the terrestrial table has none. With
 * `tsid_valid == 0` the row is emitted from st->data byte for byte, which is the
 * unknown-field cold fallback (DESIGN-CCP25 4.3/4.5). */
static int tune_pretune_range(struct xit_device *dev,
                              const struct xit_pretune_step *steps,
                              size_t begin, size_t end,
                              const uint16_t *delays, uint16_t tsid,
                              uint8_t tsid_valid)
{
    size_t i;
    int rc;

    for (i = begin; i < end; i++) {
        const struct xit_pretune_step *st = &steps[i];

        /* [CCP-8] The captured wait belongs BEFORE the step it precedes. A zero
         * entry (and a NULL table) performs no call at all, so the OFF policy is
         * timing-identical to the pre-CCP-8 path. */
        if (delays != NULL && delays[i] != 0u) {
            (void)xit_device_delay(dev, (uint32_t)delays[i]);
        }
        switch (st->op) {
        case XIT_PRETUNE_XDATA:
            if (st->data == NULL || st->len != 1u) {
                return XIT_ERR_ARG; /* table and code disagree: fail loudly */
            }
            rc = write_mem_u8(dev, (uint32_t)st->addr, st->data[0]);
            break;
        case XIT_PRETUNE_REGW:
            if (tsid_valid != 0u && st->data != NULL && st->addr == 0x03C8u &&
                st->len == 4u && st->data[0] == 0xE9u) {
                /* [CCP-25] The only patched pretune row: e9 <hi> <lo> 00. */
                uint8_t e9[4];

                e9[0] = 0xE9u;
                e9[1] = (uint8_t)(tsid >> 8);
                e9[2] = (uint8_t)(tsid & 0xFFu);
                e9[3] = 0x00u;
                rc = reg_write_cmd(dev, st->addr, e9, sizeof(e9));
            } else {
                rc = reg_write_cmd(dev, st->addr, st->data, (size_t)st->len);
            }
            break;
        case XIT_PRETUNE_REGR:
            rc = reg_read_discard(dev, st->addr,
                                  st->len == 0u ? 1u : (size_t)st->len);
            break;
        default:
            return XIT_ERR_ARG; /* unknown step kind: fail loudly */
        }
        if (rc != XIT_OK) {
            xit_log_event(XIT_LOG_ERROR, rc, (int)i);
            return rc;
        }
    }
    return XIT_OK;
}

/* [CCP-7] The block as the tune path runs it: the whole table, or - when a
 * band-matched conversation flag is on - the table split at the GENERATED insert
 * index: steps [0 .. index] -> conversation -> [index + 1 .. end] -> run-up.
 *
 * The index is not a constant in this file (BRIEF-CCP7 risk R2): it comes from
 * the generated table header, so regenerating the table moves the split with it.
 * A table that cannot be split - no insert point, or an index that would leave
 * the conversation last - is refused before any frame is sent, rather than
 * silently replayed as a different flow. With XIT_TUNE_CONV_OFF nothing about
 * this function's behaviour changes: one call, the same range, the same order,
 * the same diagnostics.
 *
 * [CCP-8] `delays` (NULL or the band's generated profile, `delay_count` entries)
 * travels down to tune_pretune_range() unchanged, so the waits are the same
 * table-global entries on both sides of the inserted conversation. A profile
 * whose length is not this table's length is refused before any frame is sent:
 * a band mismatch must fail loudly, never silently shift every delay by one.
 *
 * [CCP-25] `tsid`/`tsid_valid` travel to every tune_pretune_range() call
 * unchanged; the cold satellite path is their only consumer today. */
static int tune_pretune(struct xit_device *dev,
                        const struct xit_pretune_step *steps, size_t count,
                        enum xit_tune_conv conv, const uint16_t *delays,
                        size_t delay_count, uint16_t tsid, uint8_t tsid_valid)
{
    size_t split;
    int rc;

    if (steps == NULL || count == 0u) {
        return XIT_ERR_ARG; /* generated tables missing from this build */
    }
    if (delays != NULL && delay_count != count) {
        return XIT_ERR_ARG; /* table and policy disagree: fail loudly */
    }
    if (conv == XIT_TUNE_CONV_OFF) {
        return tune_pretune_range(dev, steps, 0u, count, delays, tsid,
                                  tsid_valid);
    }

    split = xit_tuneconv_insert_index(conv);
    if (split == (size_t)-1 || split + 1u >= count) {
        return XIT_ERR_ARG; /* table and policy disagree: fail loudly */
    }
    rc = tune_pretune_range(dev, steps, 0u, split + 1u, delays, tsid,
                            tsid_valid);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = xit_tuneconv_run(dev, conv);
    if (rc != XIT_OK) {
        return rc;
    }
    return tune_pretune_range(dev, steps, split + 1u, count, delays, tsid,
                              tsid_valid);
}

int xit_band_select(struct xit_device *dev, enum xit_band band)
{
    /* [CCP-2, 2026-11-04] Both bands share ONE captured sequence (brief §A):
     * d8c3=00, d8b0=01, d8b1=01, d8af=00, d8af=01. Frame evidence: app session
     * 233/235/237/239/241; bs-capture 234/236/238/240/242; bs102 session
     * 234/236/238/240/242. Order and values are identical in all three, and the
     * captured inter-command gaps are ~0.3 ms, so there is no deliberate delay.
     * This supersedes the analysis-doc §9.1 band attribution, which was wrong:
     * no capture contains the "terrestrial" d8c3=01 variant, and §9.1's ~15 ms
     * satellite gap rests on a misread timeline.
     * [CCP-3, 2026-11-04] Two XDATA writes precede that five-write sequence in
     * every capture (BRIEF-CCP3 step 1): d8c5=01 then d8c4=01, immediately
     * before d8c3. Frame evidence: app 229/231, bs-capture 230/232, bs102
     * 230/232. Same zero-delay rule; the guards are unchanged. */
    static const uint32_t addr[7] = {0x0000D8C5u, 0x0000D8C4u, 0x0000D8C3u,
                                     0x0000D8B0u, 0x0000D8B1u, 0x0000D8AFu,
                                     0x0000D8AFu};
    static const uint8_t value[7] = {0x01u, 0x01u, 0x00u, 0x01u, 0x01u, 0x00u,
                                     0x01u};
    size_t i;
    int rc;

    if (dev == NULL) {
        return XIT_ERR_ARG;
    }
    if (dev->in_flight != 0u) {
        return XIT_ERR_BUSY;
    }
    if (band != XIT_BAND_ISDBT && band != XIT_BAND_ISDBS) {
        return XIT_ERR_ARG;
    }

    for (i = 0u; i < sizeof(addr) / sizeof(addr[0]); i++) {
        rc = write_mem_u8(dev, addr[i], value[i]);
        if (rc != XIT_OK) {
            return rc;
        }
    }
    return XIT_OK;
}

/* [CCP-5] The terrestrial block-onward body. The two-argument entry point below
 * and the parameter-struct form both end up here, so there is exactly one place
 * that emits the pre-tune block, the run-up, the tune write and the postamble.
 * [CCP-7] `conv` is the inserted-conversation policy: XIT_TUNE_CONV_OFF is the
 * pre-CCP-7 body, byte for byte.
 * [CCP-8] `delays`/`delay_count` are the band's generated pre-tune pacing (NULL
 * and 0 when the policy is off). */
static int tune_terrestrial_block(struct xit_device *dev, uint64_t freq_hz,
                                  enum xit_tune_conv conv,
                                  const uint16_t *delays, size_t delay_count)
{
    uint32_t khz = 0u;
    size_t n = 0u;
    const struct xit_tune_step *table;
    const struct xit_pretune_step *pretune;
    int rc;

    if (dev == NULL) {
        return XIT_ERR_ARG;
    }
    rc = xit_tune_field_terrestrial(freq_hz, &khz);
    if (rc != XIT_OK) {
        return rc;
    }
    /* [CCP-12] Record the band for the lock poll once the frequency is known to
     * be encodable, so a rejected tune leaves the previous band recorded. This
     * assignment emits no frame: the tune-path counts are unchanged. */
    dev->last_tune_band = (uint8_t)XIT_BAND_ISDBT;

    /* [CCP-3] Validation precedes the block, as it precedes the run-up: an
     * out-of-range frequency emits no frame at all. */
    pretune = terr_pretune(&n);
    rc = tune_pretune(dev, pretune, n, conv, delays, delay_count, 0u, 0u);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = tune_runup(dev);
    if (rc != XIT_OK) {
        return rc;
    }

    /* The table pointer and its count are fetched in separate statements: the
     * evaluation order of function arguments is unspecified in C, so passing
     * `table(n)` and `n` in the same call would be a latent bug. */
    table = terr_preamble(&n);
    rc = run_table(dev, table, n, 0u, 0);
    if (rc != XIT_OK) {
        return rc;
    }
    table = terr_tune(&n);
    /* [PROBE-READS] Bracket the one 18-byte 0x03c0 tune write. Both calls are
     * no-ops on every pre-existing path (tune_probe is NULL), so the tune's
     * frames are unchanged unless a caller installed the hooks. */
    if (dev->tune_probe != NULL && dev->tune_probe->before_tune_write != NULL) {
        dev->tune_probe->before_tune_write(dev->tune_probe->ctx, dev);
    }
    rc = run_table(dev, table, n, khz, 1);
    if (rc != XIT_OK) {
        return rc;
    }
    if (dev->tune_probe != NULL && dev->tune_probe->after_tune_write != NULL) {
        dev->tune_probe->after_tune_write(dev->tune_probe->ctx, dev);
    }
    /* [FIX1] Optional settle between the tune write and the demod start. The
     * after_tune_write hook above is the probe's observation, not a wire frame;
     * with the default zero this call is a no-op. */
    tune_postamble_settle(dev);
    table = terr_postamble(&n);
    return run_table(dev, table, n, 0u, 0u);
}

/* [CCP-20] The vendor's warm same-band terrestrial retune. Provenance is
 * AUDIT-CCP19-A1 section 3: sample gap #1 records 3129-3303, identical in all
 * 142 terrestrial fast gaps of that census. It is NOT the cold composition:
 * no band select, no 184-step pre-tune block, no run-up, no card conversation,
 * no 81 FE - only the six-op status bracket, the demod stop, the ten-step
 * reduced tail, the shortened preamble, the tune burst and the postamble.
 *
 * The bracket and the stop are vendor-only frames (no generated table carries
 * them): the bracket's two 00 00 writes frame the run-up's own a9 gate, and the
 * stop is the driver's FUN_140091de8(...,0) write (REPORT-CCP19-REA section
 * 3.3). Everything the generated tables already carry is selected from them:
 * the tail is xit_terr_pretune_table[167..176] by index (A1 section 3 pins
 * those ten rows as the vendor's reduced tail; the skipped 177..183 suffix
 * includes index 182's 80 28 write), and the shortened preamble is
 * xit_terr_pre_table[1..], i.e. pre_table[0]'s 81 FE step skipped. No literal
 * from either table is duplicated here.
 *
 * `delays` keeps the CCP-8 policy semantics: the reduced tail is run through
 * tune_pretune_range() on its table-global indices, so ON waits exactly the
 * generated profile for 167..176 (only 170 is non-zero, 1 ms) and OFF makes no
 * delay call at all. There is no other delay in the composition. */
#define XIT_TERR_RETUNE_TAIL_BEGIN 167u
#define XIT_TERR_RETUNE_TAIL_END 177u /* exclusive */

static int tune_terrestrial_retune_body(struct xit_device *dev,
                                        uint64_t freq_hz,
                                        const uint16_t *delays,
                                        size_t delay_count)
{
    /* A1 section 3: 03c8 <- 00 00 ... 03c8 <- c3 01 and the bracket's read. */
    static const uint8_t pair00[2] = {0x00u, 0x00u};
    static const uint8_t demod_stop[2] = {0xC3u, 0x01u};
    static const uint8_t a9[1] = {0xA9u};
    static const uint8_t one = 0x01u;
    static const uint8_t zero = 0x00u;
    uint32_t khz = 0u;
    size_t pretune_count = 0u;
    size_t n = 0u;
    const struct xit_pretune_step *pretune;
    const struct xit_tune_step *table;
    int rc;

    if (dev == NULL) {
        return XIT_ERR_ARG;
    }
    rc = xit_tune_field_terrestrial(freq_hz, &khz);
    if (rc != XIT_OK) {
        return rc; /* out of range emits no frame, as on the cold path */
    }

    /* Everything that can be refused is refused before the first frame: a
     * table too short for the tail, or a pacing profile of the wrong band. */
    pretune = terr_pretune(&pretune_count);
    if (pretune == NULL || pretune_count < XIT_TERR_RETUNE_TAIL_END) {
        return XIT_ERR_ARG; /* table and code disagree: fail loudly */
    }
    if (delays != NULL && delay_count != pretune_count) {
        return XIT_ERR_ARG; /* table and policy disagree: fail loudly */
    }

    /* [CCP-12] Record the band for the lock poll once the frequency is known to
     * be encodable; as on the cold path this assignment emits no frame. */
    dev->last_tune_band = (uint8_t)XIT_BAND_ISDBT;

    /* 1. The six-op status bracket: 00 00 ; f424=01 ; a9 ; f424=00 ; read ;
     *    00 00. The middle four are the run-up's ops 1-4. */
    rc = reg_write_cmd(dev, 0x03C8u, pair00, sizeof(pair00));
    if (rc != XIT_OK) {
        return rc;
    }
    rc = write_mem_u8(dev, 0x0000F424u, one);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = reg_write_cmd(dev, 0x03C8u, a9, sizeof(a9));
    if (rc != XIT_OK) {
        return rc;
    }
    rc = write_mem_u8(dev, 0x0000F424u, zero);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = reg_read_discard(dev, 0x03C8u, 1u);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = reg_write_cmd(dev, 0x03C8u, pair00, sizeof(pair00));
    if (rc != XIT_OK) {
        return rc;
    }

    /* 2. The demod stop: 03c8 <- c3 01. The vendor-only write our cold path
     *    never emits; the postamble below is the matching c3 00 start. */
    rc = reg_write_cmd(dev, 0x03C8u, demod_stop, sizeof(demod_stop));
    if (rc != XIT_OK) {
        return rc;
    }

    /* 3. The reduced register tail: the ten generated rows 167..176, with the
     *    generated pacing for those table-global indices. */
    rc = tune_pretune_range(dev, pretune, (size_t)XIT_TERR_RETUNE_TAIL_BEGIN,
                            (size_t)XIT_TERR_RETUNE_TAIL_END, delays, 0u, 0u);
    if (rc != XIT_OK) {
        return rc;
    }

    /* 4. The shortened preamble: everything after the 81 FE bus/repeater step. */
    table = terr_preamble(&n);
    if (table == NULL || n < 2u) {
        return XIT_ERR_ARG; /* table and code disagree: fail loudly */
    }
    rc = run_table(dev, table + 1u, n - 1u, 0u, 0);
    if (rc != XIT_OK) {
        return rc;
    }

    /* 5. The tune burst with the requested frequency, then 6. the unchanged
     *    postamble, whose last step is the c3 00 start. */
    table = terr_tune(&n);
    rc = run_table(dev, table, n, khz, 1);
    if (rc != XIT_OK) {
        return rc;
    }
    /* [FIX1] The same optional settle as the cold body: the warm retune's tune
     * write is followed by the same postamble, so it gets the same wait. Zero
     * (the default) makes no call and leaves the CCP-20 composition untouched. */
    tune_postamble_settle(dev);
    table = terr_postamble(&n);
    return run_table(dev, table, n, 0u, 0);
}

int xit_tune_terrestrial_retune(struct xit_device *dev, uint64_t freq_hz,
                                enum xit_pretune_delays delays)
{
    const uint16_t *profile = NULL;
    size_t profile_count = 0u;

    if (delays == XIT_PRETUNE_DELAYS_OFF) {
        return tune_terrestrial_retune_body(dev, freq_hz, NULL, 0u);
    }
    if (delays != XIT_PRETUNE_DELAYS_ON) {
        return XIT_ERR_ARG; /* not a pacing policy this build knows */
    }
    profile = xit_pretune_delay_table(XIT_BAND_ISDBT, &profile_count);
    if (profile == NULL || profile_count == 0u) {
        return XIT_ERR_ARG; /* generated table missing from this build */
    }
    return tune_terrestrial_retune_body(dev, freq_hz, profile, profile_count);
}

/* [FIX2C] The shared post-lock warm retune the vendor sends after the first
 * 0x03 and before the re-acquisition (RETUNE-ANALYSIS 5.6/5.7). The captured
 * composition is the terrestrial CCP-20 body; the satellite warm body exists
 * (CCP-25) but this capture does not exercise it, so a satellite caller gets
 * XIT_ERR_UNSUPPORTED rather than an invented sequence. The caller can then
 * either skip (the vendor order is not established for that band) or use the
 * explicit xit_tune_satellite_retune() API with a known TSID. */
int xit_tune_retune_after_lock(struct xit_device *dev, enum xit_band band,
                               uint64_t freq_hz)
{
    if (dev == NULL) {
        return XIT_ERR_ARG;
    }
    if (band == XIT_BAND_ISDBT) {
        /* Pretune pacing OFF is the captured warm composition's own policy:
         * the 51-frame body carries only the generated 1 ms tail wait. */
        return xit_tune_terrestrial_retune(dev, freq_hz,
                                           XIT_PRETUNE_DELAYS_OFF);
    }
    if (band == XIT_BAND_ISDBS) {
        return XIT_ERR_UNSUPPORTED;
    }
    return XIT_ERR_ARG;
}

/* [CCP-25] The satellite warm prefix's only pretune range: rows 80..83
 * (DESIGN-CCP25 1.4). Index 81 is the table's one e9 row and the TSID patch
 * point; index 83 is the f424 <- 01 that replaces run-up row 0. */
#define XIT_SAT_RETUNE_HEAD_BEGIN 80u
#define XIT_SAT_RETUNE_HEAD_END 84u /* exclusive */

/* [CCP-25] The vendor's warm same-band satellite retune: the exact 35-frame
 * composition of DESIGN-CCP25 1.7/S8.2, verified token for token against the six
 * fast gaps (#143/#144/#145/#146/#147/#149). It is NOT the cold composition:
 * no band select, no 157-row pretune block, no run-up row 0 (row 83 is already
 * the f424 <- 01), no 81 FE, no card conversation and no application TS-status
 * traffic.
 *
 * The nine-frame prefix is the 4-op table head (row 81 emitted once, patched to
 * e9 <tsid_hi> <tsid_lo> 00), run-up rows 1..3 (a9 ; f424 <- 00 ; read 03c8),
 * and the vendor framing 03c8 <- 00 00 ; 03c8 <- c3 01. The 17-row script then
 * runs whole with its own frequency patch, followed by the unchanged 9-row
 * postamble. `delays` keeps the CCP-8 semantics on the table-global 80..83
 * indices; every generated entry there is zero, so ON adds no wait and no delay
 * is invented.
 *
 * Every rejection - field, table length, pacing profile - happens before the
 * first frame, and a rejected call leaves the caller's history untouched. */
static int tune_satellite_retune_body(struct xit_device *dev, uint64_t freq_hz,
                                      uint16_t tsid, const uint16_t *delays,
                                      size_t delay_count)
{
    static const uint8_t pair00[2] = {0x00u, 0x00u};
    static const uint8_t demod_stop[2] = {0xC3u, 0x01u};
    static const uint8_t a9[1] = {0xA9u};
    static const uint8_t zero = 0x00u;
    uint32_t field = 0u;
    size_t pretune_count = 0u;
    size_t script_count = 0u;
    size_t post_count = 0u;
    const struct xit_pretune_step *pretune;
    const struct xit_tune_step *script;
    const struct xit_tune_step *post;
    int rc;

    if (dev == NULL) {
        return XIT_ERR_ARG;
    }
    rc = xit_tune_field_satellite(freq_hz, &field);
    if (rc != XIT_OK) {
        return rc; /* out of range emits no frame, as on the cold path */
    }

    /* Everything that can be refused is refused before the first frame: a table
     * too short for the prefix, a script/postamble whose generated shape is not
     * the captured 17/9, or a pacing profile of the wrong band. */
    pretune = sat_pretune(&pretune_count);
    script = sat_script(&script_count);
    post = sat_postamble(&post_count);
    if (pretune == NULL || pretune_count < (size_t)XIT_SAT_RETUNE_HEAD_END ||
        script == NULL || script_count != 17u || post == NULL ||
        post_count != 9u) {
        return XIT_ERR_ARG; /* table and code disagree: fail loudly */
    }
    if (delays != NULL && delay_count != pretune_count) {
        return XIT_ERR_ARG; /* table and policy disagree: fail loudly */
    }

    /* [CCP-12] Record the band for the lock poll once the frequency is known to
     * be encodable; the selector emits no band select on a warm tune, so this is
     * the only band signal before the first frame (DESIGN-CCP25 3.3). */
    dev->last_tune_band = (uint8_t)XIT_BAND_ISDBS;

    /* 1. T:sat_pretune[80..83], with row 81 patched to the target TSID. */
    rc = tune_pretune_range(dev, pretune, (size_t)XIT_SAT_RETUNE_HEAD_BEGIN,
                            (size_t)XIT_SAT_RETUNE_HEAD_END, delays, tsid, 1u);
    if (rc != XIT_OK) {
        return rc;
    }

    /* 2. run-up rows 1..3: a9 ; f424 <- 00 ; read 03c8. Row 0 is table row 83
     *    above; running it again would emit f424 <- 01 twice. */
    rc = reg_write_cmd(dev, 0x03C8u, a9, sizeof(a9));
    if (rc != XIT_OK) {
        return rc;
    }
    rc = write_mem_u8(dev, 0x0000F424u, zero);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = reg_read_discard(dev, 0x03C8u, 1u);
    if (rc != XIT_OK) {
        return rc;
    }

    /* 3. Vendor framing and the demod stop (CCP-20's c3 01, one e9 only). */
    rc = reg_write_cmd(dev, 0x03C8u, pair00, sizeof(pair00));
    if (rc != XIT_OK) {
        return rc;
    }
    rc = reg_write_cmd(dev, 0x03C8u, demod_stop, sizeof(demod_stop));
    if (rc != XIT_OK) {
        return rc;
    }

    /* 4. The whole 17-row script, row 13 patched with the requested field, then
     *    5. the unchanged 9-row postamble, whose last step is c3 00.
     * [FIX8] The warm body is a satellite composition like the cold one, so it
     * gets the vendor wait placement unconditionally and, in vendor mode, no
     * 55 ms post-close settle. Zero (the satprobe bench's old-timing mode) keeps
     * the pre-SATPROBE shape: run_table and the settle. */
    rc = run_sat_script(dev, script, script_count, field,
                        (dev->tune_sat_vendor_waits != 0u) ? 1 : 0);
    if (rc != XIT_OK) {
        return rc;
    }
    if (dev->tune_sat_vendor_waits == 0u) {
        tune_postamble_settle(dev);
    }
    return run_table(dev, post, post_count, 0u, 0);
}

int xit_tune_satellite_retune(struct xit_device *dev, uint64_t freq_hz,
                              uint16_t tsid, enum xit_pretune_delays delays)
{
    const uint16_t *profile = NULL;
    size_t profile_count = 0u;

    if (delays == XIT_PRETUNE_DELAYS_OFF) {
        return tune_satellite_retune_body(dev, freq_hz, tsid, NULL, 0u);
    }
    if (delays != XIT_PRETUNE_DELAYS_ON) {
        return XIT_ERR_ARG; /* not a pacing policy this build knows */
    }
    profile = xit_pretune_delay_table(XIT_BAND_ISDBS, &profile_count);
    if (profile == NULL || profile_count == 0u) {
        return XIT_ERR_ARG; /* generated table missing from this build */
    }
    return tune_satellite_retune_body(dev, freq_hz, tsid, profile,
                                      profile_count);
}

int xit_tune_terrestrial(struct xit_device *dev, uint64_t freq_hz)
{
    return tune_terrestrial_block(dev, freq_hz, XIT_TUNE_CONV_OFF, NULL, 0u);
}

int xit_tune_terrestrial_params(struct xit_device *dev,
                                const struct xit_tune_params *params)
{
    int rc;

    if (dev == NULL || params == NULL) {
        return XIT_ERR_ARG;
    }
    if (params->skip_preamble == 0u) {
        /* [CCP-5] Same order as the pre-CCP-5 runner path (band select first,
         * then the block-onward procedure), so the emitted bytes are unchanged,
         * including the out-of-range case where the preamble has already run. */
        rc = xit_band_select(dev, XIT_BAND_ISDBT);
        if (rc != XIT_OK) {
            return rc;
        }
    }
    return tune_terrestrial_block(dev, params->freq_hz, XIT_TUNE_CONV_OFF, NULL,
                                  0u);
}

/* [CCP-5] The satellite block-onward body, shared by both entry points.
 * [CCP-7] `conv` is the inserted-conversation policy, exactly as in the
 * terrestrial body.
 * [CCP-8] `delays`/`delay_count` are the band's generated pre-tune pacing (NULL
 * and 0 when the policy is off).
 * [CCP-25 D7] The cold path is patched too: the target field's TSID (when the
 * curated table knows it) replaces the generated row-81 placeholder, so a cold
 * tune to 403250 no longer carries 40 f1. An unknown field keeps the generated
 * bytes and logs the fallback note; it never refuses the tune. */
static int tune_satellite_block(struct xit_device *dev, uint64_t freq_hz,
                                enum xit_tune_conv conv,
                                const uint16_t *delays, size_t delay_count)
{
    /* [CCP-2 §B] The captures show exactly one 0x2b write 0x03c8 [81 fe]
     * between the run-up and the satellite table (bs102 frame 730,
     * bs-capture frame 744); the table then starts with 0x03cc [08 01]. */
    static const uint8_t sat_preamble[2] = {0x81u, 0xFEu};
    uint32_t field = 0u;
    uint16_t tsid = 0u;
    uint8_t tsid_valid = 0u;
    size_t n = 0u;
    const struct xit_tune_step *table;
    const struct xit_pretune_step *pretune;
    int rc;

    if (dev == NULL) {
        return XIT_ERR_ARG;
    }
    rc = xit_tune_field_satellite(freq_hz, &field);
    if (rc != XIT_OK) {
        return rc;
    }
    /* [CCP-25] The only TSID decision on the cold path. The lookup is exact and
     * cannot invent a value; a miss keeps the generated placeholder and records
     * why (field in `a`, the TSID tag in `b`). */
    if (xit_sat_tsid_lookup(field, &tsid) == XIT_OK) {
        tsid_valid = 1u;
    } else {
        xit_log_event(XIT_LOG_ERROR, (int)field, XIT_TSID_LOG_TAG);
    }
    /* [CCP-12] Record the band for the lock poll (see the terrestrial body): the
     * satellite selector is 0xa0. No frame is emitted by this assignment. */
    dev->last_tune_band = (uint8_t)XIT_BAND_ISDBS;

    /* [CCP-3] Validation precedes the block, as it precedes the run-up. */
    pretune = sat_pretune(&n);
    rc = tune_pretune(dev, pretune, n, conv, delays, delay_count, tsid,
                      tsid_valid);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = tune_runup(dev);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = reg_write_cmd(dev, 0x03C8u, sat_preamble, sizeof(sat_preamble));
    if (rc != XIT_OK) {
        return rc;
    }
    table = sat_script(&n);
    /* [SATPROBE] `tune_sat_vendor_waits` is a timing-only variant of this one
     * table: the rows and their order are identical, only the 11 ms / 51 ms
     * waits differ. Zero is the pre-SATPROBE path. */
    rc = run_sat_script(dev, table, n, field,
                        (dev->tune_sat_vendor_waits != 0u) ? 1 : 0);
    if (rc != XIT_OK) {
        return rc;
    }
    /* [FIX2C] Any tune-write -> postamble transition gets the vendor settle,
     * including the satellite cold body. The vendor capture's seven tune writes
     * are terrestrial, but the same demod-start ordering applies to the
     * satellite postamble, and leaving this body at zero would make the settle
     * depend on which band the caller picked.
     * [SATPROBE] In vendor-wait mode the settle is deliberately suppressed: the
     * vendor waits before the close (inside the script), not after it. */
    if (dev->tune_sat_vendor_waits == 0u) {
        tune_postamble_settle(dev);
    }
    /* [CCP-10] Afterwards the fixed satellite postamble, exactly as the
     * terrestrial body runs its own: same run_table(), no frequency field. */
    table = sat_postamble(&n);
    return run_table(dev, table, n, 0u, 0);
}

int xit_tune_satellite(struct xit_device *dev, uint64_t freq_hz)
{
    return tune_satellite_block(dev, freq_hz, XIT_TUNE_CONV_OFF, NULL, 0u);
}

int xit_tune_satellite_params(struct xit_device *dev,
                              const struct xit_tune_params *params)
{
    int rc;

    if (dev == NULL || params == NULL) {
        return XIT_ERR_ARG;
    }
    if (params->skip_preamble == 0u) {
        rc = xit_band_select(dev, XIT_BAND_ISDBS);
        if (rc != XIT_OK) {
            return rc;
        }
    }
    return tune_satellite_block(dev, params->freq_hz, XIT_TUNE_CONV_OFF, NULL,
                                0u);
}

/* [CCP-7] The band-selected body of the conversation run. It is the same shape
 * as the two parameter-struct functions above - the five/six-write pre-tune
 * preamble only when the caller has not already replayed it, then the block -
 * with the conversation policy carried down to tune_pretune().
 * [CCP-8] The same body carries the pre-tune pacing policy: `delays` is NULL
 * when it is off, so this function is the pre-CCP-8 body in that case. */
static int tune_params_conv_body(struct xit_device *dev, enum xit_band band,
                                 const struct xit_tune_params *params,
                                 enum xit_tune_conv conv,
                                 const uint16_t *delays, size_t delay_count)
{
    int rc;

    if (params->skip_preamble == 0u) {
        rc = xit_band_select(dev, band);
        if (rc != XIT_OK) {
            return rc;
        }
    }
    return (band == XIT_BAND_ISDBS)
               ? tune_satellite_block(dev, params->freq_hz, conv, delays,
                                      delay_count)
               : tune_terrestrial_block(dev, params->freq_hz, conv, delays,
                                        delay_count);
}

int xit_tune_params_conv(struct xit_device *dev, enum xit_band band,
                         const struct xit_tune_params *params,
                         enum xit_tune_conv conv)
{
    if (dev == NULL || params == NULL) {
        return XIT_ERR_ARG;
    }
    switch (conv) {
    case XIT_TUNE_CONV_OFF:
        /* The pre-CCP-7 dispatch, exactly: the runner's own band ternary. */
        return (band == XIT_BAND_ISDBS)
                   ? xit_tune_satellite_params(dev, params)
                   : xit_tune_terrestrial_params(dev, params);
    case XIT_TUNE_CONV_TERR:
        if (band != XIT_BAND_ISDBT) {
            /* Band-matched: the terrestrial conversation was captured on a
             * terrestrial session and is refused on the satellite band before a
             * single frame is emitted. */
            return XIT_ERR_ARG;
        }
        break;
    case XIT_TUNE_CONV_BS:
        if (band != XIT_BAND_ISDBS) {
            return XIT_ERR_ARG;
        }
        break;
    case XIT_TUNE_CONV_LIVE_TERR:
        if (band != XIT_BAND_ISDBT) {
            /* [CCP-13] Same band-matching as the verbatim values: the live
             * rounds carry the band's captured CARD_WRITE payloads. */
            return XIT_ERR_ARG;
        }
        break;
    case XIT_TUNE_CONV_LIVE_BS:
        if (band != XIT_BAND_ISDBS) {
            return XIT_ERR_ARG;
        }
        break;
    default:
        return XIT_ERR_ARG; /* not a conversation this build knows */
    }
    return tune_params_conv_body(dev, band, params, conv, NULL, 0u);
}

/* [CCP-8] The pre-tune pacing policy on top of xit_tune_params_conv().
 *
 * OFF is the existing entry point, called as-is: the pre-CCP-8 path is not
 * re-implemented, so it cannot drift. ON adds the band's generated delay
 * profile, waited inside tune_pretune_range() before each pre-tune step on the
 * table-global index; every other part of the tune (band select, the run-up,
 * the tune write/script, the postamble, and the conversation insert point) is
 * unchanged, and the conversation segment itself gets no delays. */
int xit_tune_params_conv_delays(struct xit_device *dev, enum xit_band band,
                                const struct xit_tune_params *params,
                                enum xit_tune_conv conv,
                                enum xit_pretune_delays delays)
{
    const uint16_t *profile;
    size_t profile_count = 0u;

    if (delays == XIT_PRETUNE_DELAYS_OFF) {
        return xit_tune_params_conv(dev, band, params, conv);
    }
    if (delays != XIT_PRETUNE_DELAYS_ON) {
        return XIT_ERR_ARG; /* not a pacing policy this build knows */
    }
    if (dev == NULL || params == NULL) {
        return XIT_ERR_ARG;
    }
    switch (conv) {
    case XIT_TUNE_CONV_OFF:
        break;
    case XIT_TUNE_CONV_TERR:
        if (band != XIT_BAND_ISDBT) {
            return XIT_ERR_ARG; /* band-matched, as in xit_tune_params_conv() */
        }
        break;
    case XIT_TUNE_CONV_BS:
        if (band != XIT_BAND_ISDBS) {
            return XIT_ERR_ARG;
        }
        break;
    case XIT_TUNE_CONV_LIVE_TERR:
        if (band != XIT_BAND_ISDBT) {
            /* [CCP-13] Same band-matching as xit_tune_params_conv(); this
             * second switch is the CCP-8 delays entry and must admit the
             * live values too - the first hardware run without it failed
             * here with XIT_ERR_ARG before a single conversation frame. */
            return XIT_ERR_ARG;
        }
        break;
    case XIT_TUNE_CONV_LIVE_BS:
        if (band != XIT_BAND_ISDBS) {
            return XIT_ERR_ARG;
        }
        break;
    default:
        return XIT_ERR_ARG; /* not a conversation this build knows */
    }
    /* Band-matched automatically: the band chooses the generated table. */
    profile = xit_pretune_delay_table(band, &profile_count);
    if (profile == NULL || profile_count == 0u) {
        return XIT_ERR_ARG; /* generated table missing from this build */
    }
    return tune_params_conv_body(dev, band, params, conv, profile,
                                 profile_count);
}

/* [CCP-20/CCP-25] True when the history makes the call a same-band retune:
 * one completed tune, a valid last band, and the requested band equal to it.
 * The caller applies the band's own extra eligibility - terrestrial needs
 * nothing more, satellite also needs the target field's TSID - and a cross-band
 * call always returns 0 here. */
static int tune_history_is_same_band_retune(
    const struct xit_tune_history *history, enum xit_band band)
{
    if (history == NULL || history->completed == 0u ||
        history->last_band_valid == 0u) {
        return 0;
    }
    return (history->last_band == (uint8_t)band) ? 1 : 0;
}

/* [CCP-25] The satellite arm of the warm gate (DESIGN-CCP25 2.2): same-band
 * history plus a target field whose TSID the curated table knows. The field
 * conversion is part of the predicate, so an out-of-range frequency cannot look
 * up a stale/uninitialised field; the cold fallback then still returns
 * XIT_ERR_RANGE before any frame. An unknown target returns 0 and stays cold. */
static int tune_history_is_warm_satellite(
    const struct xit_tune_history *history,
    const struct xit_tune_params *params, uint16_t *tsid)
{
    uint32_t field = 0u;
    uint16_t value = 0u;

    if (tune_history_is_same_band_retune(history, XIT_BAND_ISDBS) == 0) {
        return 0;
    }
    if (xit_tune_field_satellite(params->freq_hz, &field) != XIT_OK) {
        return 0;
    }
    if (xit_sat_tsid_lookup(field, &value) != XIT_OK) {
        return 0;
    }
    *tsid = value;
    return 1;
}

/* [CCP-20] The warm path has no conversation to run, so a satellite
 * conversation policy is a caller error exactly as it is on the cold path. */
static int tune_conv_is_terrestrial(enum xit_tune_conv conv)
{
    switch (conv) {
    case XIT_TUNE_CONV_OFF:
    case XIT_TUNE_CONV_TERR:
    case XIT_TUNE_CONV_LIVE_TERR:
        return 1;
    default:
        return 0;
    }
}

/* [CCP-25] The satellite mirror: a terrestrial conversation is a caller error
 * on a satellite warm tune; OFF/BS/LIVE_BS are accepted and then ignored, like
 * the terrestrial warm path's LIVE_TERR (T-HIST-8). */
static int tune_conv_is_satellite(enum xit_tune_conv conv)
{
    switch (conv) {
    case XIT_TUNE_CONV_OFF:
    case XIT_TUNE_CONV_BS:
    case XIT_TUNE_CONV_LIVE_BS:
        return 1;
    default:
        return 0;
    }
}

int xit_tune_params_conv_delays_history(struct xit_device *dev,
                                        enum xit_band band,
                                        const struct xit_tune_params *params,
                                        enum xit_tune_conv conv,
                                        enum xit_pretune_delays delays,
                                        struct xit_tune_history *history)
{
    uint16_t tsid = 0u;
    int rc;
    int warm = 0;

    /* A caller without its history must fail loudly: silently taking the cold
     * path would re-run the conversation and the full pre-tune block on a warm
     * retune, which is the stall CCP-19/CCP-20 exist to remove. */
    if (dev == NULL || params == NULL || history == NULL) {
        return XIT_ERR_ARG;
    }
    if (band == XIT_BAND_ISDBT &&
        tune_history_is_same_band_retune(history, band) != 0) {
        if (tune_conv_is_terrestrial(conv) == 0) {
            return XIT_ERR_ARG; /* band-mismatched, as on the cold path */
        }
        warm = 1;
        /* `conv` is intentionally not passed down: the vendor's fast path has
         * no card conversation, so even LIVE_TERR inserts none here. */
        rc = xit_tune_terrestrial_retune(dev, params->freq_hz, delays);
    } else if (band == XIT_BAND_ISDBS &&
               tune_history_is_warm_satellite(history, params, &tsid) != 0) {
        if (tune_conv_is_satellite(conv) == 0) {
            return XIT_ERR_ARG; /* band-mismatched, as on the cold path */
        }
        warm = 1;
        /* The target field was validated and looked up by the predicate above;
         * the body emits no card conversation and no band select. */
        rc = xit_tune_satellite_retune(dev, params->freq_hz, tsid, delays);
    } else {
        /* First tune of a session, cross-band, or a satellite target whose TSID
         * is unknown: exactly the cold path, byte for byte. */
        rc = xit_tune_params_conv_delays(dev, band, params, conv, delays);
    }
    if (rc == XIT_OK) {
        history->completed++;
        history->last_band = (uint8_t)band;
        history->last_band_valid = 1u;
        /* [CCP-24] The live conversation completes at most once per device
         * session (F3b/CCP-19 A2), so record the one cold terrestrial tune
         * that ran it. Warm retunes run no conversation and must not set this
         * even though they accept LIVE_TERR. */
        if (warm == 0 && band == XIT_BAND_ISDBT &&
            conv == XIT_TUNE_CONV_LIVE_TERR) {
            history->terr_conv_done = 1u;
        }
    } else {
        /* [CCP-25 D11] A failed tune must not leave the next call warm: the warm
         * prefix assumes a completed previous tune, while a failure can leave
         * the demod stopped (c3 01) or partially programmed. completed is not
         * incremented and terr_conv_done is not cleared. */
        history->last_band_valid = 0u;
    }
    return rc;
}

enum xit_lock_state xit_lock_state_from_byte(uint8_t value)
{
    switch (value) {
    case XIT_LOCK_VAL_ACQUIRING:
        return XIT_LOCKSTATE_ACQUIRING;
    case XIT_LOCK_VAL_SYNC:
        return XIT_LOCKSTATE_SYNC;
    case XIT_LOCK_VAL_LOCKED:
        return XIT_LOCKSTATE_LOCKED;
    case XIT_LOCK_VAL_NO_SIGNAL:
        return XIT_LOCKSTATE_NO_SIGNAL;
    default:
        return XIT_LOCKSTATE_UNKNOWN;
    }
}

/* [MINITUNE] One 0x2a read of `addr`, one byte. The raw value is returned so the
 * status block can report the lock byte as well as its mapped state; the wire
 * frame is identical to the read xit_lock_read() has always issued. */
static int reg_read_byte(struct xit_device *dev, uint16_t addr, uint8_t *out)
{
    uint8_t args[3];
    uint8_t value = 0u;
    size_t n = 0u;
    int rc;

    if (out == NULL) {
        return XIT_ERR_ARG;
    }
    args[0] = 1u;
    args[1] = (uint8_t)(addr >> 8);
    args[2] = (uint8_t)(addr & 0xFFu);
    rc = xit_device_cmd(dev, XIT_CMD_REG_READ, args, sizeof(args), &value, 1u, &n);
    if (rc != XIT_OK) {
        return rc;
    }
    if (n != 1u) {
        return XIT_ERR_SHORT;
    }
    *out = value;
    return XIT_OK;
}

int xit_lock_read(struct xit_device *dev, enum xit_lock_state *out)
{
    uint8_t value = 0u;
    int rc;

    if (dev == NULL || out == NULL) {
        return XIT_ERR_ARG;
    }
    rc = reg_read_byte(dev, XIT_REG_STATUS, &value);
    if (rc != XIT_OK) {
        return rc;
    }
    *out = xit_lock_state_from_byte(value);
    return XIT_OK;
}

/* [CCP-12] The captured poll cycle is five frames, not three, and its first
 * write arms the read through a band-specific window selector (BRIEF-CCP12,
 * CCP10-RESULTS):
 *   terrestrial: 0x03c8 <- 00 60 ; f424 <- 01 ; 0x03c8 <- 10 ; f424 <- 00 ; read
 *   satellite:   0x03c8 <- 00 a0 ; f424 <- 01 ; 0x03c8 <- 10 ; f424 <- 00 ; read
 * The two f424 writes are one-byte 0x01 WRITE_MEM frames, the same primitive the
 * tune preamble and run-up use (BRIEF-CCP9), not 0x2b register writes. The band
 * comes from the most recent tune (struct xit_device.last_tune_band), so a poll
 * on a device that has never been tuned keeps the terrestrial selector - the
 * pre-CCP-12 form. Every step is error-checked and a failure aborts the poll
 * with that error, before the read.
 *
 * [SATPROBE/SATPROBE2] The arm and the read are separate public primitives so a
 * bench can compose one poll cycle of a different read length. They are NOT a
 * one-time prologue: the vendor repeats this four-frame arm before EVERY 3-byte
 * acquisition read (SATDIFF 3.3), and arming once let the window drain like a
 * FIFO on the round-1 bench. xit_lock_poll_cycle_n() is the composition to use;
 * xit_lock_poll_once() keeps the original five-frame 1-byte poll through it. */
int xit_lock_arm(struct xit_device *dev)
{
    static const uint8_t terr_selector[2] = {0x00u, 0x60u};
    static const uint8_t sat_selector[2] = {0x00u, 0xA0u};
    static const uint8_t poll_data[1] = {0x10u};
    static const uint8_t one = 0x01u;
    static const uint8_t zero = 0x00u;
    const uint8_t *selector;
    int rc;

    if (dev == NULL) {
        return XIT_ERR_ARG;
    }
    selector = (dev->last_tune_band == (uint8_t)XIT_BAND_ISDBS) ? sat_selector
                                                               : terr_selector;
    rc = reg_write_cmd(dev, XIT_REG_STATUS, selector, sizeof(terr_selector));
    if (rc != XIT_OK) {
        return rc;
    }
    rc = write_mem_u8(dev, 0x0000F424u, one);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = reg_write_cmd(dev, XIT_REG_STATUS, poll_data, sizeof(poll_data));
    if (rc != XIT_OK) {
        return rc;
    }
    return write_mem_u8(dev, 0x0000F424u, zero);
}

int xit_lock_read_n(struct xit_device *dev, uint8_t *out, size_t n)
{
    uint8_t args[3];
    size_t got = 0u;
    int rc;

    if (dev == NULL || out == NULL || n == 0u || n > 255u) {
        return XIT_ERR_ARG;
    }
    (void)memset(out, 0, n);
    args[0] = (uint8_t)n;
    args[1] = (uint8_t)(XIT_REG_STATUS >> 8);
    args[2] = (uint8_t)(XIT_REG_STATUS & 0xFFu);
    rc = xit_device_cmd(dev, XIT_CMD_REG_READ, args, sizeof(args), out, n, &got);
    if (rc != XIT_OK) {
        return rc;
    }
    if (got != n) {
        return XIT_ERR_SHORT;
    }
    return XIT_OK;
}

static int lock_poll_raw(struct xit_device *dev, uint8_t *raw)
{
    return xit_lock_poll_cycle_n(dev, raw, 1u);
}

/* [SATPROBE2] One full poll iteration, arm and read in one call. The vendor's BS
 * cycle repeats the four selector/doorbell frames before EVERY 3-byte read
 * (SATDIFF 3.3); the previous satprobe armed once and then read bare, which let
 * the window act as a draining FIFO. n=1 reproduces the documented five-frame
 * poll byte-for-byte (xit_lock_poll_once() now calls this). */
int xit_lock_poll_cycle_n(struct xit_device *dev, uint8_t *out, size_t n)
{
    int rc;

    if (dev == NULL || out == NULL || n == 0u || n > 255u) {
        return XIT_ERR_ARG;
    }
    rc = xit_lock_arm(dev);
    if (rc != XIT_OK) {
        return rc;
    }
    return xit_lock_read_n(dev, out, n);
}

int xit_lock_poll_once(struct xit_device *dev, enum xit_lock_state *out)
{
    uint8_t raw = 0u;
    int rc;

    if (dev == NULL || out == NULL) {
        return XIT_ERR_ARG;
    }
    rc = lock_poll_raw(dev, &raw);
    if (rc != XIT_OK) {
        return rc;
    }
    *out = xit_lock_state_from_byte(raw);
    return XIT_OK;
}

/* [FIX8] The ISDB-S acquisition page rule. See xit_tune.h for the vendor ramp
 * and the threshold's justification. */
enum xit_lock_state xit_lock_state_from_sat_page(const uint8_t page[3])
{
    if (page == NULL) {
        return XIT_LOCKSTATE_UNKNOWN;
    }
    if (page[0] == XIT_SAT_PAGE_STATUS_LIVE) {
        return (page[2] >= XIT_SAT_PAGE_LIVE_LEVEL_MIN)
                   ? XIT_LOCKSTATE_LOCKED
                   : XIT_LOCKSTATE_ACQUIRING;
    }
    if (page[0] == XIT_SAT_PAGE_STATUS_ACQUIRING) {
        return XIT_LOCKSTATE_ACQUIRING;
    }
    if (page[0] == XIT_SAT_PAGE_STATUS_NO_SIGNAL) {
        return XIT_LOCKSTATE_NO_SIGNAL;
    }
    return XIT_LOCKSTATE_UNKNOWN;
}

int xit_lock_poll_sat_page(struct xit_device *dev, uint8_t page[3],
                           enum xit_lock_state *out)
{
    int rc;

    if (dev == NULL || page == NULL) {
        return XIT_ERR_ARG;
    }
    rc = xit_lock_poll_cycle_n(dev, page, XIT_SAT_PAGE_LEN);
    if (rc != XIT_OK) {
        return rc;
    }
    if (out != NULL) {
        *out = xit_lock_state_from_sat_page(page);
    }
    return XIT_OK;
}

/* [MINITUNE] One status page read, page selector written first (the 1a/19/69
 * shape): f424=01, select `page`, f424=00, read 0x03c0. */
static int status_page_plain(struct xit_device *dev, uint8_t page, uint8_t *out)
{
    int rc;

    rc = write_mem_u8(dev, 0x0000F424u, 0x01u);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = reg_write_cmd(dev, XIT_REG_TUNER, &page, 1u);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = write_mem_u8(dev, 0x0000F424u, 0x00u);
    if (rc != XIT_OK) {
        return rc;
    }
    return reg_read_byte(dev, XIT_REG_TUNER, out);
}

/* [MINITUNE] The 5b shape: a page-selector prefix write, then the 5b page, then
 * the read. */
static int status_page_5b(struct xit_device *dev, const uint8_t *prefix,
                          size_t prefix_len, uint8_t *out)
{
    static const uint8_t page[1] = {0x5Bu};
    int rc;

    rc = reg_write_cmd(dev, XIT_REG_TUNER, prefix, prefix_len);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = write_mem_u8(dev, 0x0000F424u, 0x01u);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = reg_write_cmd(dev, XIT_REG_TUNER, page, sizeof(page));
    if (rc != XIT_OK) {
        return rc;
    }
    rc = write_mem_u8(dev, 0x0000F424u, 0x00u);
    if (rc != XIT_OK) {
        return rc;
    }
    return reg_read_byte(dev, XIT_REG_TUNER, out);
}

int xit_lock_status_block(struct xit_device *dev, struct xit_lock_status *out)
{
    /* The four-write arm the corrected AGC probe proved is required: without it
     * a page-select write is refused with status 0x15 on hardware. */
    static const uint8_t bracket_on[2] = {0x01u, 0x00u};
    static const uint8_t latch_on[2] = {0x08u, 0x01u};
    static const uint8_t runup_a[3] = {0x87u, 0x84u, 0x41u};
    static const uint8_t runup_b[3] = {0x17u, 0x9Eu, 0x06u};
    static const uint8_t agc_prefix[3] = {0x59u, 0x05u, 0x01u};
    static const uint8_t field3_prefix[3] = {0x59u, 0x03u, 0x01u};
    static const uint8_t page4_a[2] = {0x59u, 0x04u};
    static const uint8_t page4_b[2] = {0x88u, 0x00u};
    static const uint8_t page4_c[2] = {0x87u, 0x80u};
    static const uint8_t page4_sel[1] = {0x69u};
    static const uint8_t latch_off[2] = {0x08u, 0x00u};
    static const uint8_t bracket_a[2] = {0x01u, 0x01u};
    int rc;

    if (dev == NULL || out == NULL) {
        return XIT_ERR_ARG;
    }
    (void)memset(out, 0, sizeof(*out));

    /* 1. The established lock read: the five-frame poll, raw byte retained. */
    rc = lock_poll_raw(dev, &out->lock_byte);
    if (rc != XIT_OK) {
        return rc;
    }
    out->lock_state = xit_lock_state_from_byte(out->lock_byte);

    /* 2. Arm the register window (the vendor's measurement-script head). From
     * here on every failure jumps to the release path: a refused page select
     * (status 0x15 is what an unlatched window returns on hardware) must not
     * leave 0x03cc latched and the 0x03c8 bracket open, because the next
     * command then runs against a half-armed window. FIX2B. */
    rc = reg_write_cmd(dev, XIT_REG_STATUS, bracket_on, sizeof(bracket_on));
    if (rc != XIT_OK) {
        goto release;
    }
    rc = reg_write_cmd(dev, XIT_REG_AUX, latch_on, sizeof(latch_on));
    if (rc != XIT_OK) {
        goto release;
    }
    rc = reg_write_cmd(dev, XIT_REG_TUNER, runup_a, sizeof(runup_a));
    if (rc != XIT_OK) {
        goto release;
    }
    rc = reg_write_cmd(dev, XIT_REG_TUNER, runup_b, sizeof(runup_b));
    if (rc != XIT_OK) {
        goto release;
    }

    /* 3. Walk the five-byte status page. */
    rc = status_page_plain(dev, 0x1Au, &out->status_page[0]);
    if (rc != XIT_OK) {
        goto release;
    }
    rc = status_page_plain(dev, 0x19u, &out->status_page[1]);
    if (rc != XIT_OK) {
        goto release;
    }
    rc = status_page_5b(dev, agc_prefix, sizeof(agc_prefix),
                        &out->status_page[XIT_STATUS_PAGE_AGC_INDEX]);
    if (rc != XIT_OK) {
        goto release;
    }
    rc = status_page_5b(dev, field3_prefix, sizeof(field3_prefix),
                        &out->status_page[3]);
    if (rc != XIT_OK) {
        goto release;
    }

    /* 4. Page 4 has a three-write selector (59 04 / 88 00 / 87 80) before 69. */
    rc = reg_write_cmd(dev, XIT_REG_TUNER, page4_a, sizeof(page4_a));
    if (rc != XIT_OK) {
        goto release;
    }
    rc = reg_write_cmd(dev, XIT_REG_TUNER, page4_b, sizeof(page4_b));
    if (rc != XIT_OK) {
        goto release;
    }
    rc = reg_write_cmd(dev, XIT_REG_TUNER, page4_c, sizeof(page4_c));
    if (rc != XIT_OK) {
        goto release;
    }
    rc = write_mem_u8(dev, 0x0000F424u, 0x01u);
    if (rc != XIT_OK) {
        goto release;
    }
    rc = reg_write_cmd(dev, XIT_REG_TUNER, page4_sel, sizeof(page4_sel));
    if (rc != XIT_OK) {
        goto release;
    }
    rc = write_mem_u8(dev, 0x0000F424u, 0x00u);
    if (rc != XIT_OK) {
        goto release;
    }
    rc = reg_read_byte(dev, XIT_REG_TUNER, &out->status_page[4]);
    if (rc != XIT_OK) {
        goto release;
    }

release:
    /* 5. Release the window and close the measurement bracket. Always runs
     * once the arm has started, so the device is never left with 0x03cc
     * latched; the first failure is the one returned. */
    {
        int release_rc;

        release_rc =
            reg_write_cmd(dev, XIT_REG_AUX, latch_off, sizeof(latch_off));
        if (rc == XIT_OK) {
            rc = release_rc;
        }
        release_rc =
            reg_write_cmd(dev, XIT_REG_STATUS, bracket_a, sizeof(bracket_a));
        if (rc == XIT_OK) {
            rc = release_rc;
        }
        release_rc = reg_write_cmd(dev, XIT_REG_STATUS, bracket_on,
                                   sizeof(bracket_on));
        if (rc == XIT_OK) {
            rc = release_rc;
        }
    }
    return rc;
}

/* [FIX2B] The shared post-tune acquisition: the vendor's five-frame poll unit
 * at the vendor's ~10 ms cadence for the requested window, stopping only on
 * 0x03. It deliberately does NOT use xit_lock_status_block(): that composition
 * is the 62-frame measurement block the vendor sends only after the first TS
 * data and then about once a second, and issuing its arm on every acquisition
 * poll is what FIX2 did instead of what the watch/capture shows. */
int xit_lock_acquire(struct xit_device *dev,
                     const struct xit_lock_acquire_config *cfg,
                     struct xit_lock_status *out, uint32_t *polls)
{
    uint32_t window_ms;
    uint32_t interval_ms;
    uint32_t max_polls;
    uint32_t count = 0u;
    int rc = XIT_OK;

    if (dev == NULL || out == NULL) {
        return XIT_ERR_ARG;
    }
    window_ms = (cfg != NULL && cfg->window_ms != 0u)
                    ? cfg->window_ms
                    : XIT_LOCK_ACQUIRE_WINDOW_MS;
    interval_ms = (cfg != NULL && cfg->interval_ms != 0u)
                      ? cfg->interval_ms
                      : XIT_LOCK_ACQUIRE_INTERVAL_MS;
    /* The window is the bound; the poll count is its deterministic expression
     * so the core needs no clock. One extra poll covers the immediate first
     * read plus the window's last slot. A caller cap (the runner's
     * --lock-tries) can only shorten the loop. */
    max_polls = (cfg != NULL && cfg->max_polls != 0u)
                    ? cfg->max_polls
                    : window_ms / interval_ms + 1u;
    if (max_polls == 0u) {
        max_polls = 1u;
    }
    (void)memset(out, 0, sizeof(*out));

    for (;;) {
        count++;
        if (dev->last_tune_band == (uint8_t)XIT_BAND_ISDBS) {
            /* [FIX8] The vendor's satellite unit: arm + 3-byte read per poll. */
            rc = xit_lock_poll_sat_page(dev, out->sat_page, &out->lock_state);
            if (rc != XIT_OK) {
                break;
            }
            out->have_sat_page = 1u;
            out->lock_byte = out->sat_page[0];
        } else {
            rc = lock_poll_raw(dev, &out->lock_byte);
            if (rc != XIT_OK) {
                break;
            }
            out->lock_state = xit_lock_state_from_byte(out->lock_byte);
        }
        if (out->lock_state == XIT_LOCKSTATE_LOCKED) {
            break;
        }
        if (count >= max_polls) {
            break;
        }
        (void)xit_device_delay(dev, interval_ms);
    }
    if (polls != NULL) {
        *polls = count;
    }
    return rc;
}
