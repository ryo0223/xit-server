/* xit_psi.c - [FIX5] the small PAT/PMT/SDT/EIT collector (see xit_psi.h).
 *
 * The parser is deliberately table-driven and stateless beyond one section
 * assembly buffer per watched PID: every table it needs has the same
 * three-byte section header, so the assembly is shared and only the dispatch
 * differs by table_id.
 */
#include "xit/xit_psi.h"

#include "xit/xit_arib.h"

#include <string.h>

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

/* [FIX7] SI text is ARIB STD-B24, not UTF-8 and not Latin-1. FIX6 copied the
 * raw ARIB bytes into the char[] fields, which is what made every name
 * unusable downstream (the runner JSON then carried invalid UTF-8 and the
 * server's UTF-8 conversion produced replacement characters). The conversion
 * now happens here, once, so services[] is UTF-8.
 *
 * A DVB-style encoding selector (the FIX5 behaviour: the first byte is below
 * 0x20 and is not an ARIB control) keeps the historical pass-through: the
 * selector is dropped and the remaining bytes are copied with control bytes
 * turned into spaces. ISDB text is ARIB and never uses that selector.
 *
 * [FIX9] The old test was `src[0] < 0x20 && src[0] != 0x1B`, which also
 * swallowed the ARIB locking shifts. A "Kanji-out" name starts with LS1
 * (0x0E) and returns to Kanji with LS0 (0x0F); a Katakana name starts with
 * LS1 + LS3R (0x1B 0x7C). Those names were byte-copied instead of decoded:
 * `0E 4D 58 1B 7C C6 EC 31` (MXテレ1) became `MX |U+FFFD U+FFFD1`,
 * `0E 47 1B 7C AC A4 C9` (Gガイド) became `G |U+FFFD U+FFFD U+FFFD`, and
 * `0E ... 0F 25 46 ...` (NHKEテレ２東京) became `NHKE %F%l#2El5~`.
 * xit_arib_is_control() names the bytes that belong to ARIB, so they now take
 * the decoder path. The fallback remains for genuine non-ARIB text (e.g. the
 * synthetic 0x01 selector in parser_cleans_text). */
static void copy_text(char *dst, size_t cap, const uint8_t *src, size_t len)
{
    size_t i;
    size_t out = 0u;

    if (cap == 0u) {
        return;
    }
    dst[0] = '\0';
    if (len == 0u) {
        return;
    }
    if (src[0] < 0x20u && !xit_arib_is_control(src[0])) {
        for (i = 1u; i < len && out + 1u < cap; i++) {
            uint8_t byte = src[i];

            if (byte < 0x20u || byte == 0x7Fu) {
                byte = (uint8_t)' ';
            }
            dst[out] = (char)byte;
            out++;
        }
        while (out != 0u && dst[out - 1u] == ' ') {
            out--;
        }
        dst[out] = '\0';
        return;
    }
    (void)xit_arib_to_utf8(dst, cap, src, len);
}

static struct xit_psi_service *find_or_add_service(struct xit_psi_result *r,
                                                   uint16_t service_id)
{
    size_t i;

    for (i = 0u; i < r->service_count; i++) {
        if (r->services[i].service_id == service_id) {
            return &r->services[i];
        }
    }
    if (r->service_count >= XIT_PSI_MAX_SERVICES) {
        return NULL;
    }
    (void)memset(&r->services[r->service_count], 0,
                 sizeof(r->services[r->service_count]));
    r->services[r->service_count].service_id = service_id;
    /* [ENRICH] A PAT/PMT that arrived before the SDT/EIT already recorded
     * this programme's video PID; apply it to the new service. [LATCHFIX] the
     * audio PID travels with it because the HLS encoder pins both. */
    for (i = 0u; i < r->program_count; i++) {
        if (r->program_ids[i] == service_id) {
            r->services[r->service_count].pmt_pid = r->program_pmt_pids[i];
            r->services[r->service_count].video_pid = r->program_video_pids[i];
            r->services[r->service_count].audio_pid = r->program_audio_pids[i];
            break;
        }
    }
    r->service_count++;
    return &r->services[r->service_count - 1u];
}

/* The service_descriptor (tag 0x48): service_type, provider name, service
 * name, both length-prefixed. */
static void parse_service_descriptor(struct xit_psi_service *service,
                                     const uint8_t *d, size_t len)
{
    size_t provider_len;
    size_t name_len;
    size_t pos;

    if (len < 2u) {
        return;
    }
    /* [GUIDE-SI-KEY] The first byte is service_type; the caller has already
     * read it before adding the service, but keep the struct field truthful
     * for every path that parses descriptors directly. */
    service->service_type = d[0];
    provider_len = d[1];
    pos = 2u;
    if (provider_len > len - pos) {
        return;
    }
    copy_text(service->provider_name, sizeof(service->provider_name),
              &d[pos], provider_len);
    pos += provider_len;
    if (pos >= len) {
        return;
    }
    name_len = d[pos];
    pos++;
    if (name_len > len - pos) {
        return;
    }
    copy_text(service->service_name, sizeof(service->service_name), &d[pos],
              name_len);
}

/* [ENRICH2] Appends one ARIB text fragment to a bounded UTF-8 buffer,
 * inserting `sep` between two non-empty fragments. The fragment is decoded in
 * place by copy_text(); when the separator does not fit it is skipped rather
 * than truncating the fragment. */
static void append_text(char *dst, size_t cap, size_t *used, const char *sep,
                        const uint8_t *src, size_t len)
{
    size_t before;
    size_t added;
    size_t sep_len;

    if (dst == NULL || used == NULL || len == 0u) {
        return;
    }
    before = *used;
    if (before + 1u >= cap) {
        return;
    }
    copy_text(&dst[before], cap - before, src, len);
    added = strlen(&dst[before]);
    if (added == 0u) {
        return;
    }
    sep_len = (sep != NULL && before != 0u) ? strlen(sep) : 0u;
    if (sep_len != 0u && before + added + sep_len < cap) {
        (void)memmove(&dst[before + sep_len], &dst[before], added + 1u);
        (void)memcpy(&dst[before], sep, sep_len);
        added += sep_len;
    }
    *used = before + added;
}

/* The short_event_descriptor (tag 0x4D): language, event name, text. [ENRICH2]
 * the text field (the EPG info panel's description) is decoded by the same
 * ARIB machinery as the name. */
static void parse_short_event_descriptor(char *title, size_t title_cap,
                                         char *desc, size_t desc_cap,
                                         const uint8_t *d, size_t len)
{
    size_t name_len;
    size_t text_len;
    size_t pos = 3u; /* ISO 639 language */

    if (len < 4u) {
        return;
    }
    name_len = d[pos];
    pos++;
    if (name_len > len - pos) {
        return;
    }
    copy_text(title, title_cap, &d[pos], name_len);
    pos += name_len;
    if (pos >= len || desc == NULL) {
        return;
    }
    text_len = d[pos];
    pos++;
    if (text_len > len - pos) {
        text_len = len - pos;
    }
    copy_text(desc, desc_cap, &d[pos], text_len);
}

/* [ENRICH2] The extended_event_descriptor (tag 0x4E): descriptor number,
 * language, an item loop (description / text pairs) and a free text field.
 * The concatenated item *text* is the best-effort long description; the free
 * text (when a broadcaster uses it) is appended in the same wire order. A
 * long description is split over several 0x4E descriptors (descriptor_number
 * / last_descriptor_number), so every segment appends to the same buffer. */
static void parse_extended_event_text(char *dst, size_t cap, const uint8_t *d,
                                      size_t len)
{
    size_t used;
    size_t pos;
    size_t items_end;

    /* ARIB STD-B10's extended_event_descriptor packs descriptor_number and
     * last_descriptor_number into ONE byte (4+4 bits), then the 3-byte
     * language and length_of_items: 5 header bytes before the item loop. The
     * real ch24 capture's segments start 03 6a 70 6e 9c (number 0, last 3,
     * "jpn", 156 bytes of items), which is why this is not the DVB 6-byte
     * shape. */
    if (dst == NULL || cap == 0u || len < 5u) {
        return;
    }
    used = strlen(dst);
    items_end = 5u + (size_t)d[4];
    if (items_end > len) {
        items_end = len;
    }
    pos = 5u;
    while (pos + 2u <= items_end) {
        size_t description_len = d[pos];
        size_t text_len;

        pos++;
        if (description_len > items_end - pos) {
            break;
        }
        pos += description_len; /* the item's label is not the description */
        if (pos >= items_end) {
            break;
        }
        text_len = d[pos];
        pos++;
        if (text_len > len - pos) {
            text_len = len - pos;
        }
        append_text(dst, cap, &used, " / ", &d[pos], text_len);
        pos += text_len;
    }
    if (items_end < len) {
        size_t text_len = d[items_end];
        size_t text_pos = items_end + 1u;

        if (text_len > len - text_pos) {
            text_len = len - text_pos;
        }
        append_text(dst, cap, &used, " / ", &d[text_pos], text_len);
    }
}

