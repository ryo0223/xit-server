/* test_arib.c - [FIX7] ARIB STD-B24 -> UTF-8.
 *
 * The vectors are the ch24 sample's actual service name and the escape
 * sequences a broadcaster uses around it, plus the mixed GL/GR case from the
 * sample's EIT text and the failure modes (truncation, unknown designations).
 */
#include "test.h"

#include "xit/xit_arib.h"

#include <string.h>

/* テレビ朝日 */
static const uint8_t ch24_name[] = {
    0x1Bu, 0x7Cu, 0xC6u, 0xECu, 0xD3u, 0x44u, 0x2Bu, 0x46u, 0x7Cu
};
static const uint8_t ch24_utf8[] = {
    0xE3u, 0x83u, 0x86u, 0xE3u, 0x83u, 0xACu, 0xE3u, 0x83u,
    0x93u, 0xE6u, 0x9Cu, 0x9Du, 0xE6u, 0x97u, 0xA5u
};

/* ESC ( B + "NHK BS" */
static const uint8_t ascii_name[] = {
    0x1Bu, 0x28u, 0x42u, 'N', 'H', 'K', ' ', 'B', 'S'
};

/* ESC 0x7C (LS3R: GR <- G3 = Katakana), LS1, '(', テレビ, LS0, 朝日:
 * "(テレビ朝日". The 0x7C is required: the ARIB initial GR set is G2
 * (Hiragana), which is exactly why the ch24 SDT name starts with it. */
static const uint8_t mixed[] = {
    0x1Bu, 0x7Cu, 0x0Eu, 0x28u, 0xC6u, 0xECu, 0xD3u, 0x0Fu, 0x44u, 0x2Bu,
    0x46u, 0x7Cu
};
static const uint8_t mixed_utf8[] = {
    '(', 0xE3u, 0x83u, 0x86u, 0xE3u, 0x83u, 0xACu, 0xE3u, 0x83u, 0x93u,
    0xE6u, 0x9Cu, 0x9Du, 0xE6u, 0x97u, 0xA5u
};

/* ESC 0x7D (LS2R: GR <- G2 = Hiragana) + あ い */
static const uint8_t hiragana[] = {0x1Bu, 0x7Du, 0xA2u, 0xA4u};
static const uint8_t hiragana_utf8[] = {0xE3u, 0x81u, 0x82u, 0xE3u, 0x81u, 0x84u};

/* [NAMEFIX] The live BS-01 names. The 707 and Dpa vectors are the exact wire
 * bytes found in the repo's captured satellite sample
 * (fix10-work/sat-nhkbs.ts, SHA-256 8f67d2e5...): a service_descriptor 0x48
 * body whose name field is
 *   707: 0E 37 30 37 1B 7C C1 E3 F3 CD EB   -> 707チャンネル
 *   Dpa: 0E 44 70 61 1B 7C C0 A6 F3 ED 0F 21 3C C9
 *                                          -> Dpaダウンロード
 * The last one is the interesting encoding: ダ ウ ン ロ are one-byte Katakana
 * (GR, after LS3R), LS0 (0x0F) puts Kanji in GL for the JIS X 0208 ー
 * (0x21 0x3C) while GR stays Katakana for ド (0xC9).
 *
 * The old "77 contiguous + JIS X 0201 tail" table decoded 0xEF as ヲ and
 * 0xF3 as ヶ, exactly the store's MXヲヶセグ1 / 707チャヶネル /
 * Dpaダウヶロード. The MX vector is synthesised (the brief records no
 * captured bytes for the ch20 name): LS1, "MX", LS3R, ワ ン セ グ, LS1, "1". */
