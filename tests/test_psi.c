/* test_psi.c - [FIX5] the PAT/PMT/SDT/EIT collector.
 *
 * The packets here are built by the test itself (not by the fake backend), so
 * the parser is checked against an independently assembled multiplex: PAT with
 * two programmes, one PMT, an SDT with two services (names, provider) and EIT
 * present/following sections with short-event titles. The second half drives
 * the fake backend's generated PSI multiplex through the real stream path, so
 * the 0x17 -> 0x47 repair and the packet alignment are exercised too.
 */
#include "test.h"

#include "xit/xit_psi.h"
#include "xit/xit_stream.h"
#include "xit_fake.h"

#include <stdio.h>
#include <string.h>

#define PSI_PACKET 188u

static void put16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
}

/* Appends an MPEG-2 PSI CRC (poly 0x04C11DB7, init 0xFFFFFFFF). */
static void put_crc(uint8_t *p, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    int bit;

    for (i = 0u; i < len; i++) {
        crc ^= (uint32_t)p[i] << 24;
        for (bit = 0; bit < 8; bit++) {
            crc = ((crc & 0x80000000u) != 0u) ? ((crc << 1) ^ 0x04C11DB7u)
                                              : (crc << 1);
        }
    }
    p[len] = (uint8_t)(crc >> 24);
    p[len + 1u] = (uint8_t)(crc >> 16);
    p[len + 2u] = (uint8_t)(crc >> 8);
    p[len + 3u] = (uint8_t)crc;
}

/* [FIX7] SI text is ARIB STD-B24. Designate the alphanumeric set to G0 with
 * ESC ( B before the ASCII bytes, exactly as a broadcaster does; the parser
 * decodes ARIB, so a bare ASCII byte would be read as the Kanji set. */
static const uint8_t arib_alnum[3] = {0x1Bu, 0x28u, 0x42u};

/* Writes the ARIB designation followed by `text`; returns the byte count. */
static size_t put_arib_text(uint8_t *out, const char *text)
{
    size_t len = strlen(text);
    size_t i;

    (void)memcpy(out, arib_alnum, sizeof(arib_alnum));
    for (i = 0u; i < len; i++) {
        out[sizeof(arib_alnum) + i] = (uint8_t)text[i];
    }
    return sizeof(arib_alnum) + len;
}

/* Frames `body` as a section: table_id, 0xB0|len, len, body, CRC. */
static size_t make_section(uint8_t *out, uint8_t table_id, const uint8_t *body,
                           size_t body_len)
{
    size_t section_length = body_len + 4u;

    out[0] = table_id;
    out[1] = (uint8_t)(0xB0u | ((section_length >> 8) & 0x0Fu));
    out[2] = (uint8_t)(section_length & 0xFFu);
    (void)memcpy(&out[3], body, body_len);
    put_crc(out, 3u + body_len);
    return 3u + section_length;
}

/* Wraps `section` in one packet with PUSI and pointer_field 0. */
static void make_packet(uint8_t *packet, uint16_t pid, const uint8_t *section,
                        size_t section_len)
{
    (void)memset(packet, 0xFF, PSI_PACKET);
    packet[0] = 0x47u;
    packet[1] = (uint8_t)(0x40u | ((pid >> 8) & 0x1Fu));
    packet[2] = (uint8_t)(pid & 0xFFu);
    packet[3] = 0x10u;
    packet[4] = 0x00u;
    (void)memcpy(&packet[5], section, section_len);
}

static size_t build_pat(uint8_t *section, uint16_t tsid)
{
    uint8_t body[32];
    size_t n = 0u;

    put16(&body[n], tsid);
    n += 2u;
    body[n++] = 0xC1u;
    body[n++] = 0x00u;
    body[n++] = 0x00u;
    put16(&body[n], 0x0400u);
    n += 2u;
    put16(&body[n], 0xE100u); /* PMT PID 0x0100 */
    n += 2u;
    put16(&body[n], 0x0401u);
    n += 2u;
    put16(&body[n], 0xE101u); /* PMT PID 0x0101 */
    n += 2u;
    return make_section(section, 0x00u, body, n);
}

static size_t build_pmt_with_audio(uint8_t *section, uint16_t program,
                                   int with_audio)
{
    uint8_t body[32];
    size_t n = 0u;

    put16(&body[n], program);
    n += 2u;
    body[n++] = 0xC1u;
    body[n++] = 0x00u;
    body[n++] = 0x00u;
    put16(&body[n], 0xE101u); /* PCR PID */
    n += 2u;
    put16(&body[n], 0xF000u); /* program_info_length 0 */
    n += 2u;
    /* [ENRICH] The main video ES: MPEG-2, PID 0x0111. */
    body[n++] = 0x02u;
    put16(&body[n], 0xE111u);
    n += 2u;
    put16(&body[n], 0xF000u); /* ES_info_length 0 */
    n += 2u;
    if (with_audio != 0) {
        /* [LATCHFIX] The first audio ES: AAC ADTS, PID 0x0112. */
        body[n++] = 0x0Fu;
        put16(&body[n], 0xE112u);
        n += 2u;
        put16(&body[n], 0xF000u); /* ES_info_length 0 */
        n += 2u;
    }
    return make_section(section, 0x02u, body, n);
}

static size_t build_pmt(uint8_t *section, uint16_t program)
{
    return build_pmt_with_audio(section, program, 1);
}

static size_t build_sdt(uint8_t *section, uint16_t tsid, uint16_t network,
                        const char *const *names, const char *provider,
                        size_t count)
{
    uint8_t body[512];
    size_t n = 0u;
    size_t i;

    put16(&body[n], tsid);
    n += 2u;
    body[n++] = 0xC1u;
    body[n++] = 0x00u;
    body[n++] = 0x00u;
    put16(&body[n], network);
    n += 2u;
    body[n++] = 0xFFu;
    for (i = 0u; i < count; i++) {
        size_t name_len = sizeof(arib_alnum) + strlen(names[i]);
        size_t provider_len = sizeof(arib_alnum) + strlen(provider);
        size_t descriptor_len = 3u + provider_len + name_len;

        put16(&body[n], (uint16_t)(0x0400u + i));
        n += 2u;
        body[n++] = 0xFCu; /* reserved + EIT flags, both clear */
        put16(&body[n], (uint16_t)(0xF000u | (descriptor_len + 2u)));
        n += 2u;
        body[n++] = 0x48u;
        body[n++] = (uint8_t)descriptor_len;
        body[n++] = 0x01u;
        body[n++] = (uint8_t)provider_len;
        n += put_arib_text(&body[n], provider);
        body[n++] = (uint8_t)name_len;
        n += put_arib_text(&body[n], names[i]);
    }
    return make_section(section, 0x42u, body, n);
}

/* [FIX9] SDT with raw ARIB name bytes (no added designation): the names start
 * with LS1 (0x0E) and may return to Kanji with LS0 (0x0F), so the parser must
 * hand the whole sequence to the decoder instead of treating the leading
 * control as a DVB selector. */