static void parse_descriptors(struct xit_psi_service *service, int want_now,
                              const uint8_t *d, size_t len)
{
    size_t pos = 0u;

    while (pos + 2u <= len) {
        uint8_t tag = d[pos];
        size_t dlen = d[pos + 1u];

        pos += 2u;
        if (dlen > len - pos) {
            return;
        }
        if (tag == 0x48u && service != NULL) {
            parse_service_descriptor(service, &d[pos], dlen);
        } else if (tag == 0x4Du && want_now != 0 && service != NULL) {
            parse_short_event_descriptor(
                service->now_title, sizeof(service->now_title),
                service->now_desc, sizeof(service->now_desc), &d[pos], dlen);
        } else if (tag == 0x4Eu && want_now != 0 && service != NULL) {
            parse_extended_event_text(service->now_desc_long,
                                      sizeof(service->now_desc_long), &d[pos],
                                      dlen);
        }
        pos += dlen;
    }
}

static void add_pmt_pid(struct xit_psi *psi, uint16_t pid)
{
    size_t i;

    for (i = 0u; i < XIT_PSI_MAX_PIDS; i++) {
        if (psi->sections[i].pid == pid) {
            return;
        }
    }
    for (i = 0u; i < XIT_PSI_MAX_PIDS; i++) {
        if (psi->sections[i].pid == 0u) {
            psi->sections[i].pid = pid;
            return;
        }
    }
}

static void add_program(struct xit_psi *psi, uint16_t program, uint16_t pid)
{
    struct xit_psi_result *r = &psi->result;
    size_t i;

    for (i = 0u; i < r->program_count; i++) {
        if (r->program_ids[i] == program) {
            return;
        }
    }
    if (r->program_count >= XIT_PSI_MAX_PIDS) {
        return;
    }
    r->program_ids[r->program_count] = program;
    r->program_pmt_pids[r->program_count] = pid;
    r->program_video_pids[r->program_count] = 0u;
    r->program_audio_pids[r->program_count] = 0u;
    r->program_count++;
}

static void parse_pat(struct xit_psi *psi, const uint8_t *s, size_t len)
{
    struct xit_psi_result *r = &psi->result;
    size_t pos;

    if (len < 8u) {
        return;
    }
    r->tsid = be16(&s[3]);
    r->have_tsid = 1u;
    r->have_pat = 1u;
    /* The CRC is the last four bytes; the programme loop ends before it. */
    for (pos = 8u; pos + 4u <= len - 4u; pos += 4u) {
        uint16_t program = be16(&s[pos]);
        uint16_t pid = (uint16_t)(be16(&s[pos + 2u]) & 0x1FFFu);

        if (program == 0u) {
            continue; /* network PID */
        }
        add_pmt_pid(psi, pid);
        add_program(psi, program, pid);
    }
}

/* [ENRICH] True for the stream types ISDB uses for the main video
 * elementary stream: MPEG-1, MPEG-2, H.264/AVC and HEVC. */
static int is_video_stream_type(uint8_t type)
{
    return type == 0x01u || type == 0x02u || type == 0x1Bu || type == 0x24u;
}

/* [LATCHFIX] True for the stream types ISDB uses for an audio elementary
 * stream: MPEG-1/2 audio, AAC ADTS, AAC LATM, AC-3 and E-AC-3. HE-AAC/LC
 * both arrive as 0x0F or 0x11. */
static int is_audio_stream_type(uint8_t type)
{
    return type == 0x03u || type == 0x04u || type == 0x0Fu || type == 0x11u ||
           type == 0x81u || type == 0x87u;
}

/* [ENRICH] The PMT: the programme's PMT PID is one of the PAT's, so the
 * program_number maps back to the service_id and its ES loop names the main
 * video PID. [LATCHFIX] the loop also names the first audio PID, because the
 * HLS encoder pins both with `-map 0:i:0x...`. */
static void parse_pmt(struct xit_psi *psi, const uint8_t *s, size_t len)
{
    struct xit_psi_result *r = &psi->result;
    uint16_t program;
    uint16_t pmt_pid = 0u;
    size_t program_info_len;
    size_t pos;
    size_t i;
    uint16_t video_pid = 0u;
    uint16_t audio_pid = 0u;

    if (len < 12u) {
        return;
    }
    r->have_pmt = 1u;
    program = be16(&s[3]);
    program_info_len = (size_t)(be16(&s[10]) & 0x0FFFu);
    for (i = 0u; i < r->program_count; i++) {
        if (r->program_ids[i] == program) {
            pmt_pid = r->program_pmt_pids[i];
            break;
        }
    }
    pos = 12u + program_info_len;
    while (pos + 5u <= len - 4u) {
        uint8_t stream_type = s[pos];
        uint16_t elementary_pid = (uint16_t)(be16(&s[pos + 1u]) & 0x1FFFu);
        size_t es_info_len = (size_t)(be16(&s[pos + 3u]) & 0x0FFFu);

        if (is_video_stream_type(stream_type) != 0 && video_pid == 0u) {
            video_pid = elementary_pid;
        }
        if (is_audio_stream_type(stream_type) != 0 && audio_pid == 0u) {
            audio_pid = elementary_pid;
        }
        pos += 5u + es_info_len;
    }
    /* [ENRICH] Record the programme's video PID without creating a service:
     * SDT/EIT own service existence (FIX10's zero-service satellite SDT must
     * stay zero). A service that already exists is updated in place; one that
     * arrives later picks the PID up in find_or_add_service(). */
    for (i = 0u; i < r->program_count; i++) {
        if (r->program_ids[i] == program) {
            r->program_video_pids[i] = video_pid;
            r->program_audio_pids[i] = audio_pid;
            break;
        }
    }
    for (i = 0u; i < r->service_count; i++) {
        if (r->services[i].service_id == program) {
            if (pmt_pid != 0u) {
                r->services[i].pmt_pid = pmt_pid;
            }
            if (video_pid != 0u) {
                r->services[i].video_pid = video_pid;
            }
            if (audio_pid != 0u) {
                r->services[i].audio_pid = audio_pid;
            }
            break;
        }
    }
}

/* [GUIDE-SI-KEY] The guide/scan service types: digital television (0x01) and
 * the special/臨時 service (0xA1). Everything else a service_descriptor can
 * name -- digital audio (0x02), data (0xC0 and 1seg data), 1seg television
 * (0xA0), 1seg audio (0xA2), and the vendor's 0xA4 -- is not a programme a
 * guide/scan record should carry. Tuning is untouched: the filter only decides
 * which decoded services become records and guide events. */
static int service_type_is_guide(uint8_t service_type)
{
    return (service_type == 0x01u || service_type == 0xA1u) ? 1 : 0;
}

/* [GUIDE-SI-KEY] The service_descriptor's type from one SDT entry's
 * descriptor loop, or 0 when the section carried no 0x48. Kept separate from
 * parse_descriptors so the type is known before the record is added. */
static uint8_t descriptor_service_type(const uint8_t *d, size_t len)
{
    size_t pos = 0u;

    while (pos + 2u <= len) {
        uint8_t tag = d[pos];
        size_t dlen = d[pos + 1u];

        pos += 2u;
        if (dlen > len - pos) {
            return 0u;
        }
        if (tag == 0x48u && dlen >= 1u) {
            return d[pos];
        }
        pos += dlen;
    }
    return 0u;
}

/* [GHOSTDEDUP] SDT, both tables. Table 0x42 (actual TS) names the services on
 * the transponder being captured; table 0x46 (other TS) carries a network-wide
 * mention of the services on OTHER transponders. The old dispatch parsed only
 * 0x42, but the device-framed classifier below could not see the table id and
 * handed every 0x46 section to the vendor tail parser, which stored each
 * mention as a service on the visited frequency. That is the ghost: BS-TBS was
 * stored on five transponders, only one of which can ever collect its EIT or
 * tune it.
 *
 * A mention is still recorded, because a service that is never visited at
 * home must stay listed. It carries its home identity (the section's
 * transport_stream_id / original_network_id) instead of the visited
 * frequency, and the caller keys it by that identity. Only 0x42 may update the
 * capture's own TSID/network id: an 0x46 section describes a different TS and
 * would otherwise overwrite the row's identity. */
static void parse_sdt(struct xit_psi *psi, const uint8_t *s, size_t len)
{
    struct xit_psi_result *r = &psi->result;
    uint8_t table_id;
    uint16_t tsid;
    uint16_t onid;
    int actual;
    size_t pos;

    if (len < 11u) {
        return;
    }
    table_id = s[0];
    actual = (table_id == 0x42u) ? 1 : 0;
    tsid = be16(&s[3]);
    onid = be16(&s[8]);
    if (actual != 0) {
        if (r->have_tsid == 0u) {
            r->tsid = tsid;
            r->have_tsid = 1u;
        }
        r->network_id = onid;
        r->have_network_id = 1u;
        r->have_sdt_actual = 1u;
    }
    r->have_sdt = 1u;
    /* The service loop entry is five bytes: service_id(2), the reserved/EIT
     * flag byte, then running_status/free_CA_mode/descriptors_loop_length
     * (12 bits). */
    for (pos = 11u; pos + 5u <= len - 4u;) {
        uint16_t service_id = be16(&s[pos]);
        size_t dlen = (size_t)(be16(&s[pos + 3u]) & 0x0FFFu);
        uint8_t service_type = descriptor_service_type(&s[pos + 5u], dlen);
        struct xit_psi_service *service;

        pos += 5u;
        if (dlen > len - 4u - pos) {
            return;
        }
        service = find_or_add_service(r, service_id);
        if (service != NULL) {
            /* The actual table is authoritative when both tables named the
             * same id; a later 0x46 mention must not demote it. */
            if (actual != 0 || service->sdt_actual == 0u) {
                service->home_tsid = tsid;
                service->original_network_id = onid;
                service->sdt_actual = (uint8_t)actual;
                service->home_known = 1u;
            }
            parse_descriptors(service, 0, &s[pos], dlen);
            if (service_type != 0u) {
                uint8_t filtered =
                    (uint8_t)(service_type_is_guide(service_type) == 0 ? 1u : 0u);

                service->service_type = service_type;
                if (filtered != 0u && service->filtered == 0u) {
                    r->services_filtered++;
                }
                service->filtered = filtered;
            }
        }
        pos += dlen;
    }
}