static const uint8_t namefix_mx_wanseg[] = {
    0x0Eu, 'M', 'X', 0x1Bu, 0x7Cu, 0xEFu, 0xF3u, 0xBBu, 0xB0u, 0x0Eu, '1'
};
static const uint8_t namefix_707[] = {
    0x0Eu, '7', '0', '7', 0x1Bu, 0x7Cu, 0xC1u, 0xE3u, 0xF3u, 0xCDu, 0xEBu
};
static const uint8_t namefix_dpa[] = {
    0x0Eu, 'D', 'p', 'a', 0x1Bu, 0x7Cu, 0xC0u, 0xA6u, 0xF3u, 0xEDu,
    0x0Fu, 0x21u, 0x3Cu, 0xC9u
};
static const uint8_t namefix_fuji[] = {
    0x1Bu, 0x7Cu, 0xD5u, 0xB8u, 0xC6u, 0xECu, 0xD3u
};
static const uint8_t namefix_nhk_data[] = {
    0x0Eu, 'N', 'H', 'K', 0x1Bu, 0x7Cu, 0xC7u, 0x0Fu, 0x21u, 0x3Cu,
    0xBFu, 0x0Eu, '1'
};

/* [FIX9] ch20 (TOKYO MX mux), services 23992/23993. The name starts with LS1
 * (Kanji-out), so the ASCII "MX" is in G1, then ESC 0x7C (LS3R) puts the
 * Katakana set in GR: C6 EC are テ レ, and the trailing digit is G1 again.
 * `0E 4D 58 1B 7C C6 EC 31` -> "MXテレ1". */
static const uint8_t mx1_name[] = {
    0x0Eu, 0x4Du, 0x58u, 0x1Bu, 0x7Cu, 0xC6u, 0xECu, '1'
};
static const uint8_t mx1_utf8[] = {
    'M', 'X', 0xE3u, 0x83u, 0x86u, 0xE3u, 0x83u, 0xACu, '1'
};
static const uint8_t mx2_name[] = {
    0x0Eu, 0x4Du, 0x58u, 0x1Bu, 0x7Cu, 0xC6u, 0xECu, '2'
};
static const uint8_t mx2_utf8[] = {
    'M', 'X', 0xE3u, 0x83u, 0x86u, 0xE3u, 0x83u, 0xACu, '2'
};

/* [FIX9] ch22 (TBS mux), service 1183: LS1, "G", LS3R, ガ イ ド.
 * `0E 47 1B 7C AC A4 C9` -> "Gガイド". */
static const uint8_t gguide_name[] = {
    0x0Eu, 0x47u, 0x1Bu, 0x7Cu, 0xACu, 0xA4u, 0xC9u
};
static const uint8_t gguide_utf8[] = {
    'G', 0xE3u, 0x82u, 0xACu, 0xE3u, 0x82u, 0xA4u, 0xE3u, 0x83u, 0x89u
};

/* [FIX9] ch26 (NHK Eテレ mux), services 1033/1034: LS1, "NHKE", LS0, then
 * JIS X 0208 in G0. `0E 4E 48 4B 45 0F 25 46 25 6C 23 32 45 6C 35 7E`
 * -> "NHKEテレ２東京" (the ２ is the full-width JIS cell, 0x23 0x32). */
static const uint8_t nhke2_name[] = {
    0x0Eu, 0x4Eu, 0x48u, 0x4Bu, 0x45u, 0x0Fu, 0x25u, 0x46u,
    0x25u, 0x6Cu, 0x23u, 0x32u, 0x45u, 0x6Cu, 0x35u, 0x7Eu
};
static const uint8_t nhke2_utf8[] = {
    'N', 'H', 'K', 'E', 0xE3u, 0x83u, 0x86u, 0xE3u, 0x83u, 0xACu,
    0xEFu, 0xBCu, 0x92u, 0xE6u, 0x9Du, 0xB1u, 0xE4u, 0xBAu, 0xACu
};
static const uint8_t nhke3_name[] = {
    0x0Eu, 0x4Eu, 0x48u, 0x4Bu, 0x45u, 0x0Fu, 0x25u, 0x46u,
    0x25u, 0x6Cu, 0x23u, 0x33u, 0x45u, 0x6Cu, 0x35u, 0x7Eu
};
static const uint8_t nhke3_utf8[] = {
    'N', 'H', 'K', 'E', 0xE3u, 0x83u, 0x86u, 0xE3u, 0x83u, 0xACu,
    0xEFu, 0xBCu, 0x93u, 0xE6u, 0x9Du, 0xB1u, 0xE4u, 0xBAu, 0xACu
};