static size_t build_sdt_raw(uint8_t *section, uint16_t tsid, uint16_t network,
                            const uint8_t *const *names,
                            const size_t *name_lens, size_t count)
{
    uint8_t body[512];
    size_t n = 0u;
    size_t i;

    put16(&body[n], tsid);
    n += 2u;
    body[n++] = 0xC1u;
    body[n++] = 0x00u;
    body[n++] = 0x00u;
    put16(&body[n], network);
    n += 2u;
    body[n++] = 0xFFu;
    for (i = 0u; i < count; i++) {
        size_t name_len = name_lens[i];
        size_t descriptor_len = 3u + name_len;

        put16(&body[n], (uint16_t)(0x0400u + i));
        n += 2u;
        body[n++] = 0xFCu; /* reserved + EIT flags, both clear */
        put16(&body[n], (uint16_t)(0xF000u | (descriptor_len + 2u)));
        n += 2u;
        body[n++] = 0x48u;
        body[n++] = (uint8_t)descriptor_len;
        body[n++] = 0x01u;
        body[n++] = 0x00u; /* empty provider */
        body[n++] = (uint8_t)name_len;
        (void)memcpy(&body[n], names[i], name_len);
        n += name_len;
    }
    return make_section(section, 0x42u, body, n);
}

static size_t build_eit(uint8_t *section, uint16_t tsid, uint16_t service,
                        uint16_t event, uint8_t hour, const char *title,
                        const char *desc)
{
    uint8_t body[256];
    size_t n = 0u;
    size_t title_len = sizeof(arib_alnum) + strlen(title);
    size_t desc_len = sizeof(arib_alnum) + strlen(desc);
    size_t descriptor_len = 3u + 1u + title_len + 1u + desc_len;

    put16(&body[n], service);
    n += 2u;
    body[n++] = 0xC1u;
    body[n++] = 0x00u;
    body[n++] = 0x00u;
    put16(&body[n], tsid);
    n += 2u;
    put16(&body[n], 0x0001u); /* original_network_id */
    n += 2u;
    body[n++] = 0x00u;
    body[n++] = 0x4Eu;
    put16(&body[n], event);
    n += 2u;
    /* [ENRICH] MJD 61357, `hour`:55:00 JST, duration 03:05:00. */
    body[n++] = 0xEFu;
    body[n++] = 0xADu;
    body[n++] = hour;
    body[n++] = 0x55u;
    body[n++] = 0x00u;
    body[n++] = 0x03u;
    body[n++] = 0x05u;
    body[n++] = 0x00u;
    put16(&body[n], (uint16_t)(0xF000u | (descriptor_len + 2u)));
    n += 2u;
    body[n++] = 0x4Du;
    body[n++] = (uint8_t)descriptor_len;
    body[n++] = 'j';
    body[n++] = 'p';
    body[n++] = 'n';
    body[n++] = (uint8_t)title_len;
    n += put_arib_text(&body[n], title);
    body[n++] = (uint8_t)desc_len;
    n += put_arib_text(&body[n], desc);
    return make_section(section, 0x4Eu, body, n);
}

/* --- the parser ------------------------------------------------------------ */