/* [ENRICH] One BCD byte (0x42 -> 42); `*ok` is cleared when a nibble is not
 * a decimal digit, so a malformed field can never become midnight. */
static uint32_t bcd_byte(uint8_t byte, int *ok)
{
    uint8_t high = (uint8_t)(byte >> 4);
    uint8_t low = (uint8_t)(byte & 0x0Fu);

    if (high > 9u || low > 9u) {
        *ok = 0;
        return 0u;
    }
    return (uint32_t)(high * 10u + low);
}

/* [ENRICH] An EIT start_time (MJD 16 bits, then BCD hour/minute/second, all
 * JST) as Unix epoch seconds; 0 when the field is absent or implausible.
 * MJD 40587 is 1970-01-01, and JST is UTC+9, so the day count is shifted by
 * nine hours. */
static uint32_t eit_start_epoch(const uint8_t *start)
{
    uint32_t mjd = (uint32_t)be16(start);
    int ok = 1;
    uint32_t hour = bcd_byte(start[2], &ok);
    uint32_t minute = bcd_byte(start[3], &ok);
    uint32_t second = bcd_byte(start[4], &ok);
    int64_t days;
    int64_t epoch;

    if (ok == 0 || mjd < 40587u || mjd > 99999u || hour > 23u ||
        minute > 59u || second > 59u) {
        return 0u;
    }
    days = (int64_t)mjd - 40587;
    epoch = days * 86400 + (int64_t)hour * 3600 + (int64_t)minute * 60 +
            (int64_t)second - 9 * 3600;
    if (epoch <= 0 || epoch > (int64_t)0xFFFFFFFF) {
        return 0u;
    }
    return (uint32_t)epoch;
}

/* [ENRICH] An EIT duration (BCD hour/minute/second) in seconds. */
static uint32_t eit_duration_seconds(const uint8_t *duration)
{
    int ok = 1;
    uint32_t hour = bcd_byte(duration[0], &ok);
    uint32_t minute = bcd_byte(duration[1], &ok);
    uint32_t second = bcd_byte(duration[2], &ok);

    if (ok == 0 || hour > 23u || minute > 59u || second > 59u) {
        return 0u;
    }
    return hour * 3600u + minute * 60u + second;
}

static void parse_eit(struct xit_psi *psi, const uint8_t *s, size_t len)
{
    struct xit_psi_result *r = &psi->result;
    uint16_t service_id;
    size_t pos;

    if (len < 14u) {
        return;
    }
    service_id = be16(&s[3]);
    r->have_eit = 1u;
    /* [GUIDE-SI-KEY] A service whose SDT said it is not a TV/臨時 service is
     * not a guide record; its p/f text must not create one. */
    {
        const struct xit_psi_service *known =
            xit_psi_find_service(psi, service_id);

        if (known != NULL && known->filtered != 0u) {
            return;
        }
    }
    /* [ENRICHLIVE] EIT p/f is two sections per service: section_number 0 is
     * the present event and 1 is the following one. The live TBS multiplex
     * sends both, and the following section is often much longer than the
     * present one (1564 vs 466 bytes there). Parsing it as "the first event"
     * overwrote now_title/now_start with the *next* programme on every cycle,
     * so the stored row showed the wrong event even on a standard stream.
     * Only section 0 is the present event; a section 1 is evidence of EIT
     * (have_eit above) but never of now_*. */
    if (s[6] != 0x00u) {
        return;
    }
    /* Only the first event of the present section is the current one; a
     * second event inside it would be the following programme. */
    pos = 14u;
    if (pos + 12u > len - 4u) {
        return;
    }
    {
        size_t dlen = (size_t)(be16(&s[pos + 10u]) & 0x0FFFu);
        const uint8_t *desc = &s[pos + 12u];
        struct xit_psi_service *service;
        uint32_t start = eit_start_epoch(&s[pos + 2u]);
        uint32_t duration = eit_duration_seconds(&s[pos + 7u]);

        if (dlen > len - 4u - (pos + 12u)) {
            return;
        }
        service = find_or_add_service(r, service_id);
        if (service != NULL) {
            /* [ENRICH2] Every present/following section describes exactly
             * one event, and the section repeats while that event is current.
             * Clear the three text fields before parsing the descriptors so
             * a repeated section replaces its text instead of appending the
             * same 0x4E items a second time, and a section that omits a
             * descriptor cannot leave the previous event's text behind. */
            if (start != 0u) {
                service->now_title[0] = '\0';
                service->now_desc[0] = '\0';
            }
            service->now_desc_long[0] = '\0';
            service->start_time = start;
            service->duration = duration;
            service->have_now = (start != 0u) ? 1u : 0u;
            parse_descriptors(service, 1, desc, dlen);
        }
    }
}

/* [EPG] One schedule event's descriptor loop: short_event (name/text),
 * extended_event (assembled long text) and content (genre). The extended
 * items are appended segment by segment with the same helper the p/f view
 * uses, so a multi-segment description reads exactly like its now_* twin. */
static void parse_event_content(struct xit_psi_event *event, const uint8_t *d,
                                size_t len)
{
    size_t pos = 0u;

    while (pos + 2u <= len) {
        uint8_t tag = d[pos];
        size_t dlen = d[pos + 1u];

        pos += 2u;
        if (dlen > len - pos) {
            return;
        }
        if (tag == 0x4Du) {
            parse_short_event_descriptor(event->title, sizeof(event->title),
                                         event->desc, sizeof(event->desc),
                                         &d[pos], dlen);
        } else if (tag == 0x4Eu) {
            parse_extended_event_text(event->desc_long,
                                      sizeof(event->desc_long), &d[pos], dlen);
        } else if (tag == 0x54u) {
            if (dlen >= 1u) {
                event->genre = d[pos];
            }
            if (dlen >= 2u) {
                event->genre_user = d[pos + 1u];
            }
        }
        pos += dlen;
    }
}

/* [EPG] EIT schedule (tables 0x50..0x5F, own TS): every event of the section,
 * in wire order, decoded and handed to the sink. The event header is 12 bytes
 * (event_id, MJD+BCD start, BCD duration, running/free + 12-bit descriptor
 * loop length) and the section ends four CRC bytes before `len`. A malformed
 * loop length stops the section instead of reading past it. */
static void parse_eit_schedule(struct xit_psi *psi, const uint8_t *s,
                               size_t len)
{
    uint16_t service_id;
    size_t pos;
    size_t end;

    if (len < 14u) {
        return;
    }
    psi->result.have_eit = 1u;
    if (psi->event_sink == NULL) {
        return;
    }
    service_id = be16(&s[3]);
    /* [GUIDE-SI-KEY] Drop a non-TV service's schedule events before they
     * reach the ring. The service record itself stays flagged in the C result
     * for the fixture proof; the guide never sees it. */
    {
        const struct xit_psi_service *known =
            xit_psi_find_service(psi, service_id);

        if (known != NULL && known->filtered != 0u) {
            return;
        }
    }
    /* [GUIDE-SI-KEY] The schedule section's own SI identity and version live
     * in bytes 5 and 8..12 of the long-form header. */
    {
        uint16_t onid = be16(&s[10]);
        uint16_t tsid = be16(&s[8]);
        uint8_t version = (uint8_t)((s[5] >> 1) & 0x1Fu);

        end = len - 4u;
        pos = 14u;
        while (pos + 12u <= end) {
            size_t dlen = (size_t)(be16(&s[pos + 10u]) & 0x0FFFu);

            if (dlen > end - (pos + 12u)) {
                break;
            }
            {
                struct xit_psi_event event;

                (void)memset(&event, 0, sizeof(event));
                event.service_id = service_id;
                event.event_id = be16(&s[pos]);
                event.onid = onid;
                event.tsid = tsid;
                event.version = version;
                event.table_id = s[0];
                event.start_time = eit_start_epoch(&s[pos + 2u]);
                event.duration = eit_duration_seconds(&s[pos + 7u]);
                parse_event_content(&event, &s[pos + 12u], dlen);
                if (event.start_time != 0u) {
                    psi->event_sink(psi->event_ctx, &event);
                }
            }
            pos += 12u + dlen;
        }
    }
}

/* [GUIDE-VERSION] MPEG-2 PSI CRC32 (poly 0x04C11DB7, init 0xFFFFFFFF, no
 * final xor). A whole valid section, CRC included, hashes to zero. */