static void arib_decodes_the_ch24_service_name(void)
{
    char out[64];

    (void)xit_arib_to_utf8(out, sizeof(out), ch24_name, sizeof(ch24_name));
    XIT_CHECK_MEM(out, ch24_utf8, sizeof(ch24_utf8));
    XIT_CHECK_INT(out[sizeof(ch24_utf8)], '\0');
}

static void arib_decodes_a_designated_ascii_string(void)
{
    char out[64];

    (void)xit_arib_to_utf8(out, sizeof(out), ascii_name, sizeof(ascii_name));
    XIT_CHECK_STR(out, "NHK BS");
}

static void arib_decodes_mixed_gl_gr_text(void)
{
    char out[64];

    (void)xit_arib_to_utf8(out, sizeof(out), mixed, sizeof(mixed));
    XIT_CHECK_MEM(out, mixed_utf8, sizeof(mixed_utf8));
}

static void arib_decodes_hiragana_after_ls2r(void)
{
    char out[64];

    (void)xit_arib_to_utf8(out, sizeof(out), hiragana, sizeof(hiragana));
    XIT_CHECK_MEM(out, hiragana_utf8, sizeof(hiragana_utf8));
}

/* [FIX9] The three live-scan cases. The decoder already implemented LS1/LS0
 * and LS3R; these vectors pin that a leading LS1 is decoded, not dropped. */
static void arib_decodes_kanji_out_names(void)
{
    char out[64];

    (void)xit_arib_to_utf8(out, sizeof(out), mx1_name, sizeof(mx1_name));
    XIT_CHECK_MEM(out, mx1_utf8, sizeof(mx1_utf8));
    XIT_CHECK_INT(out[sizeof(mx1_utf8)], '\0');

    (void)xit_arib_to_utf8(out, sizeof(out), mx2_name, sizeof(mx2_name));
    XIT_CHECK_MEM(out, mx2_utf8, sizeof(mx2_utf8));
    XIT_CHECK_INT(out[sizeof(mx2_utf8)], '\0');

    (void)xit_arib_to_utf8(out, sizeof(out), gguide_name,
                           sizeof(gguide_name));
    XIT_CHECK_MEM(out, gguide_utf8, sizeof(gguide_utf8));
    XIT_CHECK_INT(out[sizeof(gguide_utf8)], '\0');
}

static void arib_decodes_kanji_out_then_kanji_in_names(void)
{
    char out[64];

    (void)xit_arib_to_utf8(out, sizeof(out), nhke2_name, sizeof(nhke2_name));
    XIT_CHECK_MEM(out, nhke2_utf8, sizeof(nhke2_utf8));
    XIT_CHECK_INT(out[sizeof(nhke2_utf8)], '\0');

    (void)xit_arib_to_utf8(out, sizeof(out), nhke3_name, sizeof(nhke3_name));
    XIT_CHECK_MEM(out, nhke3_utf8, sizeof(nhke3_utf8));
    XIT_CHECK_INT(out[sizeof(nhke3_utf8)], '\0');
}

/* [FIX9] The gate's contract: these bytes start ARIB text; a DVB selector
 * such as 0x01 and an ordinary ASCII byte do not. */
static void arib_classifies_text_start_controls(void)
{
    XIT_CHECK(xit_arib_is_control(0x1Bu));
    XIT_CHECK(xit_arib_is_control(0x0Eu));
    XIT_CHECK(xit_arib_is_control(0x0Fu));
    XIT_CHECK(xit_arib_is_control(0x19u));
    XIT_CHECK(xit_arib_is_control(0x1Du));
    XIT_CHECK(!xit_arib_is_control(0x01u));
    XIT_CHECK(!xit_arib_is_control(0x20u));
}