static void parser_collects_pat_pmt_sdt_eit(void)
{
    static const char *const names[2] = {"NHK BS", "BS Nippon"};
    struct xit_psi psi;
    uint8_t packet[PSI_PACKET];
    uint8_t section[512];
    size_t len;

    xit_psi_init(&psi);
    len = build_pat(section, 0x4011u);
    make_packet(packet, 0x0000u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK(!xit_psi_complete(&psi));
    XIT_CHECK_INT(xit_psi_result(&psi)->have_pat, 1u);
    XIT_CHECK_INT(xit_psi_result(&psi)->tsid, 0x4011u);

    len = build_pmt(section, 0x0400u);
    make_packet(packet, 0x0100u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(xit_psi_result(&psi)->have_pmt, 1u);
    XIT_CHECK_INT(xit_psi_result(&psi)->program_count, 2u);
    XIT_CHECK_INT(xit_psi_result(&psi)->program_pmt_pids[0], 0x0100u);
    /* [ENRICH] The PMT records the main video PID without inventing a service:
     * the SDT still owns service existence. */
    XIT_CHECK_INT(xit_psi_result(&psi)->program_video_pids[0], 0x0111u);
    /* [LATCHFIX] The same PMT names the first audio PID. */
    XIT_CHECK_INT(xit_psi_result(&psi)->program_audio_pids[0], 0x0112u);
    XIT_CHECK(xit_psi_find_service(&psi, 0x0400u) == NULL);
    XIT_CHECK(!xit_psi_complete(&psi));

    len = build_sdt(section, 0x4011u, 0x0001u, names, "NHK", 2u);
    make_packet(packet, 0x0011u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK(xit_psi_complete(&psi));
    XIT_CHECK_INT(xit_psi_result(&psi)->have_sdt, 1u);
    XIT_CHECK_INT(xit_psi_result(&psi)->network_id, 0x0001u);
    XIT_CHECK_INT(xit_psi_result(&psi)->service_count, 2u);
    /* [ENRICH] The service created by the SDT picks up the PAT/PMT facts. */
    XIT_CHECK_INT(xit_psi_result(&psi)->services[0].video_pid, 0x0111u);
    XIT_CHECK_INT(xit_psi_result(&psi)->services[0].audio_pid, 0x0112u);
    XIT_CHECK_INT(xit_psi_result(&psi)->services[0].pmt_pid, 0x0100u);
    XIT_CHECK_STR(xit_psi_result(&psi)->services[0].service_name, "NHK BS");
    XIT_CHECK_STR(xit_psi_result(&psi)->services[0].provider_name, "NHK");
    XIT_CHECK_INT(xit_psi_result(&psi)->services[0].service_id, 0x0400u);
    XIT_CHECK_STR(xit_psi_result(&psi)->services[1].service_name,
                  "BS Nippon");
    XIT_CHECK(xit_psi_find_service(&psi, 0x0401u) != NULL);
    XIT_CHECK(xit_psi_find_service(&psi, 0x0999u) == NULL);
    XIT_CHECK_STR(xit_psi_result(&psi)->services[0].now_title, "");

    len = build_eit(section, 0x4011u, 0x0400u, 0x0001u, 0x04u,
                    "NHK News 7", "The day's headlines.");
    make_packet(packet, 0x0012u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(xit_psi_result(&psi)->have_eit, 1u);
    XIT_CHECK_STR(xit_psi_result(&psi)->services[0].now_title, "NHK News 7");
    /* [ENRICH2] The 0x4D text field is the short description. */
    XIT_CHECK_STR(xit_psi_result(&psi)->services[0].now_desc,
                  "The day's headlines.");
    XIT_CHECK_STR(xit_psi_result(&psi)->services[0].now_desc_long, "");
    XIT_CHECK_STR(xit_psi_result(&psi)->services[1].now_title, "");
    /* [ENRICH] MJD 61357 04:55:00 JST is 2026-11-12T19:55:00Z = 1794513300,
     * duration 03:05:00 = 11100 s. */
    XIT_CHECK_INT(xit_psi_result(&psi)->services[0].start_time, 1794513300u);
    XIT_CHECK_INT(xit_psi_result(&psi)->services[0].duration, 11100u);
    XIT_CHECK_INT(xit_psi_result(&psi)->services[0].have_now, 1u);
    XIT_CHECK_INT(xit_psi_result(&psi)->services[1].have_now, 0u);
}

/* [AUDIOPID] The scan harvest's audio source is the same PMT ES walk that
 * names video. Pin both sides of the rule on the same PAT/SDT: an ES loop with
 * an audio stream yields its PID, and one without audio yields 0 (never a
 * guessed PID and never the video PID). */
static void parser_audio_pid_follows_the_es_loop(void)
{
    static const char *const names[1] = {"One Programme"};
    struct xit_psi psi;
    uint8_t packet[PSI_PACKET];
    uint8_t section[512];
    size_t len;

    /* With audio: PAT -> PMT (video 0x0111 + AAC 0x0112) -> SDT. */
    xit_psi_init(&psi);
    len = build_pat(section, 0x4011u);
    make_packet(packet, 0x0000u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    len = build_pmt_with_audio(section, 0x0400u, 1);
    make_packet(packet, 0x0100u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(xit_psi_result(&psi)->program_audio_pids[0], 0x0112u);
    len = build_sdt(section, 0x4011u, 0x0001u, names, "XIT", 1u);
    make_packet(packet, 0x0011u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(xit_psi_result(&psi)->services[0].video_pid, 0x0111u);
    XIT_CHECK_INT(xit_psi_result(&psi)->services[0].audio_pid, 0x0112u);

    /* Without audio: the same tables, video only. The audio PID is 0. */
    xit_psi_init(&psi);
    len = build_pat(section, 0x4011u);
    make_packet(packet, 0x0000u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    len = build_pmt_with_audio(section, 0x0400u, 0);
    make_packet(packet, 0x0100u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(xit_psi_result(&psi)->program_video_pids[0], 0x0111u);
    XIT_CHECK_INT(xit_psi_result(&psi)->program_audio_pids[0], 0u);
    len = build_sdt(section, 0x4011u, 0x0001u, names, "XIT", 1u);
    make_packet(packet, 0x0011u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(xit_psi_result(&psi)->services[0].video_pid, 0x0111u);
    XIT_CHECK_INT(xit_psi_result(&psi)->services[0].audio_pid, 0u);
}

/* The SDT is split over two packets: the first carries the section start, the
 * second (no PUSI) the tail. The parser must join them. */
static void parser_joins_a_split_section(void)
{
    static const char *const names[8] = {
        "Service Number One", "Service Number Two", "Service Number Three",
        "Service Number Four", "Service Number Five", "Service Number Six",
        "Service Number Seven", "Service Number Eight"
    };
    struct xit_psi psi;
    uint8_t packet[PSI_PACKET];
    uint8_t section[512];
    size_t len;

    xit_psi_init(&psi);
    len = build_pat(section, 0x1234u);
    make_packet(packet, 0x0000u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    len = build_pmt(section, 0x0400u);
    make_packet(packet, 0x0100u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));

    len = build_sdt(section, 0x1234u, 0x0001u, names, "P", 8u);
    /* The section is longer than one packet's payload, so it really splits. */
    XIT_CHECK(len > 200u);
    (void)memset(packet, 0xFF, sizeof(packet));
    packet[0] = 0x47u;
    packet[1] = 0x40u;
    packet[2] = 0x11u;
    packet[3] = 0x10u;
    packet[4] = 0x00u;
    (void)memcpy(&packet[5], section, 183u);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK(!xit_psi_complete(&psi));

    (void)memset(packet, 0xFF, sizeof(packet));
    packet[0] = 0x47u;
    packet[1] = 0x00u;
    packet[2] = 0x11u;
    packet[3] = 0x10u;
    (void)memcpy(&packet[4], &section[183], len - 183u);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK(xit_psi_complete(&psi));
    XIT_CHECK_INT(xit_psi_result(&psi)->service_count, 8u);
    XIT_CHECK_STR(xit_psi_result(&psi)->services[0].service_name,
                  "Service Number One");
    XIT_CHECK_STR(xit_psi_result(&psi)->services[7].service_name,
                  "Service Number Eight");
}

/* A pointer_field that names the tail of the previous section: the bytes
 * before the new section must be appended to the old one. */
static void parser_honours_the_pointer_field(void)
{
    static const char *const names[8] = {
        "Pointer Service 1", "Pointer Service 2", "Pointer Service 3",
        "Pointer Service 4", "Pointer Service 5", "Pointer Service 6",
        "Pointer Service 7", "Pointer Service 8"
    };
    struct xit_psi psi;
    uint8_t packet[PSI_PACKET];
    uint8_t section[512];
    size_t len;
    size_t split = 183u;

    xit_psi_init(&psi);
    len = build_pat(section, 0x2222u);
    make_packet(packet, 0x0000u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    len = build_pmt(section, 0x0400u);
    make_packet(packet, 0x0100u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));

    len = build_sdt(section, 0x2222u, 0x0001u, names, "P", 8u);
    XIT_CHECK(len > 183u);
    (void)memset(packet, 0xFF, sizeof(packet));
    packet[0] = 0x47u;
    packet[1] = 0x40u;
    packet[2] = 0x11u;
    packet[3] = 0x10u;
    packet[4] = 0x00u;
    (void)memcpy(&packet[5], section, split);
    xit_psi_feed(&psi, packet, sizeof(packet));

    /* One more packet: pointer_field says the first (len - split) bytes are
     * the SDT tail, then a second section follows (the PAT, harmless). */
    (void)memset(packet, 0xFF, sizeof(packet));
    packet[0] = 0x47u;
    packet[1] = 0x40u;
    packet[2] = 0x11u;
    packet[3] = 0x10u;
    packet[4] = (uint8_t)(len - split);
    (void)memcpy(&packet[5], &section[split], len - split);
    {
        uint8_t pat[512];
        size_t pat_len = build_pat(pat, 0x2222u);
        (void)memcpy(&packet[5 + (len - split)], pat, pat_len);
    }
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK(xit_psi_complete(&psi));
    XIT_CHECK_INT(xit_psi_result(&psi)->service_count, 8u);
    XIT_CHECK_STR(xit_psi_result(&psi)->services[0].service_name,
                  "Pointer Service 1");
    XIT_CHECK_STR(xit_psi_result(&psi)->services[7].service_name,
                  "Pointer Service 8");
}

/* Missing tables never complete; scrambled and non-sync packets are skipped. */
static void parser_skips_unusable_packets(void)
{
    static const char *const names[1] = {"S"};
    struct xit_psi psi;
    uint8_t packet[PSI_PACKET];
    uint8_t section[512];
    size_t len;

    xit_psi_init(&psi);
    len = build_pat(section, 0x3333u);
    make_packet(packet, 0x0000u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK(!xit_psi_complete(&psi));

    /* A scrambled SDT packet is skipped, so the SDT is still missing. */
    len = build_sdt(section, 0x3333u, 0x0001u, names, "P", 1u);
    make_packet(packet, 0x0011u, section, len);
    packet[3] |= 0x80u; /* transport_scrambling_control = 10 */
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(xit_psi_result(&psi)->have_sdt, 0u);

    /* [FIX6] 0x17 is the stick's wire sync and is accepted; a byte that is
     * neither 0x17 nor 0x47 is still skipped. */
    packet[3] &= (uint8_t)~0x80u;
    packet[0] = 0x00u;
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(xit_psi_result(&psi)->have_sdt, 0u);
    packet[0] = 0x17u;
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(xit_psi_result(&psi)->have_sdt, 1u);

    /* The same packet with 0x47 and clear scrambling is accepted. */
    packet[0] = 0x47u;
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(xit_psi_result(&psi)->have_sdt, 1u);
    XIT_CHECK(!xit_psi_complete(&psi)); /* no PMT yet */

    /* A partial trailing packet is ignored. */
    xit_psi_feed(&psi, packet, 100u);
    XIT_CHECK(!xit_psi_complete(&psi));
}

/* The encoding-selector byte is dropped and control bytes become spaces. */
static void parser_cleans_text(void)
{
    struct xit_psi psi;
    uint8_t packet[PSI_PACKET];
    uint8_t section[512];
    uint8_t body[64];
    size_t n = 0u;
    size_t len;

    xit_psi_init(&psi);
    len = build_pat(section, 0x4444u);
    make_packet(packet, 0x0000u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    len = build_pmt(section, 0x0400u);
    make_packet(packet, 0x0100u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));

    put16(&body[n], 0x4444u);
    n += 2u;
    body[n++] = 0xC1u;
    body[n++] = 0x00u;
    body[n++] = 0x00u;
    put16(&body[n], 0x0001u);
    n += 2u;
    body[n++] = 0xFFu;
    put16(&body[n], 0x0400u);
    n += 2u;
    body[n++] = 0xFCu; /* reserved + EIT flags, both clear */
    put16(&body[n], (uint16_t)(0xF000u | (2u + 3u + 7u)));
    n += 2u;
    body[n++] = 0x48u;
    body[n++] = 3u + 7u;
    body[n++] = 0x01u;
    body[n++] = 0x00u; /* empty provider */
    body[n++] = 7u;
    body[n++] = 0x01u; /* UTF-8 selector */
    body[n++] = 'A';
    body[n++] = 0x0A; /* control -> space */
    body[n++] = 'B';
    body[n++] = 'C';
    body[n++] = 'D';
    body[n++] = 'E';
    len = make_section(section, 0x42u, body, n);
    make_packet(packet, 0x0011u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK(xit_psi_complete(&psi));
    XIT_CHECK_STR(xit_psi_result(&psi)->services[0].service_name, "A BCDE");
    XIT_CHECK_STR(xit_psi_result(&psi)->services[0].provider_name, "");
}

/* [FIX9] A name that begins with LS1 (0x0E) is ARIB text, not a DVB encoding
 * selector: the old copy_text() dropped the 0x0E and byte-copied the rest, so
 * "MXテレ1" became "MX |\ufffd\ufffd1" and "NHKEテレ２東京" became
 * "NHKE %F%l#2El5~". The whole sequence must reach the decoder. */
static void parser_decodes_kanji_out_names(void)
{
    static const uint8_t mx1[] = {
        0x0Eu, 0x4Du, 0x58u, 0x1Bu, 0x7Cu, 0xC6u, 0xECu, '1'
    };
    static const uint8_t gguide[] = {
        0x0Eu, 0x47u, 0x1Bu, 0x7Cu, 0xACu, 0xA4u, 0xC9u
    };
    static const uint8_t nhke2[] = {
        0x0Eu, 0x4Eu, 0x48u, 0x4Bu, 0x45u, 0x0Fu, 0x25u, 0x46u,
        0x25u, 0x6Cu, 0x23u, 0x32u, 0x45u, 0x6Cu, 0x35u, 0x7Eu
    };
    static const uint8_t *const names[3] = {mx1, gguide, nhke2};
    static const size_t name_lens[3] = {
        sizeof(mx1), sizeof(gguide), sizeof(nhke2)
    };
    static const uint8_t mx1_utf8[] = {
        'M', 'X', 0xE3u, 0x83u, 0x86u, 0xE3u, 0x83u, 0xACu, '1'
    };
    static const uint8_t gguide_utf8[] = {
        'G', 0xE3u, 0x82u, 0xACu, 0xE3u, 0x82u, 0xA4u, 0xE3u, 0x83u,
        0x89u
    };
    static const uint8_t nhke2_utf8[] = {
        'N', 'H', 'K', 'E', 0xE3u, 0x83u, 0x86u, 0xE3u, 0x83u, 0xACu,
        0xEFu, 0xBCu, 0x92u, 0xE6u, 0x9Du, 0xB1u, 0xE4u, 0xBAu, 0xACu
    };
    struct xit_psi psi;
    uint8_t packet[PSI_PACKET];
    uint8_t section[512];
    size_t len;

    xit_psi_init(&psi);
    len = build_pat(section, 0x4444u);
    make_packet(packet, 0x0000u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    len = build_pmt(section, 0x0400u);
    make_packet(packet, 0x0100u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    len = build_sdt_raw(section, 0x4444u, 0x0001u, names, name_lens, 3u);
    make_packet(packet, 0x0011u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK(xit_psi_complete(&psi));
    XIT_CHECK_INT(xit_psi_result(&psi)->service_count, 3u);

    XIT_CHECK_INT(strlen(xit_psi_result(&psi)->services[0].service_name),
                  sizeof(mx1_utf8));
    XIT_CHECK_MEM(xit_psi_result(&psi)->services[0].service_name, mx1_utf8,
                  sizeof(mx1_utf8));
    XIT_CHECK_INT(strlen(xit_psi_result(&psi)->services[1].service_name),
                  sizeof(gguide_utf8));
    XIT_CHECK_MEM(xit_psi_result(&psi)->services[1].service_name,
                  gguide_utf8, sizeof(gguide_utf8));
    XIT_CHECK_INT(strlen(xit_psi_result(&psi)->services[2].service_name),
                  sizeof(nhke2_utf8));
    XIT_CHECK_MEM(xit_psi_result(&psi)->services[2].service_name,
                  nhke2_utf8, sizeof(nhke2_utf8));
    XIT_CHECK_STR(xit_psi_result(&psi)->services[0].provider_name, "");
}

/* [NAMEFIX] The end-to-end BS-01 names through a complete SDT section. The
 * name bytes are the ones the live store corrupted: 707チャンネル and
 * Dpaダウンロード are the exact service_descriptor payloads from the captured
 * satellite sample (see test_arib.c), MXワンセグ1 is the synthesised ch20
 * vector. The old Katakana tail turned these into 707チャヶネル,
 * Dpaダウヶロード and MXヲヶセグ1. */
static void parser_decodes_the_bs01_service_names(void)
{
    static const uint8_t n707[] = {
        0x0Eu, '7', '0', '7', 0x1Bu, 0x7Cu, 0xC1u, 0xE3u, 0xF3u, 0xCDu,
        0xEBu
    };
    static const uint8_t ndpa[] = {
        0x0Eu, 'D', 'p', 'a', 0x1Bu, 0x7Cu, 0xC0u, 0xA6u, 0xF3u, 0xEDu,
        0x0Fu, 0x21u, 0x3Cu, 0xC9u
    };
    static const uint8_t nmx[] = {
        0x0Eu, 'M', 'X', 0x1Bu, 0x7Cu, 0xEFu, 0xF3u, 0xBBu, 0xB0u, 0x0Eu,
        '1'
    };
    static const uint8_t *const names[3] = {n707, ndpa, nmx};
    static const size_t name_lens[3] = {
        sizeof(n707), sizeof(ndpa), sizeof(nmx)
    };
    struct xit_psi psi;
    uint8_t packet[PSI_PACKET];
    uint8_t section[512];
    size_t len;

    xit_psi_init(&psi);
    len = build_pat(section, 0x4444u);
    make_packet(packet, 0x0000u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    len = build_pmt(section, 0x0400u);
    make_packet(packet, 0x0100u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    len = build_sdt_raw(section, 0x4444u, 0x0001u, names, name_lens, 3u);
    make_packet(packet, 0x0011u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK(xit_psi_complete(&psi));
    XIT_CHECK_INT(xit_psi_result(&psi)->service_count, 3u);
    XIT_CHECK_STR(xit_psi_result(&psi)->services[0].service_name,
                  "707チャンネル");
    XIT_CHECK_STR(xit_psi_result(&psi)->services[1].service_name,
                  "Dpaダウンロード");
    XIT_CHECK_STR(xit_psi_result(&psi)->services[2].service_name,
                  "MXワンセグ1");
}

static void parser_rejects_null(void)
{
    xit_psi_init(NULL);
    xit_psi_feed(NULL, NULL, 0u);
    XIT_CHECK_INT(xit_psi_complete(NULL), 0);
    XIT_CHECK(xit_psi_result(NULL) == NULL);
    XIT_CHECK(xit_psi_find_service(NULL, 1u) == NULL);
}

/* --- [FIX7] the device-framed SDT: opaque prefix, split sections ---------- */

/* Wraps a standard SDT section in the device's wire framing: the first 15
 * section bytes (11-byte header + the first service's id/flags/running bits)
 * are opaque, the first service's descriptor_loop_length low byte is clear at
 * payload byte 20, and the clear loop starts at byte 21. `dloop_byte` lets a
 * test hand the parser a wrong length byte. A section longer than 167 clear
 * bytes continues in a PUSI=0 packet from payload byte 4.
 * Returns the number of packets written. */
static size_t make_vendor_sdt(uint8_t *packets, const uint8_t *section,
                              size_t section_len, uint8_t dloop_byte)
{
    uint8_t *first = &packets[0];
    size_t clear = section_len - 16u;
    size_t take;
    size_t count = 1u;

    (void)memset(first, 0xFF, PSI_PACKET);
    first[0] = 0x47u;
    first[1] = 0x40u; /* PUSI, PID 0x0011 */
    first[2] = 0x11u;
    first[3] = 0x10u;
    first[4] = 0x58u; /* the vendor byte after the TS header */
    (void)memset(&first[5], 0xAA, 15u); /* opaque: header + first sid/flags */
    first[20] = dloop_byte;
    take = (clear < 167u) ? clear : 167u;
    (void)memcpy(&first[21], &section[16], take);
    clear -= take;
    while (clear != 0u) {
        uint8_t *next = &packets[count * PSI_PACKET];
        size_t chunk = (clear < 184u) ? clear : 184u;

        (void)memset(next, 0xFF, PSI_PACKET);
        next[0] = 0x47u;
        next[1] = 0x00u; /* continuation, PID 0x0011 */
        next[2] = 0x11u;
        /* [FIX10] A real continuation carries the next continuity counter;
         * the parser now rejects a CC break instead of splicing a foreign
         * packet into the section. */
        next[3] = (uint8_t)(0x10u | (count & 0x0Fu));
        (void)memcpy(&next[4], &section[16 + (section_len - 16u) - clear],
                     chunk);
        clear -= chunk;
        count++;
    }
    return count;
}

static void vendor_sdt_without_the_phantom_zero_service(void)
{
    static const char *const names[3] = {"MX1", "MX2", "MX3"};
    struct xit_psi psi;
    uint8_t section[512];
    uint8_t packets[4 * PSI_PACKET];
    size_t len;
    size_t count;
    size_t i;

    xit_psi_init(&psi);
    len = build_sdt(section, 0x4011u, 0x0001u, names, "MX", 3u);
    count = make_vendor_sdt(packets, section, len, section[15]);
    XIT_CHECK_INT(count, 1u);
    xit_psi_feed(&psi, packets, count * PSI_PACKET);
    XIT_CHECK_INT(xit_psi_result(&psi)->have_sdt, 1u);
    /* The first entry (service_id inside the opaque prefix) is not emitted;
     * the two identified services are, with no phantom id 0. */
    XIT_CHECK_INT(xit_psi_result(&psi)->service_count, 2u);
    for (i = 0u; i < xit_psi_result(&psi)->service_count; i++) {
        XIT_CHECK_INT(xit_psi_result(&psi)->services[i].service_id,
                      0x0401u + (uint16_t)i);
    }
    XIT_CHECK(xit_psi_find_service(&psi, 0u) == NULL);
    {
        const struct xit_psi_service *service =
            xit_psi_find_service(&psi, 0x0401u);

        XIT_CHECK(service != NULL);
        if (service != NULL) {
            XIT_CHECK_STR(service->service_name, "MX2");
        }
    }
}

static void vendor_sdt_spanning_two_packets(void)
{
    static const char *const names[6] = {
        "Service Number One", "Service Number Two", "Service Number Three",
        "Service Number Four", "Service Number Five", "Service Number Six"
    };
    struct xit_psi psi;
    uint8_t section[512];
    uint8_t packets[8 * PSI_PACKET];
    size_t len;
    size_t count;
    size_t i;

    xit_psi_init(&psi);
    len = build_sdt(section, 0x4011u, 0x0001u, names, "Provider", 6u);
    XIT_CHECK(len > 184u); /* the section cannot fit in one packet */
    count = make_vendor_sdt(packets, section, len, section[15]);
    XIT_CHECK_INT(count, 2u);
    xit_psi_feed(&psi, packets, count * PSI_PACKET);
    XIT_CHECK_INT(xit_psi_result(&psi)->have_sdt, 1u);
    /* Six entries in the section; the first one has no recoverable id. */
    XIT_CHECK_INT(xit_psi_result(&psi)->service_count, 5u);
    for (i = 1u; i < 6u; i++) {
        const struct xit_psi_service *service =
            xit_psi_find_service(&psi, (uint16_t)(0x0400u + i));

        XIT_CHECK(service != NULL);
        if (service != NULL) {
            XIT_CHECK_STR(service->service_name, names[i]);
        }
    }
}

static void vendor_sdt_recovers_from_a_bad_loop_length(void)
{
    static const char *const names[2] = {"MX1", "MX2"};
    struct xit_psi psi;
    uint8_t section[512];
    uint8_t packets[4 * PSI_PACKET];
    size_t len;
    size_t count;

    xit_psi_init(&psi);
    len = build_sdt(section, 0x4011u, 0x0001u, names, "MX", 2u);
    /* The clear length byte is wrong (zero); the descriptor chain at 21 is
     * still valid, so the fallback scan must find service 2. */
    count = make_vendor_sdt(packets, section, len, 0x00u);
    xit_psi_feed(&psi, packets, count * PSI_PACKET);
    XIT_CHECK_INT(xit_psi_result(&psi)->have_sdt, 1u);
    XIT_CHECK_INT(xit_psi_result(&psi)->service_count, 1u);
    {
        const struct xit_psi_service *service =
            xit_psi_find_service(&psi, 0x0401u);

        XIT_CHECK(service != NULL);
        if (service != NULL) {
            XIT_CHECK_STR(service->service_name, "MX2");
        }
    }
}

/* --- the fake backend's generated multiplex, through the real stream path --- */

struct psi_sink {
    struct xit_psi psi;
};

static int psi_sink_fn(void *ctx, uint8_t *data, size_t len, uint32_t flags)
{
    struct psi_sink *sink = (struct psi_sink *)ctx;

    (void)flags;
    xit_psi_feed(&sink->psi, data, len);
    return XIT_SINK_OK;
}

static void fake_multiplex_through_the_stream(void)
{
    struct xit_fake_stream stream;
    struct psi_sink sink;
    uint8_t buffer[188u * 8u];
    struct xit_stream_config cfg;

    (void)memset(&cfg, 0, sizeof(cfg));
    cfg.urb_count = 1u;
    cfg.urb_size = sizeof(buffer);
    cfg.stop_timeout_ms = 100u;
    xit_fake_stream_init(&stream, buffer, sizeof(buffer));
    xit_fake_stream_set_psi(&stream, 0x4011u, 2u);
    /* PAT + two PMTs + SDT + 2 p/f + 6 schedule. The second PMT is the
     * [AUDIOPID] no-audio control. */
    XIT_CHECK_INT(stream.psi_packet_count, 12u);

    xit_psi_init(&sink.psi);
    {
        struct xit_stream s;

        (void)memset(&s, 0, sizeof(s));
        XIT_CHECK_INT(xit_stream_start(&s, NULL,
                                       xit_fake_stream_transport(&stream), &cfg,
                                       psi_sink_fn, &sink),
                      XIT_OK);
        /* The pump's first packet carries 0x17; the core must repair it to
         * 0x47 before the sink, or the parser would skip it. */
        XIT_CHECK_INT(xit_fake_stream_pump(&stream, 1u, sizeof(buffer), 0x17u),
                      1);
        XIT_CHECK_INT(xit_stream_stop(&s, 100u), XIT_OK);
    }
    XIT_CHECK(xit_psi_complete(&sink.psi));
    XIT_CHECK_INT(xit_psi_result(&sink.psi)->tsid, 0x4011u);
    XIT_CHECK_INT(xit_psi_result(&sink.psi)->service_count, 2u);
    XIT_CHECK_STR(xit_psi_result(&sink.psi)->services[0].service_name,
                  "XIT Fake 1");
    XIT_CHECK_STR(xit_psi_result(&sink.psi)->services[0].provider_name, "XIT");
    XIT_CHECK_STR(xit_psi_result(&sink.psi)->services[0].now_title,
                  "Fake Programme 1");
    XIT_CHECK_STR(xit_psi_result(&sink.psi)->services[1].service_name,
                  "XIT Fake 2");
    XIT_CHECK_STR(xit_psi_result(&sink.psi)->services[1].now_title,
                  "Fake Programme 2");
}

/* --- [TRANSFORM-DEBUG7] the device-framed PAT/PMT/ECM gate scanner ------- */

static void make_vendor_gate_packet(uint8_t *pkt, uint16_t pid,
                                    const uint8_t *sec, size_t len)
{
    (void)memset(pkt, 0xFF, PSI_PACKET);
    pkt[0] = 0x47u;
    pkt[1] = (uint8_t)(0x40u | ((pid >> 8) & 0x1Fu));
    pkt[2] = (uint8_t)(pid & 0xFFu);
    pkt[3] = 0x10u;
    pkt[4] = 0x45u; /* device byte, not a pointer_field */
    (void)memset(&pkt[5], 0xAA, 15u);
    pkt[20] = sec[15];
    (void)memcpy(&pkt[21], &sec[16], len - 16u);
}

/* The bench's fact-4 PID-0 payload: not a standard PAT, but the clear loop at
 * packet[21] names three program/PMT-PID pairs. */
static void vendor_gate_reads_the_bench_pat_payload(void)
{
    static const uint8_t payload[] = {
        0x45u, 0x92u, 0x0bu, 0xa0u, 0x85u, 0x7du, 0x2cu, 0xccu,
        0x92u, 0x78u, 0x53u, 0x13u, 0x65u, 0xb3u, 0x9cu, 0xccu,
        0x32u, 0x80u, 0x42u, 0x9eu, 0x42u, 0x90u, 0x42u, 0xaeu,
        0x42u, 0xa0u, 0x5au, 0x8fu, 0xfcu, 0x8du, 0x4cu, 0x63u,
        0x28u, 0x4fu
    };
    uint8_t packet[PSI_PACKET];
    struct xit_psi_vendor_gate gate;

    (void)memset(packet, 0xFF, sizeof(packet));
    packet[0] = 0x47u;
    packet[1] = 0x40u;
    packet[2] = 0x00u;
    packet[3] = 0x10u;
    (void)memcpy(&packet[4], payload, sizeof(payload));

    XIT_CHECK_INT(xit_psi_vendor_gate_scan(packet, sizeof(packet), 0x0005u,
                                           &gate),
                  0);
    XIT_CHECK_INT(gate.have_pat, 1u);
    XIT_CHECK_INT(gate.program_count, 3u);
    XIT_CHECK_INT(gate.programs[0], 0x8042u);
    XIT_CHECK_INT(gate.pmt_pids[0], 0x1e42u);
    XIT_CHECK_INT(gate.programs[1], 0x9042u);
    XIT_CHECK_INT(gate.pmt_pids[1], 0x0e42u);
    XIT_CHECK_INT(gate.programs[2], 0xa05au);
    XIT_CHECK_INT(gate.pmt_pids[2], 0x0ffcu);
    XIT_CHECK_INT(gate.have_pmt, 0u);
    XIT_CHECK_INT(gate.have_ca, 0u);
    XIT_CHECK_INT(gate.have_ecm, 0u);
}

/* The whole device-framed chain: PAT clear loop -> PMT with the CA descriptor
 * (system 0x0005, ECM PID 0x0101) -> clear ECM packet. */
static void vendor_gate_reads_the_whole_chain(void)
{
    uint8_t pat[64];
    uint8_t pmt[64];
    uint8_t ecm[64];
    uint8_t packets[3u * PSI_PACKET];
    struct xit_psi_vendor_gate gate;
    size_t n = 0u;
    size_t i;

    pat[n++] = 0x00u;
    pat[n++] = 0xb0u;
    pat[n++] = 0x15u;
    pat[n++] = 0x12u;
    pat[n++] = 0x34u;
    pat[n++] = 0xc1u;
    pat[n++] = 0x00u;
    pat[n++] = 0x00u;
    pat[n++] = 0x00u;
    pat[n++] = 0x01u;
    pat[n++] = 0xe1u;
    pat[n++] = 0x00u;
    pat[n++] = 0x00u;
    pat[n++] = 0x02u;
    pat[n++] = 0xe1u;
    pat[n++] = 0x01u;
    pat[n++] = 0x00u;
    pat[n++] = 0x03u;
    pat[n++] = 0xe1u;
    pat[n++] = 0x02u;
    put_crc(pat, n);
    n += 4u;

    n = 0u;
    pmt[n++] = 0x02u;
    pmt[n++] = 0xb0u;
    pmt[n++] = 0x18u;
    pmt[n++] = 0x00u;
    pmt[n++] = 0x03u;
    pmt[n++] = 0xc1u;
    pmt[n++] = 0x00u;
    pmt[n++] = 0x00u;
    pmt[n++] = 0xe1u;
    pmt[n++] = 0x11u;
    pmt[n++] = 0xf0u;
    pmt[n++] = 0x06u;
    pmt[n++] = 0x09u;
    pmt[n++] = 0x04u;
    pmt[n++] = 0x00u;
    pmt[n++] = 0x05u;
    pmt[n++] = 0x01u;
    pmt[n++] = 0x01u;
    pmt[n++] = 0x02u;
    pmt[n++] = 0xe1u;
    pmt[n++] = 0x11u;
    pmt[n++] = 0xf0u;
    pmt[n++] = 0x00u;
    put_crc(pmt, n);
    n += 4u;

    n = 0u;
    ecm[n++] = 0x82u;
    ecm[n++] = 0xb0u;
    ecm[n++] = 0x27u;
    ecm[n++] = 0x00u;
    ecm[n++] = 0x03u;
    ecm[n++] = 0xc1u;
    ecm[n++] = 0x00u;
    ecm[n++] = 0x00u;
    for (i = 0u; i < 30u; i++) {
        ecm[n++] = (uint8_t)(0x10u + i);
    }
    put_crc(ecm, n);
    n += 4u;

    make_vendor_gate_packet(&packets[0], 0x0000u, pat, 24u);
    make_vendor_gate_packet(&packets[PSI_PACKET], 0x0102u, pmt, 27u);
    make_vendor_gate_packet(&packets[2u * PSI_PACKET], 0x0101u, ecm,
                            43u);

    XIT_CHECK_INT(xit_psi_vendor_gate_scan(packets, sizeof(packets), 0x0005u,
                                           &gate),
                  1);
    XIT_CHECK_INT(gate.have_pat, 1u);
    XIT_CHECK_INT(gate.have_pmt, 1u);
    XIT_CHECK_INT(gate.have_ca, 1u);
    XIT_CHECK_INT(gate.have_ecm, 1u);
    XIT_CHECK_INT(gate.ca_system, 0x0005u);
    XIT_CHECK_INT(gate.ecm_pid, 0x0101u);
    XIT_CHECK_INT(gate.clear, 1u);
}

/* [ENRICH2] A synthetic EIT with both descriptors: the 0x4D text is
 * now_desc; the 0x4E items are joined with " / " in wire order, and the
 * descriptor's free text is appended after them. A second event with a new
 * start and no descriptors must clear all three fields. */
static size_t build_eit_extended(uint8_t *section, uint16_t tsid,
                                 uint16_t service, uint16_t event,
                                 const char *title, const char *desc,
                                 const char *item1, const char *item2,
                                 const char *free_text)
{
    uint8_t body[512];
    size_t n = 0u;
    size_t title_len = sizeof(arib_alnum) + strlen(title);
    size_t desc_len = sizeof(arib_alnum) + strlen(desc);
    size_t item1_len = sizeof(arib_alnum) + strlen(item1);
    size_t item2_len = sizeof(arib_alnum) + strlen(item2);
    size_t free_len = sizeof(arib_alnum) + strlen(free_text);
    size_t label_a_len = sizeof(arib_alnum) + 1u;
    size_t label_b_len = sizeof(arib_alnum) + 1u;
    size_t short_len = 3u + 1u + title_len + 1u + desc_len;
    size_t items_len = 1u + label_a_len + 1u + item1_len + 1u + label_b_len +
                       1u + item2_len;
    size_t ext_len = 1u + 3u + 1u + items_len + 1u + free_len;
    size_t loop_len = 2u + short_len + 2u + ext_len;

    put16(&body[n], service);
    n += 2u;
    body[n++] = 0xC1u;
    body[n++] = 0x00u;
    body[n++] = 0x00u;
    put16(&body[n], tsid);
    n += 2u;
    put16(&body[n], 0x0001u);
    n += 2u;
    body[n++] = 0x00u;
    body[n++] = 0x4Eu;
    put16(&body[n], event);
    n += 2u;
    body[n++] = 0xEFu;
    body[n++] = 0xADu;
    body[n++] = 0x04u;
    body[n++] = 0x55u;
    body[n++] = 0x00u;
    body[n++] = 0x03u;
    body[n++] = 0x05u;
    body[n++] = 0x00u;
    put16(&body[n], (uint16_t)(0xF000u | loop_len));
    n += 2u;
    body[n++] = 0x4Du;
    body[n++] = (uint8_t)short_len;
    body[n++] = 'j';
    body[n++] = 'p';
    body[n++] = 'n';
    body[n++] = (uint8_t)title_len;
    n += put_arib_text(&body[n], title);
    body[n++] = (uint8_t)desc_len;
    n += put_arib_text(&body[n], desc);
    body[n++] = 0x4Eu;
    body[n++] = (uint8_t)ext_len;
    body[n++] = 0x00u; /* descriptor_number 0, last_descriptor_number 0 */
    body[n++] = 'j';
    body[n++] = 'p';
    body[n++] = 'n';
    body[n++] = (uint8_t)items_len;
    body[n++] = (uint8_t)label_a_len;
    n += put_arib_text(&body[n], "a");
    body[n++] = (uint8_t)item1_len;
    n += put_arib_text(&body[n], item1);
    body[n++] = (uint8_t)label_b_len;
    n += put_arib_text(&body[n], "b");
    body[n++] = (uint8_t)item2_len;
    n += put_arib_text(&body[n], item2);
    body[n++] = (uint8_t)free_len;
    n += put_arib_text(&body[n], free_text);
    return make_section(section, 0x4Eu, body, n);
}

static void parser_extracts_both_descriptions(void)
{
    struct xit_psi psi;
    uint8_t packet[PSI_PACKET];
    uint8_t section[512];
    const struct xit_psi_service *service;
    size_t len;

    xit_psi_init(&psi);
    len = build_eit_extended(section, 0x4011u, 0x0400u, 0x0001u, "Title",
                             "Short text", "Item one", "Item two",
                             "Free text");
    make_packet(packet, 0x0012u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    service = xit_psi_find_service(&psi, 0x0400u);
    XIT_CHECK(service != NULL);
    if (service != NULL) {
        XIT_CHECK_STR(service->now_title, "Title");
        XIT_CHECK_STR(service->now_desc, "Short text");
        XIT_CHECK_STR(service->now_desc_long,
                      "Item one / Item two / Free text");
    }

    /* The same present/following section repeats while the event is
     * current; the re-parse must replace, not append to, now_desc_long. */
    xit_psi_feed(&psi, packet, sizeof(packet));
    service = xit_psi_find_service(&psi, 0x0400u);
    XIT_CHECK(service != NULL);
    if (service != NULL) {
        XIT_CHECK_STR(service->now_desc_long,
                      "Item one / Item two / Free text");
    }

    /* A new event without the descriptors must not inherit the old text. */
    len = build_eit(section, 0x4011u, 0x0400u, 0x0002u, 0x06u, "Next", "");
    make_packet(packet, 0x0012u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    service = xit_psi_find_service(&psi, 0x0400u);
    XIT_CHECK(service != NULL);
    if (service != NULL) {
        XIT_CHECK_STR(service->now_title, "Next");
        XIT_CHECK_STR(service->now_desc, "");
        XIT_CHECK_STR(service->now_desc_long, "");
    }
}

/* [ENRICHLIVE] A present section longer than the old 1024-byte cap. The live
 * present sections are 256/466 bytes, but a broadcaster filling the
 * extended_event_descriptor can exceed the old limit; the MPEG-2 long-section
 * ceiling is 4096 and the buffer now covers it. */
static void a_present_section_longer_than_1024_parses(void)
{
    uint8_t section[4096];
    uint8_t body[4000];
    uint8_t packet[PSI_PACKET];
    struct xit_psi psi;
    const struct xit_psi_service *service;
    size_t n = 0u;
    size_t seg;
    size_t loop_start;
    size_t section_len;

    /* Header through the segment_last/last_table pair, then one event. */
    put16(&body[n], 0x0777u); /* service_id */
    n += 2u;
    body[n++] = 0xC1u;
    body[n++] = 0x00u;
    body[n++] = 0x00u;
    put16(&body[n], 0x4011u); /* transport_stream_id */
    n += 2u;
    put16(&body[n], 0x0001u); /* original_network_id */
    n += 2u;
    body[n++] = 0x00u;
    body[n++] = 0x4Eu;
    put16(&body[n], 0x0001u); /* event_id */
    n += 2u;
    body[n++] = 0xEFu; /* 2026-11-12 04:55:00 JST */
    body[n++] = 0xADu;
    body[n++] = 0x04u;
    body[n++] = 0x55u;
    body[n++] = 0x00u;
    body[n++] = 0x03u;
    body[n++] = 0x05u;
    body[n++] = 0x00u;
    loop_start = n;
    put16(&body[n], 0xF000u | 0u); /* descriptor loop length, patched below */
    n += 2u;
    /* A 0x4D title, then repeated 0x4E segments: each descriptor carries at
     * most 255 bytes, so the long text is split like the broadcast does. */
    {
        size_t title_len = sizeof(arib_alnum) + 4u; /* "Long" */
        size_t desc_len = sizeof(arib_alnum) + 0u;
        size_t descriptor_len = 3u + 1u + title_len + 1u + desc_len;

        body[n++] = 0x4Du;
        body[n++] = (uint8_t)descriptor_len;
        body[n++] = 'j';
        body[n++] = 'p';
        body[n++] = 'n';
        body[n++] = (uint8_t)title_len;
        n += put_arib_text(&body[n], "Long");
        body[n++] = (uint8_t)desc_len;
        n += put_arib_text(&body[n], "");
    }
    for (seg = 0u; seg < 5u; seg++) {
        size_t text_len = 240u;
        size_t item_len = 1u + 1u + text_len; /* label len + text len + text */
        size_t ext_len = 1u + 3u + 1u + item_len + 1u;

        body[n++] = 0x4Eu;
        body[n++] = (uint8_t)ext_len;
        body[n++] = 0x00u; /* descriptor_number 0, last_descriptor_number 0 */
        body[n++] = 'j';
        body[n++] = 'p';
        body[n++] = 'n';
        body[n++] = (uint8_t)item_len;
        body[n++] = 0u; /* empty label */
        body[n++] = (uint8_t)text_len;
        (void)memcpy(&body[n], arib_alnum, sizeof(arib_alnum));
        n += sizeof(arib_alnum);
        (void)memset(&body[n], 'x', text_len - sizeof(arib_alnum));
        n += text_len - sizeof(arib_alnum);
        body[n++] = 0x00u; /* no trailing free text */
    }
    put16(&body[loop_start], (uint16_t)(0xF000u | (n - loop_start - 2u)));
    section_len = make_section(section, 0x4Eu, body, n);
    XIT_CHECK(section_len > 1024u);

    /* One PUSI packet plus continuation packets, the way a long section is
     * carried on the wire. */
    xit_psi_init(&psi);
    {
        size_t off = 0u;
        size_t cc = 0u;

        while (off < section_len) {
            size_t room = (off == 0u) ? (PSI_PACKET - 5u) : (PSI_PACKET - 4u);
            size_t take = section_len - off;

            if (take > room) {
                take = room;
            }
            (void)memset(packet, 0xFF, sizeof(packet));
            packet[0] = 0x47u;
            packet[1] = (uint8_t)(((off == 0u) ? 0x40u : 0x00u) |
                                  ((0x0012u >> 8) & 0x1Fu));
            packet[2] = 0x12u;
            packet[3] = (uint8_t)(0x10u | (cc & 0x0Fu));
            cc++;
            if (off == 0u) {
                packet[4] = 0x00u;
                (void)memcpy(&packet[5], &section[off], take);
            } else {
                (void)memcpy(&packet[4], &section[off], take);
            }
            xit_psi_feed(&psi, packet, sizeof(packet));
            off += take;
        }
    }
    service = xit_psi_find_service(&psi, 0x0777u);
    XIT_CHECK(service != NULL);
    if (service != NULL) {
        XIT_CHECK_STR(service->now_title, "Long");
        XIT_CHECK(strlen(service->now_desc_long) > 1000u);
        XIT_CHECK_INT(service->have_now, 1u);
    }
}

TEST_MAIN_BEGIN()
    RUN(parser_collects_pat_pmt_sdt_eit);
    RUN(parser_audio_pid_follows_the_es_loop);
    RUN(parser_extracts_both_descriptions);
    RUN(parser_joins_a_split_section);
    RUN(parser_honours_the_pointer_field);
    RUN(parser_skips_unusable_packets);
    RUN(parser_cleans_text);
    RUN(parser_decodes_kanji_out_names);
    RUN(parser_decodes_the_bs01_service_names);
    RUN(parser_rejects_null);
    RUN(fake_multiplex_through_the_stream);
    RUN(vendor_sdt_without_the_phantom_zero_service);
    RUN(vendor_sdt_spanning_two_packets);
    RUN(vendor_sdt_recovers_from_a_bad_loop_length);
    RUN(vendor_gate_reads_the_bench_pat_payload);
    RUN(vendor_gate_reads_the_whole_chain);
    RUN(a_present_section_longer_than_1024_parses);
TEST_MAIN_END()