static uint32_t psi_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    int bit;

    for (i = 0u; i < len; i++) {
        crc ^= (uint32_t)data[i] << 24;
        for (bit = 0; bit < 8; bit++) {
            crc = ((crc & 0x80000000u) != 0u)
                      ? ((crc << 1) ^ 0x04C11DB7u)
                      : (crc << 1);
        }
    }
    return crc;
}

/* [GUIDE-VERSION] EIT sections are long-form and always carry a CRC. Validate
 * it before any parse so a corrupt or truncated section can only be counted,
 * never decoded into a wrong title/version. */
static int eit_section_crc_ok(const uint8_t *s, size_t len)
{
    if (len < 4u) {
        return 0;
    }
    return (psi_crc32(s, len) == 0u) ? 1 : 0;
}

static void dispatch_section(struct xit_psi *psi, uint16_t pid,
                             const uint8_t *s, size_t len)
{
    uint8_t table_id = s[0];

    switch (table_id) {
    case 0x00u:
        if (pid == 0x0000u) {
            parse_pat(psi, s, len);
        }
        break;
    case 0x02u:
        parse_pmt(psi, s, len);
        break;
    case 0x42u: /* SDT, actual TS */
    case 0x46u: /* SDT, other TS: a network-wide mention, keyed by home */
        if (pid == 0x0011u) {
            parse_sdt(psi, s, len);
        }
        break;
    case 0x4Eu: /* EIT present/following, actual TS */
        if (pid == 0x0012u) {
            if (eit_section_crc_ok(s, len) == 0) {
                psi->result.eit_crc_errors++;
                break;
            }
            psi->result.eit_sections++;
            parse_eit(psi, s, len);
        }
        break;
    default:
        /* [EPG] EIT schedule, own TS (0x50..0x5F). Cross-TS schedule (0x60+)
         * is deliberately not parsed: the brief scopes the guide to the mux
         * that is actually tuned. */
        if (table_id >= 0x50u && table_id <= 0x5Fu && pid == 0x0012u) {
            if (eit_section_crc_ok(s, len) == 0) {
                psi->result.eit_crc_errors++;
                break;
            }
            psi->result.eit_sections++;
            parse_eit_schedule(psi, s, len);
        }
        break;
    }
}

/* Appends payload bytes to the PID's section buffer. `stuffing` stops at the
 * first 0xFF byte when no section is in flight (MPEG stuffing). */
static void section_append(struct xit_psi *psi, struct xit_psi_section *sec,
                           const uint8_t *data, size_t len)
{
    size_t i;

    for (i = 0u; i < len; i++) {
        uint8_t byte = data[i];

        if (sec->active == 0u) {
            if (byte == 0xFFu) {
                return; /* stuffing: nothing follows in this packet */
            }
            sec->active = 1u;
            sec->len = 0u;
            sec->need = 0u;
        }
        if (sec->len >= XIT_PSI_MAX_SECTION) {
            sec->active = 0u;
            sec->len = 0u;
            return;
        }
        sec->buf[sec->len] = byte;
        sec->len++;
        if (sec->len == 3u) {
            size_t section_length =
                (size_t)(((size_t)(sec->buf[1] & 0x0Fu) << 8) | sec->buf[2]);

            sec->need = 3u + section_length;
            if (sec->need > XIT_PSI_MAX_SECTION) {
                sec->active = 0u;
                sec->len = 0u;
                sec->need = 0u;
                return;
            }
        }
        if (sec->need != 0u && sec->len >= sec->need) {
            dispatch_section(psi, sec->pid, sec->buf, sec->need);
            sec->active = 0u;
            sec->len = 0u;
            sec->need = 0u;
        }
    }
}

static struct xit_psi_section *find_section(struct xit_psi *psi, uint16_t pid,
                                            int create)
{
    size_t i;
    struct xit_psi_section *free_slot = NULL;

    for (i = 0u; i < XIT_PSI_MAX_PIDS; i++) {
        if (psi->sections[i].pid == pid) {
            return &psi->sections[i];
        }
        if (psi->sections[i].pid == 0u && free_slot == NULL) {
            free_slot = &psi->sections[i];
        }
    }
    if (create == 0 || free_slot == NULL) {
        return NULL;
    }
    free_slot->pid = pid;
    free_slot->active = 0u;
    free_slot->len = 0u;
    free_slot->need = 0u;
    return free_slot;
}

void xit_psi_init(struct xit_psi *psi)
{
    if (psi == NULL) {
        return;
    }
    (void)memset(psi, 0, sizeof(*psi));
    /* PIDs 0x0000, 0x0011 and 0x0012 are the fixed ones; PAT adds PMT PIDs
     * into the remaining slots. */
    psi->sections[0].pid = 0x0000u;
    psi->sections[1].pid = 0x0011u;
    psi->sections[2].pid = 0x0012u;
}

/* [FIX6] Both the standard 0x47 sync and the stick's wire 0x17 marker identify
 * a packet start. The parser never rewrites the caller's bytes; it only accepts
 * 0x17 as a sync and parses the rest of the header unchanged. */
static int psi_is_sync(uint8_t byte)
{
    return (byte == 0x47u || byte == 0x17u) ? 1 : 0;
}

/* [FIX6] Same grid rule as the core stream sink: the smallest offset at which
 * four consecutive 188-byte blocks start with a sync. Returns 188 when the
 * buffer does not show a grid. */
static size_t psi_find_grid(const uint8_t *data, size_t len)
{
    size_t o;

    if (len < 4u * 188u) {
        return 188u;
    }
    for (o = 0u; o < 188u; o++) {
        size_t k;

        for (k = 0u; k < 4u; k++) {
            if (psi_is_sync(data[o + k * 188u]) == 0) {
                break;
            }
        }
        if (k == 4u) {
            return o;
        }
    }
    return 188u;
}

/* First offset of a four-byte 0xFF stuffing run, or 188. */
static size_t psi_find_stuffing(const uint8_t *packet, size_t from)
{
    size_t i;

    for (i = from; i + 4u <= 188u; i++) {
        if (packet[i] == 0xFFu && packet[i + 1u] == 0xFFu &&
            packet[i + 2u] == 0xFFu && packet[i + 3u] == 0xFFu) {
            return i;
        }
    }
    return 188u;
}

/* True when a descriptor chain consumes exactly `len` bytes. */
static int psi_descriptors_valid(const uint8_t *p, size_t len)
{
    size_t pos = 0u;

    while (pos + 2u <= len) {
        uint8_t tag = p[pos];
        size_t dlen = p[pos + 1u];

        if (tag == 0xFFu || dlen > len - pos - 2u) {
            return 0;
        }
        pos += 2u + dlen;
    }
    return (pos == len) ? 1 : 0;
}

/* [FIX10] A device-framed SDT's clear tail is the first service's
 * descriptor_loop_length low byte at buf[0], the first descriptor tag at
 * buf[1], and the clear descriptor loop from buf[2]. The high nibble of the
 * 12-bit loop length is inside the opaque prefix, so any of the 16 candidates
 * may be the real one; a tail is plausible when at least one candidate forms a
 * valid descriptor chain. Used only to tell a device-framed packet from a
 * standard one, never to parse. */
static int psi_vendor_sdt_tail_plausible(const uint8_t *buf, size_t len)
{
    size_t hi;

    if (len < 3u || buf[1] != 0x48u) {
        return 0;
    }
    for (hi = 0u; hi < 16u; hi++) {
        size_t dloop = (hi << 8) | buf[0];

        if (dloop == 0u || 1u + dloop > len) {
            continue;
        }
        if (psi_descriptors_valid(&buf[1], dloop) != 0) {
            return 1;
        }
    }
    return 0;
}

/* The device's PSI framing: the TS header (4 bytes), one byte after it, and a
 * 16-byte non-TS prefix whose section header is not in the clear. The clear
 * service/program loop starts at byte 21; the
 * ch24 sample carries a constant null block and content-dependent PSI blocks).
 * A standard packet has the expected table_id at the pointer target, so this
 * predicate is false for it and the standard path below is unchanged. */
/* [EPG] A standard EIT section is not only the p/f table 0x4E: the schedule
 * tables 0x50..0x5F (own TS) and 0x60..0x6F (other TS) are standard sections
 * too. Before this predicate, a schedule section whose table_id was not 0x4E
 * was classified as the device's vendor framing and dropped by the clear-tail
 * parser, so the guide never saw it.
 *
 * The table_id alone is not enough: in the captured ch24 packet the pointer
 * target happens to hold 0x6A, so a table-id range test would misread the
 * device's opaque prefix as a standard section (it did, and the fixture's
 * have_eit went to 0). A real section must also carry the syntax indicator
 * and a plausible EIT header: a valid MJD and BCD time in its first event. */
static int psi_standard_eit_section(const uint8_t *packet, size_t so)
{
    uint8_t table;
    uint8_t b1;
    size_t section_length;
    size_t pos;
    uint32_t mjd;
    int ok = 1;

    if (so + 14u + 12u > 188u) {
        return 0;
    }
    table = packet[so];
    if (table < 0x4Eu || table > 0x6Fu) {
        return 0;
    }
    b1 = packet[so + 1u];
    if ((b1 & 0x80u) == 0u) {
        return 0; /* section_syntax_indicator */
    }
    section_length = ((size_t)(b1 & 0x0Fu) << 8) | packet[so + 2u];
    if (section_length < 11u) {
        return 0;
    }
    pos = so + 14u;
    mjd = (uint32_t)be16(&packet[pos + 2u]);
    if (mjd < 40587u || mjd > 99999u) {
        return 0;
    }
    {
        static const uint8_t limits[3] = {23u, 59u, 59u};
        size_t k;

        for (k = 0u; k < 3u; k++) {
            uint8_t byte = packet[pos + 4u + k];

            if ((byte >> 4) > 9u || (byte & 0x0Fu) > 9u ||
                (uint32_t)((byte >> 4) * 10u + (byte & 0x0Fu)) > limits[k]) {
                ok = 0;
            }
        }
    }
    return ok;
}

