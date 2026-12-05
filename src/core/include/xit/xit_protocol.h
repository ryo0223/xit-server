/* xit_protocol.h - wire constants for the XIT-SQR100 command channel.
 *
 * Authoritative sources: docs/XIT-SQR100-usb-analysis.md sections 2-4, 8, 9;
 * SESSION-DIGEST section 3.2 (response layout); VERIFY-1 section 2 (card channel).
 *
 * The core implements the CAPTURE layout, not the stale table in [A 3.1]:
 *   OUT [len][0x00][cmd][seq][args...][cs_hi][cs_lo]
 *   IN  [len][seq][status][payload...][cs_hi][cs_lo]
 * See docs/IMPLEMENTATION-NOTES.md section 1.
 */
#ifndef XIT_PROTOCOL_H
#define XIT_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Command codes, [A 4]. Every code below was observed in a capture; the comment says
 * what the evidence supports and nothing more. */
#define XIT_CMD_READ_MEM 0x00u   /* XDATA read:  [n][space][addr32]        [A 4.1] */
#define XIT_CMD_WRITE_MEM 0x01u  /* XDATA write: [n][space][addr32][data]  [A 4.2] */
#define XIT_CMD_READ_SP1 0x04u   /* space-1 read: [n][space=1][addr24]     [A 4.3] */
#define XIT_CMD_CTRL22 0x22u     /* one data byte; purpose a hypothesis    [A 4.4] */
#define XIT_CMD_CTRL23 0x23u     /* no data; purpose a hypothesis          [A 4.4] */
#define XIT_CMD_BLOCK_WR 0x29u   /* [03 00 00][flag][addr16][payload]      [A 4.5] */
#define XIT_CMD_REG_READ 0x2au   /* [n][addr16]                            [A 4.6] */
#define XIT_CMD_REG_WRITE 0x2bu  /* [n][addr16][data]                      [A 4.7] */
#define XIT_CMD_CARD_READ 0x33u  /* [n]; card read, opaque payload         [V1 2] */
#define XIT_CMD_CARD_WRITE 0x34u /* [n][data]; card write, opaque          [V1 2] */
#define XIT_CMD_CTRL35 0x35u     /* one data byte; semantics UNKNOWN       [A 4.9] */
#define XIT_CMD_CTRL37 0x37u     /* one data byte; semantics UNKNOWN       [A 4.9] */

/* OUT frame fixed bytes, [A 3.1]. */
#define XIT_OUT_OFF_RESERVED 1u
#define XIT_OUT_OFF_CMD 2u
#define XIT_OUT_OFF_SEQ 3u
#define XIT_OUT_OFF_ARGS 4u
#define XIT_OUT_RESERVED 0x00u

/* IN frame fixed offsets, capture layout [D 3.2], [V1 2.1]. */
#define XIT_IN_OFF_SEQ 1u
#define XIT_IN_OFF_STATUS 2u
#define XIT_IN_OFF_DATA 3u

/* 0x00/0x01 address-space byte: 0x02 in every observed access [A 4.1]. */
#define XIT_MEM_SPACE 0x02u

/* 0x04 space byte: 0x01 in every observed access [A 4.3]. */
#define XIT_SP1_SPACE 0x01u

/* 0x29 fixed header bytes 4..6: 03 00 00 [A 4.5]. */
#define XIT_BLOCK_HDR0 0x03u
#define XIT_BLOCK_HDR1 0x00u
#define XIT_BLOCK_HDR2 0x00u

/* 0x29 flag values seen in the capture: 0x03 = first block of the upload,
 * 0x02 = block index 21 (0x44e1), 0x01 = every other block [A 5.3], [V1A].
 * The meaning of 0x02 is UNKNOWN; it is carried as data only. */
#define XIT_FW_FLAG_FIRST 0x03u
#define XIT_FW_FLAG_MID 0x02u
#define XIT_FW_FLAG_NORMAL 0x01u

/* The only three register windows ever used, [A 4.7], [A 10]. Their internal
 * structure is UNKNOWN and must stay opaque: replay the captured bytes. */
#define XIT_REG_TUNER 0x03C0u  /* tuner / demod,  18-byte terrestrial tune  */
#define XIT_REG_STATUS 0x03C8u /* lock status (1-byte read), poll registers  */
#define XIT_REG_AUX 0x03CCu    /* demod control                              */

/* Band-select registers, [A 9.1]. Only these two differ between the terrestrial and
 * satellite paths; d8b0/d8b1 are 01 in both. */
#define XIT_REG_BAND_MODE 0xD8C3u /* 0x01 = terrestrial, 0x00 = satellite */
#define XIT_REG_BAND_EN 0xD8AFu   /* 0x00 -> 0x01 enables the satellite path */
#define XIT_REG_BAND_0 0xD8B0u
#define XIT_REG_BAND_1 0xD8B1u

/* Lock status byte of a 1-byte read of 0x03c8, [A 8.3]. Wire values only; the
 * semantic enum lives in xit_tune.h. */
#define XIT_LOCK_VAL_ACQUIRING 0x00u
#define XIT_LOCK_VAL_SYNC 0x02u
#define XIT_LOCK_VAL_LOCKED 0x03u
#define XIT_LOCK_VAL_NO_SIGNAL 0x10u

/* Satellite frequency encoding, [A 9.4]:
 *   IF_kHz = RF_kHz - 10678000 ; field = IF_kHz / 4 (integer truncation) */
#define XIT_SAT_IF_OFFSET_KHZ 10678000u
#define XIT_SAT_DIVISOR 4u

/* Terrestrial frequency encoding, [A 8.1]: 24-bit LE kHz at data offset 9 of the
 * 18-byte 0x2b write. Satellite: 24-bit LE at data offset 2 of the 8-byte write. */
#define XIT_TERR_TUNE_LEN 18u
#define XIT_TERR_TUNE_FREQ_OFF 9u
#define XIT_SAT_TUNE_LEN 8u
#define XIT_SAT_TUNE_FREQ_OFF 2u

/* 24-bit wire field limit for both tune encodings. */
#define XIT_TUNE_FIELD_MAX 0xFFFFFFu

#ifdef __cplusplus
}
#endif

#endif /* XIT_PROTOCOL_H */