static void arib_trims_trailing_spaces(void)
{
    static const uint8_t text[] = {
        0x1Bu, 0x28u, 0x42u, 'A', 'B', ' ', ' ', ' '
    };
    char out[64];

    (void)xit_arib_to_utf8(out, sizeof(out), text, sizeof(text));
    XIT_CHECK_STR(out, "AB");
}

static void arib_never_splits_a_character(void)
{
    /* テレビ朝日 needs 15 bytes + NUL; a 10-byte buffer holds テレビ (9)
     * and must not leave half of ビ in the buffer. */
    char out[10];

    (void)xit_arib_to_utf8(out, sizeof(out), ch24_name, sizeof(ch24_name));
    XIT_CHECK_INT(strlen(out), 9u);
    XIT_CHECK_MEM(out, ch24_utf8, 9u);
    XIT_CHECK_INT(out[9], '\0');
}

static void arib_drops_an_unassigned_kanji_cell(void)
{
    /* ESC ( B 'A', ESC $ B, JIS 0x222F (unassigned), ESC ( B 'B'.
     * The unassigned cell must not become a NUL inside the name. */
    static const uint8_t text[] = {
        0x1Bu, 0x28u, 0x42u, 'A', 0x1Bu, 0x24u, 0x42u, 0x22u, 0x2Fu,
        0x1Bu, 0x28u, 0x42u, 'B'
    };
    char out[16];

    (void)xit_arib_to_utf8(out, sizeof(out), text, sizeof(text));
    XIT_CHECK_STR(out, "AB");
}

static void arib_handles_empty_and_unknown_input(void)
{
    static const uint8_t junk[] = {0x1Bu, 0x99u, 0x1Bu, 0x28u, 0x99u, 0x00u};
    char out[16];

    XIT_CHECK_INT(xit_arib_to_utf8(out, sizeof(out), NULL, 0u), 0u);
    XIT_CHECK_INT(xit_arib_to_utf8(out, sizeof(out), ch24_name, 0u), 0u);
    XIT_CHECK_INT(xit_arib_to_utf8(out, 0u, ch24_name, sizeof(ch24_name)), 0u);
    (void)xit_arib_to_utf8(out, sizeof(out), junk, sizeof(junk));
    XIT_CHECK_INT(strlen(out), 0u);
}

/* [NAMEFIX] The five stored strings the live store must show. The first three
 * are the ones the old tail table corrupted; the last two were already right
 * and must not regress. */
static void arib_decodes_the_live_store_names(void)
{
    char out[64];

    (void)xit_arib_to_utf8(out, sizeof(out), namefix_mx_wanseg,
                           sizeof(namefix_mx_wanseg));
    XIT_CHECK_STR(out, "MXワンセグ1");

    (void)xit_arib_to_utf8(out, sizeof(out), namefix_707,
                           sizeof(namefix_707));
    XIT_CHECK_STR(out, "707チャンネル");

    (void)xit_arib_to_utf8(out, sizeof(out), namefix_dpa,
                           sizeof(namefix_dpa));
    XIT_CHECK_STR(out, "Dpaダウンロード");

    (void)xit_arib_to_utf8(out, sizeof(out), namefix_fuji,
                           sizeof(namefix_fuji));
    XIT_CHECK_STR(out, "フジテレビ");

    (void)xit_arib_to_utf8(out, sizeof(out), namefix_nhk_data,
                           sizeof(namefix_nhk_data));
    XIT_CHECK_STR(out, "NHKデータ1");
}

/* [NAMEFIX] The ARIB one-byte Katakana set is the full 86-code Unicode range:
 * 0xA1 + index -> U+30A1 + index, ァ ア ィ ... ヮ ヰ ヱ ヲ ン ヴ ヵ ヶ. A sweep
 * pins every code, so no off-by-one or tail drift can return: code 0xEE is
 * ヮ (not ワ), 0xEF is ワ, 0xF2 is ヲ, 0xF3 is ン and 0xF4..0xF6 are ヴ ヵ ヶ
 * rather than dropped. 0xF7 is outside the set and is dropped. */