/* [GHOSTDEDUP] A standard SDT section, table 0x42 (actual) or 0x46 (other).
 * Both are standard PSI; before this predicate the classifier knew only 0x42,
 * so every 0x46 packet fell through to the device-framed tail parser. The
 * table id alone is not enough (the device's opaque prefix can hold 0x46 at a
 * random offset), so the section header and the first service loop entry must
 * also fit the packet. */
static int psi_standard_sdt_section(const uint8_t *packet, size_t so)
{
    uint8_t table;
    uint8_t b1;
    size_t section_length;
    size_t dlen;
    size_t pos;

    if (so + 11u + 5u > 188u) {
        return 0;
    }
    table = packet[so];
    if (table != 0x42u && table != 0x46u) {
        return 0;
    }
    b1 = packet[so + 1u];
    if ((b1 & 0x80u) == 0u) {
        return 0; /* section_syntax_indicator */
    }
    section_length = ((size_t)(b1 & 0x0Fu) << 8) | packet[so + 2u];
    /* A section may legitimately span packets (a network-wide SDT is long),
     * so only the section header and the first loop entry must be inside this
     * packet; the assembler carries the rest. */
    if (section_length < 9u || section_length > 4093u) {
        return 0;
    }
    pos = so + 11u;
    dlen = (size_t)(be16(&packet[pos + 3u]) & 0x0FFFu);
    if (5u + dlen > section_length) {
        return 0;
    }
    return 1;
}

static int psi_expected_table(uint16_t pid, uint8_t expected, uint8_t table_id)
{
    (void)pid;
    return (table_id == expected) ? 1 : 0;
}

static int psi_vendor_packet(const struct xit_psi *psi, const uint8_t *packet,
                             uint16_t pid)
{
    uint8_t expected;
    size_t payload_off = 4u;
    uint8_t afc;
    size_t so;
    size_t i;

    /* A standard section already in flight keeps the standard path: the
     * pointer bytes are its tail, even when the new section at the pointer is a
     * different table. */
    for (i = 0u; i < XIT_PSI_MAX_PIDS; i++) {
        if (psi->sections[i].pid == pid && psi->sections[i].active != 0u) {
            return 0;
        }
    }

    if (pid == 0x0000u) {
        expected = 0x00u;
    } else if (pid == 0x0011u) {
        expected = 0x42u;
    } else if (pid == 0x0012u) {
        expected = 0x4Eu;
    } else {
        int pmt = 0;

        for (i = 3u; i < XIT_PSI_MAX_PIDS; i++) {
            if (psi->sections[i].pid == pid) {
                pmt = 1;
                break;
            }
        }
        if (pmt == 0) {
            return 0;
        }
        expected = 0x02u;
    }

    if ((packet[1] & 0x40u) == 0u) {
        /* Continuation. A standard section in flight keeps the standard path;
         * otherwise this is the device's clear continuation payload. */
        for (i = 0u; i < XIT_PSI_MAX_PIDS; i++) {
            if (psi->sections[i].pid == pid) {
                return (psi->sections[i].active != 0u) ? 0 : 1;
            }
        }
        return 1;
    }

    afc = (uint8_t)((packet[3] >> 4) & 0x03u);
    if (afc == 0x00u || afc == 0x02u) {
        return 0; /* let the standard path decide */
    }
    if (afc == 0x03u) {
        payload_off = 5u + packet[4];
        if (payload_off >= 188u) {
            return 0;
        }
    }

    /* [FIX10] Two stronger signals than the pointer-target byte, which the
     * device's opaque prefix can accidentally satisfy. On the BS-15 (NHK BS)
     * SDT packet the opaque byte at packet[4] is 0x64, so the old test read a
     * pointer of 100 and found the expected table_id 0x42 at packet[105] --
     * but the real section is device-framed, and the standard assembler then
     * consumed a bogus 970-byte section. A standard packet with pointer_field
     * 0 starts its section at packet[5]; a device-framed packet cannot, because
     * packet[5..19] are opaque. And a device-framed SDT carries the clear
     * descriptor_loop_length low byte at packet[20] with the first
     * service_descriptor tag (0x48) at packet[21]. */
    if (pid == 0x0011u) {
        size_t sdt_so = payload_off + 1u + packet[payload_off];

        if (psi_standard_sdt_section(packet, sdt_so) != 0) {
            return 0;
        }
    }
    if (packet[4] == 0u && pid == 0x0012u && packet[5] >= 0x4Eu &&
        packet[5] <= 0x6Fu) {
        return 0;
    }
    if (packet[4] == 0u && psi_expected_table(pid, expected, packet[5]) != 0) {
        return 0;
    }
    if (pid == 0x0011u &&
        psi_vendor_sdt_tail_plausible(&packet[20], 188u - 20u) != 0) {
        return 1;
    }

    so = payload_off + 1u + packet[payload_off];
    if (pid == 0x0012u) {
        return (so < 188u && psi_standard_eit_section(packet, so) != 0) ? 0 : 1;
    }
    if (so < 188u && psi_expected_table(pid, expected, packet[so]) != 0) {
        return 0;
    }
    return 1;
}

/* PAT clear program loop. The section header and the first two entries are in
 * the 16-byte prefix; the entries at 21.. are clear and the four CRC bytes are
 * the last four before the stuffing run. */
static void psi_vendor_pat(struct xit_psi *psi, const uint8_t *packet)
{
    size_t stuffing = psi_find_stuffing(packet, 21u);
    size_t end;
    size_t pos;

    if (stuffing < 25u) {
        return;
    }
    end = stuffing - 4u;
    for (pos = 21u; pos + 4u <= end; pos += 4u) {
        uint16_t program = be16(&packet[pos]);
        uint16_t pid = (uint16_t)(be16(&packet[pos + 2u]) & 0x1FFFu);

        if (program == 0u || pid == 0x1FFFu) {
            continue; /* network PID / stuffing */
        }
        add_pmt_pid(psi, pid);
    }
    psi->result.have_pat = 1u;
}

/* [FIX7] Scans for the first plausible SDT service header at or after `from`:
 * a non-zero service_id, an 8-bit descriptor_loop_length that fits, a valid
 * descriptor chain, and a service_descriptor (0x48) in that chain. Used to
 * recover the first service's loop end when the single clear length byte of
 * the device's opaque prefix does not describe a valid chain. Returns 0 when
 * no such header is in the buffer. */
static size_t psi_vendor_find_service(const uint8_t *buf, size_t len,
                                      size_t from)
{
    size_t pos;

    for (pos = from; pos + 5u <= len; pos++) {
        uint16_t sid = be16(&buf[pos]);
        size_t dlen;
        size_t k;

        if (sid == 0u || sid == 0xFFFFu) {
            continue;
        }
        dlen = buf[pos + 4u];
        if (dlen == 0u || pos + 5u + dlen > len) {
            continue;
        }
        if (psi_descriptors_valid(&buf[pos + 5u], dlen) == 0) {
            continue;
        }
        for (k = 0u; k + 2u <= dlen;) {
            if (buf[pos + 5u + k] == 0x48u) {
                return pos;
            }
            k += 2u + buf[pos + 5u + k + 1u];
        }
    }
    return 0u;
}

/* [FIX10] One candidate parse of the clear SDT tail for a given 12-bit first
 * descriptor_loop_length. Returns 1 when the candidate's descriptor chain is
 * valid; `count` is the number of identified services that follow it, `end` is
 * where the service loop stopped and `complete` says the tail ended at a
 * stuffing byte, a CRC boundary or a non-service header. Nothing is added to
 * the result: this is the scoring pass. */
static int psi_vendor_sdt_scan(const uint8_t *buf, size_t len, size_t dloop,
                               size_t *count, size_t *end, int *complete)
{
    size_t pos;

    if (dloop == 0u || 1u + dloop > len ||
        psi_descriptors_valid(&buf[1], dloop) == 0) {
        return 0;
    }
    *count = 0u;
    *complete = 0;
    pos = 1u + dloop;
    while (pos + 5u <= len) {
        uint16_t sid;
        size_t dlen;

        if (buf[pos] == 0xFFu) {
            *complete = 1;
            break;
        }
        sid = be16(&buf[pos]);
        if (sid == 0u || sid == 0xFFFFu) {
            *complete = 1;
            break;
        }
        dlen = buf[pos + 4u];
        if (dlen == 0xFFu) {
            *complete = 1; /* four CRC bytes then stuffing */
            break;
        }
        if (pos + 5u + dlen > len) {
            break; /* incomplete: the rest is in the next packet */
        }
        if (psi_descriptors_valid(&buf[pos + 5u], dlen) == 0) {
            *complete = 1; /* CRC or the next section, not a service */
            break;
        }
        (*count)++;
        pos += 5u + dlen;
    }
    if (pos + 4u == len) {
        *complete = 1; /* the CRC ends the section exactly at the buffer end */
    }
    *end = pos;
    return 1;
}

