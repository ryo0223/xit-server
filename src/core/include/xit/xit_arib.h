/* xit_arib.h - [FIX7] ARIB STD-B24 text to UTF-8.
 *
 * ISDB service names, provider names and event titles are ARIB STD-B24
 * character strings, not UTF-8 and not Latin-1. The SDT service_descriptor
 * carries e.g. `1B 7C C6 EC D3 44 2B 46 7C`, which is the eight-bit code:
 *
 *   1B 7C      ESC 0x7C  LS3R: GR <- G3 (Katakana)
 *   C6 EC D3   テ レ ビ   (one-byte ARIB Katakana set)
 *   44 2B      朝         (two-byte JIS X 0208 Kanji, GL)
 *   46 7C      日         (two-byte JIS X 0208 Kanji, GL)
 *
 * Copying those bytes into a char[] and calling the result a string is the
 * FIX6 defect: the bytes are not valid UTF-8, so every UTF-8 consumer either
 * replaces them or rejects the name. This module performs the conversion once,
 * in the core, so every consumer (runner JSON, FFI ABI, server JSON/UI) sees
 * UTF-8.
 *
 * The decoder implements the ARIB STD-B24 eight-bit code (ISO 2022 style):
 *
 *   - G0..G3 character sets with the initial state G0=Kanji, G1=Alphanumeric,
 *     G2=Hiragana, G3=Katakana, GL=G0 and GR=G2;
 *   - designations ESC 0x28/0x29/0x2A/0x2B + 0x42 (alphanumeric) or 0x4A
 *     (Katakana), ESC 0x24 0x42 (Kanji to G0), ESC 0x24 0x39/0x3B (JIS X 0213,
 *     decoded through the JIS X 0208 table, see below);
 *   - locking shifts LS0 (0x0F), LS1 (0x0E), LS2 (ESC 0x6E), LS3 (ESC 0x6F),
 *     LS3R (ESC 0x7C), LS2R (ESC 0x7D), LS1R (ESC 0x7E);
 *   - single shifts SS2 (0x19) and SS3 (0x1D);
 *   - C0/C1 controls are dropped (CR/LF/TAB become a space).
 *
 * The one-byte Hiragana and Katakana sets are the ARIB tables, not JIS X 0201:
 * each is the full 86-code Unicode range, 0xA1 + index ->
 * U+3041/U+30A1 + index, so Katakana 0xC6 is テ, 0xEC is レ, 0xEE is ヮ and
 * 0xF3 is ン. There is no ワ ヲ ン ヴ ヵ ヶ tail after ロ; that is the JIS X
 * 0201 layout.
 *
 * Limitation: the JIS X 0213 designations are decoded through the JIS X 0208
 * table, so a JIS X 0213-only character is dropped. Service names in the
 * terrestrial sample use JIS X 0208 only; a stream that uses 0213-only
 * characters would lose those characters, not corrupt the rest of the name.
 * DRCS (down-loaded character sets) are not implemented and are dropped.
 */
#ifndef XIT_ARIB_H
#define XIT_ARIB_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Converts `len` bytes of ARIB STD-B24 text at `src` to a NUL-terminated
 * UTF-8 string in `dst` (capacity `cap`, including the NUL). Always
 * NUL-terminates when cap != 0. A character that would not fit is dropped
 * whole, never split, so the output is always valid UTF-8. Trailing ASCII
 * spaces are trimmed. Returns the number of bytes written, excluding the NUL.
 *
 * This is a pure function: no allocation, no locale, no global state. */
size_t xit_arib_to_utf8(char *dst, size_t cap, const uint8_t *src, size_t len);

/* [FIX9] Returns 1 when `byte` is an ARIB STD-B24 control that may start a
 * text field: ESC (0x1B), LS1 (0x0E), LS0 (0x0F), SS2 (0x19) or SS3 (0x1D).
 *
 * This exists for the one decision the parser still makes before it calls the
 * decoder: whether a leading byte below 0x20 is a historical DVB encoding
 * selector (pass the bytes through) or the first control of ARIB text (decode
 * it). 0x0E is how a "Kanji-out" name starts, 0x0F is the matching Kanji-in,
 * and 0x19/0x1D are the single shifts. Three live examples:
 *
 *   0E 4D 58 1B 7C C6 EC 31             MXテレ1      (ch20, 23992)
 *   0E 47 1B 7C AC A4 C9                Gガイド       (ch22, 1183)
 *   0E 4E 48 4B 45 0F 25 46 ...          NHKEテレ２東京 (ch26, 1033)
 *
 * Treating those as DVB selectors drops the first control and copies the rest
 * of the ARIB bytes raw, which is the FIX9 defect. */
int xit_arib_is_control(uint8_t byte);

#ifdef __cplusplus
}
#endif

#endif /* XIT_ARIB_H */