static void arib_decodes_the_full_katakana_set(void)
{
    uint8_t text[2u + 86u];
    char out[2u + 86u * 3u + 1u];
    size_t i;

    text[0] = 0x1Bu;
    text[1] = 0x7Cu;
    for (i = 0u; i < 86u; i++) {
        text[2u + i] = (uint8_t)(0xA1u + i);
    }
    (void)memset(out, 0, sizeof(out));
    XIT_CHECK_INT(xit_arib_to_utf8(out, sizeof(out), text, sizeof(text)),
                  86u * 3u);
    for (i = 0u; i < 86u; i++) {
        uint32_t cp = 0x30A1u + (uint32_t)i;
        uint8_t want[3];

        want[0] = (uint8_t)(0xE0u | (cp >> 12));
        want[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        want[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        XIT_CHECK_MEM(out + 3u * i, want, sizeof(want));
    }
    XIT_CHECK_INT(out[86u * 3u], '\0');

    /* 0xFF is past the 94-cell set: dropped, and the next character still decodes. */
    {
        static const uint8_t past_end[] = {0x1Bu, 0x7Cu, 0xFFu, 0xA1u};
        static const uint8_t past_end_utf8[] = {0xE3u, 0x82u, 0xA1u};

        (void)xit_arib_to_utf8(out, sizeof(out), past_end, sizeof(past_end));
        XIT_CHECK_MEM(out, past_end_utf8, sizeof(past_end_utf8));
        XIT_CHECK_INT(out[sizeof(past_end_utf8)], '\0');
    }
}

static void arib_decodes_kana_punctuation_tail(void)
{
    /* 0xF7..0xFE in Katakana (LS3R) and Hiragana (LS2R):
     * ヽ ヾ ー 。 「 」 、 ・  and  ゝ ゞ ー 。 「 」 、 ・ */
    static const uint8_t kata[] = {
        0x1Bu, 0x7Cu, 0xF7u, 0xF8u, 0xF9u, 0xFAu, 0xFBu, 0xFCu, 0xFDu, 0xFEu
    };
    static const uint8_t hira[] = {
        0x1Bu, 0x7Du, 0xF7u, 0xF8u, 0xF9u, 0xFAu, 0xFBu, 0xFCu, 0xFDu, 0xFEu
    };
    char out[64];

    (void)xit_arib_to_utf8(out, sizeof(out), kata, sizeof(kata));
    XIT_CHECK_STR(out, "\xE3\x83\xBD\xE3\x83\xBE\xE3\x83\xBC\xE3\x80\x82"
                       "\xE3\x80\x8C\xE3\x80\x8D\xE3\x80\x81\xE3\x83\xBB");

    (void)xit_arib_to_utf8(out, sizeof(out), hira, sizeof(hira));
    XIT_CHECK_STR(out, "\xE3\x82\x9D\xE3\x82\x9E\xE3\x83\xBC\xE3\x80\x82"
                       "\xE3\x80\x8C\xE3\x80\x8D\xE3\x80\x81\xE3\x83\xBB");
}

static void arib_decodes_ss2_ss3_and_ls2_ls3_into_gl(void)
{
    /* SS2 (0x19) invokes G2 (Hiragana) into GL (0x21..0x7E) for one char:
     * 0x19 0x48 = と (0x48 + 0x80 = 0xC8), then GL returns to G0 (Kanji). */
    static const uint8_t ss2_vec[] = {0x19u, 0x48u, 0x35u, 0x7Eu}; /* と京 */
    /* SS3 (0x1D) invokes G3 (Katakana) into GL for one char:
     * 0x1D 0x22 = ア (0x22 + 0x80 = 0xA2), then GL returns to G0. */
    static const uint8_t ss3_vec[] = {0x1Du, 0x22u, 0x35u, 0x7Eu}; /* ア京 */
    /* LS2 (ESC n) invokes G2 into GL, LS3 (ESC o) invokes G3 into GL,
     * LS0 (0x0F) returns GL to G0. */
    static const uint8_t ls2_ls3[] = {
        0x1Bu, 0x6Eu, 0x22u, 0x1Bu, 0x6Fu, 0x22u, 0x0Fu, 0x35u, 0x7Eu
    }; /* あア京 */
    char out[64];

    (void)xit_arib_to_utf8(out, sizeof(out), ss2_vec, sizeof(ss2_vec));
    XIT_CHECK_STR(out, "\xE3\x81\xA8\xE4\xBA\xAC");

    (void)xit_arib_to_utf8(out, sizeof(out), ss3_vec, sizeof(ss3_vec));
    XIT_CHECK_STR(out, "\xE3\x82\xA2\xE4\xBA\xAC");

    (void)xit_arib_to_utf8(out, sizeof(out), ls2_ls3, sizeof(ls2_ls3));
    XIT_CHECK_STR(out, "\xE3\x81\x82\xE3\x82\xA2\xE4\xBA\xAC");
}

static void arib_consumes_csi_and_4byte_designations_cleanly(void)
{
    /* CSI with ';1;2 V' parameters + SZX (0x8B 0x40) + COL (0x90 0x20 0x41):
     * all consumed cleanly with zero leaked ASCII. */
    static const uint8_t csi_vec[] = {
        0x1Bu, 0x28u, 0x42u, 'A',
        0x9Bu, 0x31u, 0x3Bu, 0x32u, 0x20u, 0x56u,
        0x8Bu, 0x40u, 0x90u, 0x20u, 0x41u,
        'B'
    };
    char out[64];

    (void)xit_arib_to_utf8(out, sizeof(out), csi_vec, sizeof(csi_vec));
    XIT_CHECK_STR(out, "AB");
}

static void arib_decodes_captured_ntv_eit_vectors(void)
{
    /* Captured from ntv-kewpie.eit.ts (sid 1040, ev 11280 / 11352 / 11283 / 11276). */
    static const uint8_t ev11280[] = {
        0x1Bu, 0x7Cu, 0xADu, 0xE6u, 0x21u, 0x3Cu, 0xD4u, 0x21u, 0x3Cu, 0x23u,
        0x33u, 0x4Au, 0x2Cu, 0xAFu, 0xC3u, 0xADu, 0xF3u, 0xB0u, 0x1Bu, 0x24u,
        0x29u, 0x3Bu, 0x0Eu, 0x7Au, 0x5Cu, 0x7Au, 0x56u, 0x0Fu, 0x4Eu, 0x24u,
        0x30u, 0x72u, 0x24u, 0x48u, 0x37u, 0x5Cu, 0xB9u, 0xDAu, 0xA2u, 0xEAu,
        0xD6u, 0x1Bu, 0x7Du, 0xCEu, 0xB4u, 0xDEu, 0xDFu, 0xBDu, 0x3Cu, 0x51u
    };
    static const uint8_t ev11352[] = {
        0x25u, 0x2Au, 0x25u, 0x49u, 0xBCu, 0xD2u, 0x1Bu, 0x24u, 0x2Au, 0x3Bu,
        0x19u, 0x7Au, 0x56u, 0x3Bu, 0x33u, 0x37u, 0x41u, 0x25u, 0x6Du, 0x25u,
        0x31u, 0x0Eu, 0x50u, 0x61u, 0x72u, 0x74u, 0x33u
    };
    static const uint8_t ev11283[] = {
        0x1Bu, 0x7Eu, 0xE5u, 0xF6u, 0xE5u, 0xF2u, 0xF9u, 0xAEu, 0x1Bu, 0x24u,
        0x2Bu, 0x3Bu, 0x1Du, 0x7Au, 0x56u, 0x20u, 0x31u, 0x2Bu, 0x49u, 0x77u,
        0x36u, 0x2Fu, 0x1Bu, 0x7Du, 0xDEu, 0xEAu, 0x4Du, 0x6Bu, 0x31u, 0x2Bu,
        0xE2u, 0x43u, 0x6Du, 0x30u, 0x55u, 0x89u, 0x20u, 0x8Au, 0x4Fu, 0x22u,
        0x35u, 0x59u, 0x38u, 0x65u, 0xCFu, 0x39u, 0x53u, 0xECu, 0xBFu, 0x45u,
        0x37u, 0x35u, 0x24u, 0xCBu
    };
    static const uint8_t ev11276[] = {
        0x1Bu, 0x7Eu, 0xC4u, 0xE1u, 0xF9u, 0xC4u, 0xE1u, 0xF9u, 0xAEu, 0x21u,
        0x5Au, 0x1Bu, 0x7Cu, 0xA4u, 0xF3u, 0xB3u, 0x24u, 0x4Eu, 0x42u, 0x67u,
        0x37u, 0x32u, 0x20u, 0x45u, 0x6Cu, 0x35u, 0x7Eu, 0x36u, 0x61u, 0x39u,
        0x59u, 0x24u, 0x47u, 0x1Bu, 0x7Eu, 0x89u, 0xB4u, 0xB5u, 0xB0u, 0xB0u,
        0x8Au, 0x31u, 0x29u, 0x44u, 0x36u, 0x22u, 0x26u, 0x4Au, 0x21u, 0x45u,
        0x67u, 0x20u, 0xB1u, 0xB2u, 0x3Au, 0x50u, 0x39u, 0x54u, 0x4Au, 0x7Du,
        0x49u, 0x54u, 0x4Cu, 0x40u, 0x21u, 0x5Bu, 0x1Bu, 0x24u, 0x3Bu, 0x0Fu,
        0x7Au, 0x56u
    };
    char out[256];

    (void)xit_arib_to_utf8(out, sizeof(out), ev11280, sizeof(ev11280));
    XIT_CHECK_STR(out, "キユーピー３分クッキング[解][字]里芋と鶏スペアリブのごまみそ煮");

    (void)xit_arib_to_utf8(out, sizeof(out), ev11352, sizeof(ev11352));
    XIT_CHECK_STR(out, "オドぜひ[字]山形ロケPart3");

    (void)xit_arib_to_utf8(out, sizeof(out), ev11283, sizeof(ev11283));
    XIT_CHECK_STR(out, "every.[字] 雨風強まり雷雨も注意 連休後は荒れた天気に");

    (void)xit_arib_to_utf8(out, sizeof(out), ev11276, sizeof(ev11276));
    XIT_CHECK_STR(out, "DayDay.【インコの大群 東京近郊で4500羽超▽福島 12歳行方不明】[字]");
}

TEST_MAIN_BEGIN()
    RUN(arib_decodes_the_ch24_service_name);
    RUN(arib_decodes_a_designated_ascii_string);
    RUN(arib_decodes_mixed_gl_gr_text);
    RUN(arib_decodes_hiragana_after_ls2r);
    RUN(arib_decodes_kanji_out_names);
    RUN(arib_decodes_kanji_out_then_kanji_in_names);
    RUN(arib_classifies_text_start_controls);
    RUN(arib_trims_trailing_spaces);
    RUN(arib_never_splits_a_character);
    RUN(arib_drops_an_unassigned_kanji_cell);
    RUN(arib_handles_empty_and_unknown_input);
    RUN(arib_decodes_the_live_store_names);
    RUN(arib_decodes_the_full_katakana_set);
    RUN(arib_decodes_kana_punctuation_tail);
    RUN(arib_decodes_ss2_ss3_and_ls2_ls3_into_gl);
    RUN(arib_consumes_csi_and_4byte_designations_cleanly);
    RUN(arib_decodes_captured_ntv_eit_vectors);
TEST_MAIN_END()