/* Parses the buffered clear SDT tail. `tail[0]` is the first service's
 * descriptor_loop_length low byte; the service loop that follows is the only
 * part of the SDT the device leaves in the clear (the 11-byte section header
 * and the first service's five-byte header are inside its opaque prefix).
 *
 * The first service's service_id is not recoverable, so it is deliberately not
 * emitted as a service: FIX6 recorded it as service_id 0, which put a phantom
 * entry in every channel's list. Its descriptor loop is still parsed to find
 * where the identified services start.
 *
 * [FIX10] The descriptor_loop_length is 12 bits: the low byte is the clear
 * byte at tail[0], but the high nibble lives in the opaque prefix. The old
 * parser assumed the high nibble was zero. On satellite a single-service
 * section can have a loop longer than 255 bytes (the sample's J SPORTS 4
 * section is 291 bytes), so the old 8-bit length stopped in the middle of the
 * descriptor loop and misread a descriptor tag as a service header. The real
 * length is recovered by trying all 16 high nibbles and keeping the candidate
 * that identifies the most services, then the one that ends at a section
 * boundary, then the longest. A genuinely wrong low byte still falls back to
 * psi_vendor_find_service().
 *
 * The tail is re-parsed from the start on every packet, so a section that
 * spans TS packets simply completes when the continuation bytes arrive. */
static void psi_vendor_sdt_parse(struct xit_psi *psi)
{
    const uint8_t *buf = psi->sdt_tail;
    size_t len = psi->sdt_tail_len;
    size_t dloop = 0u;
    size_t best_count = 0u;
    size_t pos;
    int complete = 0;
    int best_complete = 0;
    int found = 0;
    size_t hi;

    if (len == 0u) {
        return;
    }
    for (hi = 0u; hi < 16u; hi++) {
        size_t count;
        size_t end;
        int cand_complete;
        size_t cand_dloop = (hi << 8) | buf[0];

        if (psi_vendor_sdt_scan(buf, len, cand_dloop, &count, &end,
                                &cand_complete) == 0) {
            continue;
        }
        if (found == 0 || count > best_count ||
            (count == best_count && cand_complete > best_complete) ||
            (count == best_count && cand_complete == best_complete &&
             cand_dloop > dloop)) {
            dloop = cand_dloop;
            best_count = count;
            best_complete = cand_complete;
            found = 1;
        }
    }
    if (found == 0) {
        size_t next = psi_vendor_find_service(buf, len, 1u);

        if (next == 0u) {
            return; /* not enough of the section yet */
        }
        dloop = next - 1u;
    }
    pos = 1u + dloop;
    complete = 0;
    while (pos + 5u <= len) {
        uint16_t sid;
        size_t dlen;
        struct xit_psi_service *service;

        if (buf[pos] == 0xFFu) {
            complete = 1;
            break;
        }
        sid = be16(&buf[pos]);
        if (sid == 0u || sid == 0xFFFFu) {
            complete = 1;
            break;
        }
        dlen = buf[pos + 4u];
        if (dlen == 0xFFu) {
            complete = 1; /* four CRC bytes then stuffing */
            break;
        }
        if (pos + 5u + dlen > len) {
            return; /* incomplete: the rest is in the next packet */
        }
        if (psi_descriptors_valid(&buf[pos + 5u], dlen) == 0) {
            complete = 1; /* CRC or the next section, not a service */
            break;
        }
        service = find_or_add_service(&psi->result, sid);
        if (service != NULL) {
            parse_descriptors(service, 0, &buf[pos + 5u], dlen);
        }
        pos += 5u + dlen;
    }
    if (pos + 4u == len) {
        complete = 1; /* the CRC ends the section exactly at the buffer end */
    }
    psi->result.have_sdt = 1u;
    /* The device framing hides the table id, so the vendor tail parser cannot
     * tell 0x42 from 0x46. It is the only observer on that path; do not stall
     * the capture waiting for a table it can never identify. */
    psi->result.have_sdt_actual = 1u;
    if (complete != 0) {
        psi->sdt_open = 0u;
    }
}

static void psi_vendor_sdt_start(struct xit_psi *psi, const uint8_t *packet)
{
    size_t n = 188u - 20u;

    if (n > sizeof(psi->sdt_tail)) {
        n = sizeof(psi->sdt_tail);
    }
    (void)memcpy(psi->sdt_tail, &packet[20], n);
    psi->sdt_tail_len = n;
    psi->sdt_open = 1u;
    psi->sdt_cc = (uint8_t)(packet[3] & 0x0Fu);
    psi_vendor_sdt_parse(psi);
}

static void psi_vendor_sdt_continue(struct xit_psi *psi, const uint8_t *packet)
{
    size_t room;
    size_t n = 188u - 4u;
    uint8_t cc = (uint8_t)(packet[3] & 0x0Fu);

    if (psi->sdt_open == 0u) {
        return;
    }
    /* [FIX10] Only the next continuity counter can continue this section. On
     * the satellite sample the first long SDT start (J SPORTS 4, CC 3) is
     * followed by a PID 0x11 packet with CC 2 -- a lost/out-of-order packet --
     * and appending its stuffing bytes made the parser declare a complete SDT
     * with zero services. A continuity break drops the section instead. */
    if (cc != (uint8_t)((psi->sdt_cc + 1u) & 0x0Fu)) {
        psi->sdt_open = 0u;
        psi->sdt_tail_len = 0u;
        return;
    }
    psi->sdt_cc = cc;
    room = sizeof(psi->sdt_tail) - psi->sdt_tail_len;
    if (n > room) {
        n = room;
    }
    if (n == 0u) {
        return;
    }
    (void)memcpy(&psi->sdt_tail[psi->sdt_tail_len], &packet[4], n);
    psi->sdt_tail_len += n;
    psi_vendor_sdt_parse(psi);
}

/* EIT clear payload. The event header (and therefore the service_id and the
 * event descriptor loop position) is inside the device's non-TS prefix, so the
 * parser records the EIT evidence flag and does not fabricate a title from
 * arbitrary 0x4D bytes in the clear data. A standard EIT stream still goes
 * through parse_eit() and extracts short-event titles. */
static void psi_vendor_eit(struct xit_psi *psi)
{
    psi->result.have_eit = 1u;
}

static void psi_parse_vendor(struct xit_psi *psi, const uint8_t *packet,
                             uint16_t pid)
{
    if (pid == 0x0000u) {
        psi_vendor_pat(psi, packet);
    } else if (pid == 0x0011u) {
        /* [FIX7] A section start carries the opaque prefix; a continuation
         * carries the plain tail of the same section from byte 4. */
        if ((packet[1] & 0x40u) != 0u) {
            psi_vendor_sdt_start(psi, packet);
        } else {
            psi_vendor_sdt_continue(psi, packet);
        }
    } else if (pid == 0x0012u) {
        psi_vendor_eit(psi);
    } else {
        psi->result.have_pmt = 1u;
    }
}

/* Device-framed PAT/PMT/ECM scanner.  The device
 * replaces the pointer field and the first 15 section bytes with a 16-byte
 * opaque block (packet[4..19]); section byte 15 is clear at packet[20] and the
 * clear section tail starts at packet[21].  The section header, table id and
 * CRC are therefore not observable, so the scanner closes the structure from
 * the clear tail instead: a PAT loop that ends exactly at the CRC/stuffing
 * boundary, a PMT whose CA descriptor position is uniquely determined by the
 * following descriptor chain and ES loop, and a clear ECM packet on the
 * descriptor's PID.  This is the same framing xit_psi uses for the scan's
 * vendor PAT/SDT (FIX6/FIX7/FIX10), moved into one place so the gate and the
 * scan cannot drift apart. */

/* One ES loop: 5-byte header + descriptors.  A section that continues in the
 * next packet may end mid-entry; that is accepted only after at least one
 * complete entry has been seen. */
static int psi_vendor_es_loop(const uint8_t *p, size_t len, size_t *entries)
{
    size_t pos = 0u;
    size_t n = 0u;

    while (pos + 5u <= len) {
        uint8_t stream_type = p[pos];
        uint16_t pid;
        size_t es_info;

        if (stream_type == 0xFFu) {
            break;
        }
        pid = (uint16_t)((((uint16_t)p[pos + 1u] & 0x1Fu) << 8) | p[pos + 2u]);
        if (pid >= 0x2000u) {
            return 0;
        }
        es_info = (size_t)(((uint16_t)p[pos + 3u] & 0x0Fu) << 8) | p[pos + 4u];
        if (pos + 5u + es_info > len) {
            break; /* the rest is in the next packet */
        }
        if (psi_descriptors_valid(&p[pos + 5u], es_info) == 0) {
            return 0;
        }
        n++;
        pos += 5u + es_info;
    }
    if (entries != NULL) {
        *entries = n;
    }
    return (n != 0u) ? 1 : 0;
}

/* The clear PAT program loop: 4-byte entries from packet[21] to the CRC at
 * packet[stuffing-4].  The two program entries that live in the opaque block
 * are not recoverable and are simply absent; the clear ones are enough to name
 * a PMT PID. */
static int psi_vendor_gate_pat(const uint8_t *packet,
                               struct xit_psi_vendor_gate *gate)
{
    size_t stuffing;
    size_t end;
    size_t pos;
    size_t count = 0u;

    if (packet[4] == 0x00u) {
        return 0; /* a standard pointer_field packet, not the device framing */
    }
    /* A standard-shaped packet whose pointer target is a PAT is a corrupt
     * standard section (the CRC path already rejected it), not the device
     * framing.  Do not reinterpret its bytes as a clear program loop. */
    if (packet[4] < 184u && packet[5u + packet[4]] == 0x00u) {
        return 0;
    }
    stuffing = psi_find_stuffing(packet, 21u);
    if (stuffing >= 188u || stuffing < 25u) {
        return 0;
    }
    end = stuffing - 4u; /* first CRC byte */
    if (end < 25u) {
        return 0;
    }
    for (pos = 21u; pos + 4u <= end; pos += 4u) {
        uint16_t program = be16(&packet[pos]);
        uint16_t pid = (uint16_t)(be16(&packet[pos + 2u]) & 0x1FFFu);

        if (program == 0u || pid == 0x1FFFu) {
            continue;
        }
        if (gate->program_count < XIT_PSI_MAX_PIDS) {
            gate->programs[gate->program_count] = program;
            gate->pmt_pids[gate->program_count] = pid;
            gate->program_count++;
        }
        count++;
    }
    if (count == 0u) {
        return 0;
    }
    gate->have_pat = 1u;
    return 1;
}

/* The clear PMT tail.  Section byte 15 (packet[20]) is the low byte of the CA
 * descriptor's CA_system_id and section bytes 16..17 (packet[21..22]) are its
 * CA_PID (the ECM PID); both are clear because the CA descriptor is the first
 * program descriptor.  The CA descriptor itself is assumed to be the standard
 * 6-byte B-CAS form (tag 09, length 04); the following program-info
 * descriptors start at section byte 18 (packet[23]).  The ES loop start is the
 * unique offset at which those descriptors end and a valid ES loop begins. */
static int psi_vendor_gate_pmt(const uint8_t *packet, uint16_t card_ca,
                               struct xit_psi_vendor_gate *gate)
{
    const uint8_t *sec = packet + 5u;
    size_t stuffing;
    size_t es_end;
    size_t p;
    size_t candidates = 0u;
    size_t best_p = 0u;
    size_t best_entries = 0u;
    uint16_t ca_low;
    uint16_t ecm_pid;

    if (packet[4] == 0x00u) {
        return 0;
    }
    if (packet[4] < 184u && packet[5u + packet[4]] == 0x02u) {
        return 0; /* a corrupt standard PMT, not the device framing */
    }
    stuffing = psi_find_stuffing(packet, 20u);
    if (stuffing < 188u) {
        if (stuffing < 29u) {
            return 0;
        }
        es_end = stuffing - 9u; /* section byte of the CRC */
    } else {
        es_end = 180u; /* the section continues in the next packet */
    }
    if (es_end <= 18u) {
        return 0;
    }
    ca_low = sec[15];
    if ((uint16_t)(card_ca & 0xFFu) != ca_low) {
        return 0;
    }
    ecm_pid = (uint16_t)(be16(&sec[16]) & 0x1FFFu);
    if (ecm_pid == 0u || ecm_pid == 0x1FFFu) {
        return 0;
    }
    for (p = 18u; p + 5u <= es_end; p++) {
        size_t entries = 0u;

        if (psi_descriptors_valid(&sec[18], p - 18u) == 0) {
            continue;
        }
        if (psi_vendor_es_loop(&sec[p], es_end - p, &entries) == 0) {
            continue;
        }
        candidates++;
        if (entries > best_entries) {
            best_entries = entries;
            best_p = p;
        }
    }
    if (candidates != 1u) {
        return 0; /* absent or ambiguous: never guess a CA descriptor */
    }
    (void)best_p;
    gate->have_pmt = 1u;
    gate->have_ca = 1u;
    gate->ca_system = ca_low;
    gate->ecm_pid = ecm_pid;
    return 1;
}

static int psi_vendor_gate_ecm(const uint8_t *packet)
{
    size_t i;
    size_t nonzero = 0u;

    if ((packet[1] & 0x40u) == 0u) {
        return 0;
    }
    for (i = 21u; i < 188u; i++) {
        if (packet[i] != 0xFFu && packet[i] != 0x00u) {
            nonzero++;
        }
    }
    return (nonzero >= 4u) ? 1 : 0;
}

int xit_psi_vendor_gate_scan(const uint8_t *data, size_t len,
                             uint16_t card_ca,
                             struct xit_psi_vendor_gate *out)
{
    struct xit_psi_vendor_gate gate;
    size_t off;
    size_t i;

    if (out == NULL) {
        return 0;
    }
    (void)memset(&gate, 0, sizeof(gate));
    gate.clear = 1u;
    if (data == NULL || len < 188u) {
        *out = gate;
        return 0;
    }

    /* PAT pass. */
    for (off = 0u; off + 188u <= len; off += 188u) {
        const uint8_t *packet = data + off;
        uint16_t pid;
        uint8_t sc;

        if (psi_is_sync(packet[0]) == 0) {
            continue;
        }
        pid = (uint16_t)((((uint16_t)packet[1] & 0x1Fu) << 8) | packet[2]);
        if (pid != 0x0000u) {
            continue;
        }
        sc = (uint8_t)((packet[3] >> 6) & 0x03u);
        if (sc != 0u) {
            gate.clear = 0u;
            continue;
        }
        if ((packet[1] & 0x40u) != 0u) {
            (void)psi_vendor_gate_pat(packet, &gate);
        }
    }
    if (gate.have_pat == 0u) {
        *out = gate;
        return 0;
    }

    /* PMT pass: the first PAT-named PID that yields the CA chain wins. */
    for (i = 0u; i < gate.program_count; i++) {
        uint16_t pmt_pid = gate.pmt_pids[i];

        for (off = 0u; off + 188u <= len; off += 188u) {
            const uint8_t *packet = data + off;
            uint16_t pid;
            uint8_t sc;

            if (psi_is_sync(packet[0]) == 0) {
                continue;
            }
            pid = (uint16_t)((((uint16_t)packet[1] & 0x1Fu) << 8) |
                             packet[2]);
            if (pid != pmt_pid) {
                continue;
            }
            sc = (uint8_t)((packet[3] >> 6) & 0x03u);
            if (sc != 0u) {
                gate.clear = 0u;
                continue;
            }
            if ((packet[1] & 0x40u) == 0u) {
                continue;
            }
            if (psi_vendor_gate_pmt(packet, card_ca, &gate) != 0) {
                break;
            }
        }
    }
    if (gate.have_pmt == 0u || gate.ecm_pid == 0u) {
        *out = gate;
        return 0;
    }

    /* ECM pass: a clear packet on the CA descriptor's PID. */
    for (off = 0u; off + 188u <= len; off += 188u) {
        const uint8_t *packet = data + off;
        uint16_t pid;
        uint8_t sc;

        if (psi_is_sync(packet[0]) == 0) {
            continue;
        }
        pid = (uint16_t)((((uint16_t)packet[1] & 0x1Fu) << 8) | packet[2]);
        if (pid != gate.ecm_pid) {
            continue;
        }
        sc = (uint8_t)((packet[3] >> 6) & 0x03u);
        if (sc != 0u) {
            gate.clear = 0u;
            continue;
        }
        if (psi_vendor_gate_ecm(packet) != 0) {
            gate.have_ecm = 1u;
        }
    }
    *out = gate;
    return (gate.have_pat != 0u && gate.have_pmt != 0u &&
            gate.have_ca != 0u && gate.have_ecm != 0u &&
            gate.clear != 0u)
               ? 1
               : 0;
}

static void psi_feed_packets(struct xit_psi *psi, const uint8_t *data,
                             size_t len)
{
    size_t offset;

    for (offset = 0u; offset + 188u <= len; offset += 188u) {
        const uint8_t *packet = &data[offset];
        uint8_t b1;
        uint8_t b3;
        uint16_t pid;
        uint8_t afc;
        size_t payload_off = 4u;
        const uint8_t *payload;
        size_t payload_len;
        struct xit_psi_section *sec;

        if (psi_is_sync(packet[0]) == 0) {
            continue;
        }
        b1 = packet[1];
        pid = (uint16_t)((((uint16_t)b1 & 0x1Fu) << 8) | packet[2]);
        sec = find_section(psi, pid, 0);
        if (sec == NULL) {
            continue;
        }
        b3 = packet[3];
        if ((b3 & 0xC0u) != 0u) {
            continue; /* transport-scrambled payload: not PSI */
        }
        afc = (uint8_t)((b3 >> 4) & 0x03u);
        if (afc == 0x02u) {
            continue; /* adaptation field only */
        }
        if (afc == 0x03u) {
            size_t adaptation_len = packet[4];

            payload_off = 5u + adaptation_len;
            if (payload_off >= 188u) {
                continue;
            }
        }

        /* [FIX6] The device's PSI framing is not a standard section at the
         * pointer target; parse its clear loop instead of feeding the section
         * assembler a bogus table id. */
        if (psi_vendor_packet(psi, packet, pid) != 0) {
            psi_parse_vendor(psi, packet, pid);
            continue;
        }

        payload = &packet[payload_off];
        payload_len = 188u - payload_off;
        if ((b1 & 0x40u) != 0u) {
            size_t pointer = payload[0];
            size_t rest;

            if (pointer > payload_len - 1u) {
                sec->active = 0u;
                sec->len = 0u;
                continue;
            }
            if (pointer != 0u && sec->active != 0u) {
                section_append(psi, sec, &payload[1], pointer);
            }
            /* A new section starts here: any incomplete old one is dropped. */
            sec->active = 0u;
            sec->len = 0u;
            sec->need = 0u;
            rest = payload_len - 1u - pointer;
            section_append(psi, sec, &payload[1u + pointer], rest);
        } else if (sec->active != 0u) {
            section_append(psi, sec, payload, payload_len);
        }
    }
}

/* Processes a run that is already on the packet grid, completing a carried
 * packet first and keeping the trailing fragment for the next feed. */
static void psi_feed_run(struct xit_psi *psi, const uint8_t *data, size_t len)
{
    size_t whole;
    size_t tail;

    if (psi->carry_len != 0u) {
        size_t need = 188u - psi->carry_len;

        if (len < need) {
            (void)memcpy(&psi->carry[psi->carry_len], data, len);
            psi->carry_len += len;
            return;
        }
        (void)memcpy(&psi->carry[psi->carry_len], data, need);
        psi_feed_packets(psi, psi->carry, 188u);
        psi->carry_len = 0u;
        data += need;
        len -= need;
    }

    whole = len - (len % 188u);
    if (whole != 0u) {
        psi_feed_packets(psi, data, whole);
        data += whole;
        len -= whole;
    }
    tail = len;
    if (tail != 0u) {
        (void)memcpy(psi->carry, data, tail);
        psi->carry_len = tail;
    }
}

void xit_psi_feed(struct xit_psi *psi, const uint8_t *data, size_t len)
{
    size_t skip = 0u;

    if (psi == NULL || data == NULL) {
        return;
    }
    if (psi->aligned != 0u) {
        psi_feed_run(psi, data, len);
        return;
    }

    /* A feed that starts with a sync is already on the grid: process it now,
     * which is the FIX5 behaviour for every packet-at-a-time test. */
    if (len != 0u && psi_is_sync(data[0]) != 0) {
        psi->aligned = 1u;
        psi_feed_run(psi, data, len);
        return;
    }

    /* A raw mid-packet first feed: hold bytes until four packets are available
     * so a short chunk cannot lock the parser to a false grid. */
    {
        size_t need = sizeof(psi->probe) - psi->probe_len;
        size_t take = (len < need) ? len : need;

        (void)memcpy(&psi->probe[psi->probe_len], data, take);
        psi->probe_len += take;
        data += take;
        len -= take;
    }
    if (psi->probe_len < sizeof(psi->probe)) {
        return;
    }
    skip = psi_find_grid(psi->probe, psi->probe_len);
    if (skip >= 188u) {
        skip = 0u; /* not a TS grid: keep the FIX5 behaviour */
    }
    psi->aligned = 1u;
    psi_feed_run(psi, &psi->probe[skip], psi->probe_len - skip);
    psi->probe_len = 0u;
    if (len != 0u) {
        psi_feed_run(psi, data, len);
    }
}

/* [GUIDE-SI-KEY] The services a guide/scan record may carry: every decoded
 * service minus the non-TV ones. Completion and readiness follow the kept
 * count, so a data-only mux does not end a capture with an empty record list. */
static size_t psi_kept_service_count(const struct xit_psi *psi)
{
    size_t count = 0u;
    size_t i;

    for (i = 0u; i < psi->result.service_count; i++) {
        if (psi->result.services[i].filtered == 0u) {
            count++;
        }
    }
    return count;
}

int xit_psi_complete(const struct xit_psi *psi)
{
    if (psi == NULL) {
        return 0;
    }
    /* [FIX10] PAT + PMT + SDT is not enough: a satellite SDT section can carry
     * only the service whose id is inside the device's opaque prefix. That
     * section parses as an SDT with zero identified services, and the scan's
     * early exit then stopped the 5 s capture with services[] empty. The
     * capture must keep going until the SDT has actually named a service. */
    return (psi->result.have_pat != 0u && psi->result.have_pmt != 0u &&
            psi->result.have_sdt != 0u &&
            psi->result.have_sdt_actual != 0u &&
            psi_kept_service_count(psi) != 0u)
               ? 1
               : 0;
}

const struct xit_psi_result *xit_psi_result(const struct xit_psi *psi)
{
    return (psi != NULL) ? &psi->result : NULL;
}

const struct xit_psi_service *xit_psi_find_service(const struct xit_psi *psi,
                                                   uint16_t service_id)
{
    size_t i;

    if (psi == NULL) {
        return NULL;
    }
    for (i = 0u; i < psi->result.service_count; i++) {
        if (psi->result.services[i].service_id == service_id) {
            return &psi->result.services[i];
        }
    }
    return NULL;
}

void xit_psi_set_event_sink(struct xit_psi *psi, xit_psi_event_fn sink,
                            void *ctx)
{
    if (psi == NULL) {
        return;
    }
    psi->event_sink = sink;
    psi->event_ctx = ctx;
}

void xit_psi_event_table_init(struct xit_psi_event_table *table,
                              struct xit_psi_event *items, size_t cap)
{
    if (table == NULL) {
        return;
    }
    (void)memset(table, 0, sizeof(*table));
    table->items = items;
    table->cap = cap;
}

/* [EPG] Same event identity: the guide store's merge key. */
static int event_same_key(const struct xit_psi_event *a,
                          const struct xit_psi_event *b)
{
    return (a->service_id == b->service_id && a->event_id == b->event_id &&
            a->start_time == b->start_time)
               ? 1
               : 0;
}

/* [EPG] Same identity and same decoded content: a repeating section, not a
 * new event. */
static int event_same_content(const struct xit_psi_event *a,
                              const struct xit_psi_event *b)
{
    return (event_same_key(a, b) != 0 && a->duration == b->duration &&
            a->genre == b->genre && a->genre_user == b->genre_user &&
            a->version == b->version && a->table_id == b->table_id &&
            strcmp(a->title, b->title) == 0 && strcmp(a->desc, b->desc) == 0 &&
            strcmp(a->desc_long, b->desc_long) == 0)
               ? 1
               : 0;
}

/* [TITLEFIX] A schedule event is broadcast more than once. The day-table copy
 * (0x50..0x57) usually carries the short_event_descriptor (0x4D), while the
 * far-horizon copy of the same event (0x58..0x5F) can carry only the extended
 * descriptor (0x4E) -- and a sub-service's copy carries no text at all. The
 * old full-slot replace let that later copy erase the title the earlier copy
 * had already decoded (the observed ~30% primary loss). Keep the non-empty
 * text of the stored copy when the new copy omits it; a non-empty corrected
 * value still wins. */
static struct xit_psi_event event_keep_text(const struct xit_psi_event *stored,
                                            const struct xit_psi_event *fresh)
{
    struct xit_psi_event merged = *fresh;

    if (merged.title[0] == '\0') {
        (void)memcpy(merged.title, stored->title, sizeof(merged.title));
    }
    if (merged.desc[0] == '\0') {
        (void)memcpy(merged.desc, stored->desc, sizeof(merged.desc));
    }
    if (merged.desc_long[0] == '\0') {
        (void)memcpy(merged.desc_long, stored->desc_long,
                     sizeof(merged.desc_long));
    }
    if (merged.genre == 0u) {
        merged.genre = stored->genre;
        merged.genre_user = stored->genre_user;
    }
    return merged;
}

void xit_psi_event_table_add(struct xit_psi_event_table *table,
                             const struct xit_psi_event *event)
{
    struct xit_psi_event *slot;
    size_t i;

    if (table == NULL || event == NULL || table->items == NULL ||
        table->cap == 0u) {
        return;
    }
    table->seen++;
    for (i = 0u; i < table->count; i++) {
        struct xit_psi_event merged;

        if (event_same_key(&table->items[i], event) == 0) {
            continue;
        }
        /* [GUIDE-VERSION] A re-seen copy whose EIT version is older than the
         * stored one is stale: it must not be allowed to replace newer text,
         * even when its own text is non-empty. Same or newer merges field-wise
         * below (and a text-less newer copy still keeps the stored text). */
        if (event->version < table->items[i].version &&
            event->table_id == table->items[i].table_id &&
            event->table_id != 0u) {
            table->stale++;
            return;
        }
        merged = event_keep_text(&table->items[i], event);
        if (event_same_content(&table->items[i], &merged) != 0) {
            return; /* an unchanged repeat keeps its slot and sequence */
        }
        table->items[i] = merged;
        table->items[i].seq = ++table->last_seq;
        table->changed++;
        return;
    }
    /* A new event: the next ring slot, reusing the oldest when full. */
    slot = &table->items[table->next];
    *slot = *event;
    slot->seq = ++table->last_seq;
    table->next = (table->next + 1u) % table->cap;
    if (table->count < table->cap) {
        table->count++;
    }
    table->changed++;
}
