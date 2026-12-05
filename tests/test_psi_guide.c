/* test_psi_guide.c - [EPG] the EIT schedule parser and its bounded event ring.
 *
 * Covers the brief's unit gates for Part 1: schedule tables 0x50..0x5F are
 * parsed event by event, a multi-event section yields every event, the
 * extended_event_descriptor assembles across segments (the standard 6-byte
 * header: number, last, language, length_of_items), the MJD + BCD JST start
 * converts to the right Unix second, the content descriptor's genre nibble is
 * carried, the p/f table never reaches the sink, and the ring dedupes an
 * unchanged repeat while replacing changed text.
 */
#include "test.h"

#include "xit/xit_psi.h"

static const uint8_t arib_alnum[3] = {0x1Bu, 0x28u, 0x42u};

static void put16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
}

static size_t put_arib(uint8_t *dst, const char *text)
{
    size_t len = strlen(text);

    (void)memcpy(dst, arib_alnum, sizeof(arib_alnum));
    (void)memcpy(&dst[sizeof(arib_alnum)], text, len);
    return sizeof(arib_alnum) + len;
}

static uint32_t crc32_mpeg(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    int bit;

    for (i = 0u; i < len; i++) {
        crc ^= (uint32_t)data[i] << 24;
        for (bit = 0; bit < 8; bit++) {
            crc = ((crc & 0x80000000u) != 0u) ? ((crc << 1) ^ 0x04C11DB7u)
                                              : (crc << 1);
        }
    }
    return crc;
}

static size_t make_section(uint8_t *out, uint8_t table, const uint8_t *body,
                           size_t body_len)
{
    size_t section_length = body_len + 4u;
    uint32_t crc;

    out[0] = table;
    out[1] = (uint8_t)(0xB0u | ((section_length >> 8) & 0x0Fu));
    out[2] = (uint8_t)(section_length & 0xFFu);
    (void)memcpy(&out[3], body, body_len);
    crc = crc32_mpeg(out, 3u + body_len);
    out[3u + body_len] = (uint8_t)(crc >> 24);
    out[4u + body_len] = (uint8_t)(crc >> 16);
    out[5u + body_len] = (uint8_t)(crc >> 8);
    out[6u + body_len] = (uint8_t)crc;
    return 3u + section_length;
}

static void make_packet(uint8_t *packet, uint16_t pid, const uint8_t *section,
                        size_t section_len)
{
    (void)memset(packet, 0xFF, 188u);
    packet[0] = 0x47u;
    packet[1] = (uint8_t)(0x40u | ((pid >> 8) & 0x1Fu));
    packet[2] = (uint8_t)(pid & 0xFFu);
    packet[3] = 0x10u;
    packet[4] = 0x00u;
    (void)memcpy(&packet[5], section, section_len);
}

/* One short_event descriptor and one extended_event descriptor. */
static size_t put_short(uint8_t *out, const char *title, const char *text)
{
    size_t title_len = sizeof(arib_alnum) + strlen(title);
    size_t text_len = sizeof(arib_alnum) + strlen(text);
    size_t dlen = 3u + 1u + title_len + 1u + text_len;
    size_t n = 0u;

    out[n++] = 0x4Du;
    out[n++] = (uint8_t)dlen;
    out[n++] = 'j';
    out[n++] = 'p';
    out[n++] = 'n';
    out[n++] = (uint8_t)title_len;
    n += put_arib(&out[n], title);
    out[n++] = (uint8_t)text_len;
    n += put_arib(&out[n], text);
    return n;
}

static size_t put_extended(uint8_t *out, int number, int last,
                           const char *label, const char *text,
                           const char *free_text)
{
    size_t label_len = sizeof(arib_alnum) + strlen(label);
    size_t text_len = sizeof(arib_alnum) + strlen(text);
    size_t free_len = sizeof(arib_alnum) + strlen(free_text);
    size_t items_len = (1u + label_len) + (1u + text_len);
    size_t dlen = 1u + 3u + 1u + items_len + 1u + free_len;
    size_t n = 0u;

    out[n++] = 0x4Eu;
    out[n++] = (uint8_t)dlen;
    out[n++] = (uint8_t)(((number & 0x0F) << 4) | (last & 0x0F));
    out[n++] = 'j';
    out[n++] = 'p';
    out[n++] = 'n';
    out[n++] = (uint8_t)items_len;
    out[n++] = (uint8_t)label_len;
    n += put_arib(&out[n], label);
    out[n++] = (uint8_t)text_len;
    n += put_arib(&out[n], text);
    out[n++] = (uint8_t)free_len;
    n += put_arib(&out[n], free_text);
    return n;
}

static size_t put_genre(uint8_t *out, uint8_t genre, uint8_t user)
{
    out[0] = 0x54u;
    out[1] = 0x02u;
    out[2] = genre;
    out[3] = user;
    return 4u;
}

/* A two-event EIT schedule section. Event 1 carries a split extended
 * descriptor plus a genre; event 2 is short only. */
static size_t build_schedule(uint8_t *section, uint16_t service,
                             const char *title1, const char *title2,
                             uint32_t start)
{
    uint8_t body[512];
    uint8_t desc[256];
    size_t n = 0u;
    size_t d = 0u;
    size_t loop_at;
    uint32_t jst = start + 9u * 3600u;
    uint32_t day = jst / 86400u;
    uint32_t sod = jst % 86400u;
    uint16_t mjd = (uint16_t)(40587u + day);
    uint32_t hour = sod / 3600u;
    uint32_t minute = (sod / 60u) % 60u;
    uint32_t second = sod % 60u;

    put16(&body[n], service);
    n += 2u;
    body[n++] = 0xC1u;
    body[n++] = 0x00u;
    body[n++] = 0x00u;
    put16(&body[n], 0x4011u);
    n += 2u;
    put16(&body[n], 0x0001u);
    n += 2u;
    body[n++] = 0x00u;
    body[n++] = 0x50u;

    /* Event 1: MJD + BCD start, BCD duration 03:05:00. */
    put16(&body[n], 0x0001u);
    n += 2u;
    body[n++] = (uint8_t)(mjd >> 8);
    body[n++] = (uint8_t)mjd;
    body[n++] = (uint8_t)(((hour / 10u) << 4) | (hour % 10u));
    body[n++] = (uint8_t)(((minute / 10u) << 4) | (minute % 10u));
    body[n++] = (uint8_t)(((second / 10u) << 4) | (second % 10u));
    body[n++] = 0x03u;
    body[n++] = 0x05u;
    body[n++] = 0x00u;
    loop_at = n;
    n += 2u;
    d += put_short(&desc[d], title1, "Short one");
    d += put_extended(&desc[d], 0, 1, "label a", "Item one", "");
    d += put_extended(&desc[d], 1, 1, "label b", "Item two", "Trailer");
    d += put_genre(&desc[d], 0x72u, 0x05u);
    (void)memcpy(&body[n], desc, d);
    put16(&body[loop_at], (uint16_t)(0xF000u | d));
    n += d;

    /* Event 2: 00:30:00 duration, short only. */
    put16(&body[n], 0x0002u);
    n += 2u;
    body[n++] = (uint8_t)(mjd >> 8);
    body[n++] = (uint8_t)mjd;
    body[n++] = (uint8_t)(((hour / 10u) << 4) | (hour % 10u));
    body[n++] = (uint8_t)(((minute / 10u) << 4) | (minute % 10u));
    body[n++] = (uint8_t)(((second / 10u) << 4) | (second % 10u));
    body[n++] = 0x00u;
    body[n++] = 0x30u;
    body[n++] = 0x00u;
    d = put_short(desc, title2, "Short two");
    put16(&body[n], (uint16_t)(0xF000u | d));
    n += 2u;
    (void)memcpy(&body[n], desc, d);
    n += d;

    return make_section(section, 0x50u, body, n);
}

/* [GUIDE-VERSION] Refresh the section's trailing CRC after a test mutates a
 * header byte (table id or version). */
static void refresh_section_crc(uint8_t *section, size_t len)
{
    uint32_t crc = crc32_mpeg(section, len - 4u);

    section[len - 4u] = (uint8_t)(crc >> 24);
    section[len - 3u] = (uint8_t)(crc >> 16);
    section[len - 2u] = (uint8_t)(crc >> 8);
    section[len - 1u] = (uint8_t)crc;
}

/* [GUIDE-VERSION] Rewrite the section's version_number (bits 5..1 of byte 5)
 * and refresh the CRC so the parser still accepts the section. */
static void set_section_version(uint8_t *section, size_t len, uint8_t version)
{
    section[5] = (uint8_t)(0xC0u | ((uint32_t)(version & 0x1Fu) << 1) | 1u);
    refresh_section_crc(section, len);
}

static struct xit_psi_event_table g_table;
static struct xit_psi_event g_events[8];

static void sink(void *ctx, const struct xit_psi_event *event)
{
    xit_psi_event_table_add((struct xit_psi_event_table *)ctx, event);
}

static void reset_table(void)
{
    (void)memset(g_events, 0, sizeof(g_events));
    xit_psi_event_table_init(&g_table, g_events, 8u);
}

/* 2026-11-13 04:55:00 JST: MJD 61357, the same instant the p/f fixtures use. */
#define START_20261113_0455 1794513300u

TEST_CASE(schedule_section_yields_every_event)
{
    struct xit_psi psi;
    uint8_t section[512];
    uint8_t packet[188];
    size_t len;

    TEST_BEGIN("schedule_section_yields_every_event");
    reset_table();
    xit_psi_init(&psi);
    xit_psi_set_event_sink(&psi, sink, &g_table);
    len = build_schedule(section, 0x0400u, "First", "Second",
                         START_20261113_0455);
    make_packet(packet, 0x0012u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));

    XIT_CHECK_INT(g_table.count, 2u);
    XIT_CHECK_INT(g_events[0].service_id, 0x0400u);
    XIT_CHECK_INT(g_events[0].event_id, 0x0001u);
    XIT_CHECK_INT(g_events[0].start_time, START_20261113_0455);
    XIT_CHECK_INT(g_events[0].duration, 3u * 3600u + 5u * 60u);
    XIT_CHECK_STR(g_events[0].title, "First");
    XIT_CHECK_STR(g_events[0].desc, "Short one");
    XIT_CHECK_STR(g_events[0].desc_long, "Item one / Item two / Trailer");
    XIT_CHECK_INT(g_events[0].genre, 0x72u);
    XIT_CHECK_INT(g_events[0].genre_user, 0x05u);
    XIT_CHECK_INT(g_events[1].event_id, 0x0002u);
    XIT_CHECK_STR(g_events[1].title, "Second");
    XIT_CHECK_INT(g_events[1].duration, 30u * 60u);
}

TEST_CASE(schedule_tables_0x51_to_0x5f_parse)
{
    struct xit_psi psi;
    uint8_t section[512];
    uint8_t packet[188];
    size_t len;

    TEST_BEGIN("schedule_tables_0x51_to_0x5f_parse");
    reset_table();
    xit_psi_init(&psi);
    xit_psi_set_event_sink(&psi, sink, &g_table);
    len = build_schedule(section, 0x0401u, "Day two", "Later",
                         START_20261113_0455 + 86400u);
    section[0] = 0x5Bu; /* the fifth day's schedule table */
    refresh_section_crc(section, len);
    make_packet(packet, 0x0012u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(g_table.count, 2u);
    XIT_CHECK_INT(g_events[0].service_id, 0x0401u);
}

TEST_CASE(present_following_never_reaches_the_sink)
{
    struct xit_psi psi;
    uint8_t section[512];
    uint8_t packet[188];
    size_t len;

    TEST_BEGIN("present_following_never_reaches_the_sink");
    reset_table();
    xit_psi_init(&psi);
    xit_psi_set_event_sink(&psi, sink, &g_table);
    len = build_schedule(section, 0x0400u, "Now", "Next",
                         START_20261113_0455);
    section[0] = 0x4Eu; /* present/following, not schedule */
    refresh_section_crc(section, len);
    make_packet(packet, 0x0012u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(g_table.count, 0u);
    XIT_CHECK_INT(xit_psi_result(&psi)->have_eit, 1u);
}

TEST_CASE(an_unchanged_repeat_keeps_its_slot_and_sequence)
{
    struct xit_psi psi;
    uint8_t section[512];
    uint8_t packet[188];
    size_t len;
    uint32_t seq;

    TEST_BEGIN("an_unchanged_repeat_keeps_its_slot_and_sequence");
    reset_table();
    xit_psi_init(&psi);
    xit_psi_set_event_sink(&psi, sink, &g_table);
    len = build_schedule(section, 0x0400u, "First", "Second",
                         START_20261113_0455);
    make_packet(packet, 0x0012u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    seq = g_events[0].seq;
    XIT_CHECK(seq != 0u);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(g_table.count, 2u);
    XIT_CHECK_INT(g_events[0].seq, seq);
    XIT_CHECK_INT(g_table.changed, 2u); /* two events, no third change */
    XIT_CHECK_INT(g_table.seen, 4u);    /* both sections were seen twice */
}

TEST_CASE(changed_text_replaces_the_event_and_bumps_its_sequence)
{
    struct xit_psi psi;
    uint8_t section[512];
    uint8_t packet[188];
    size_t len;
    uint32_t seq;

    TEST_BEGIN("changed_text_replaces_the_event_and_bumps_its_sequence");
    reset_table();
    xit_psi_init(&psi);
    xit_psi_set_event_sink(&psi, sink, &g_table);
    len = build_schedule(section, 0x0400u, "First", "Second",
                         START_20261113_0455);
    make_packet(packet, 0x0012u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    seq = g_events[0].seq;

    len = build_schedule(section, 0x0400u, "Corrected", "Second",
                         START_20261113_0455);
    make_packet(packet, 0x0012u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(g_table.count, 2u);
    XIT_CHECK_STR(g_events[0].title, "Corrected");
    XIT_CHECK(g_events[0].seq > seq);
}

TEST_CASE(the_ring_reuses_the_oldest_slot_when_full)
{
    struct xit_psi_event items[2];
    struct xit_psi_event_table table;
    struct xit_psi_event event;
    uint32_t i;

    TEST_BEGIN("the_ring_reuses_the_oldest_slot_when_full");
    (void)memset(items, 0, sizeof(items));
    xit_psi_event_table_init(&table, items, 2u);
    for (i = 0u; i < 3u; i++) {
        (void)memset(&event, 0, sizeof(event));
        event.service_id = 0x0400u;
        event.event_id = (uint16_t)(i + 1u);
        event.start_time = START_20261113_0455 + i * 60u;
        event.duration = 60u;
        (void)strcpy(event.title, "E");
        xit_psi_event_table_add(&table, &event);
    }
    XIT_CHECK_INT(table.count, 2u);
    XIT_CHECK_INT(table.next, 1u);
    /* Slots hold events 3 and 2 (event 1 was reused). */
    XIT_CHECK_INT(table.items[0].event_id, 3u);
    XIT_CHECK_INT(table.items[1].event_id, 2u);
    XIT_CHECK_INT(table.seen, 3u);
}

/* [GUIDE-SI-KEY] The schedule section's header supplies the SI identity: the
 * transport_stream_id (0x4011 here) and original_network_id (1 here). */
TEST_CASE(the_si_identity_and_version_come_from_the_eit_header)
{
    struct xit_psi psi;
    uint8_t section[512];
    uint8_t packet[188];
    size_t len;

    TEST_BEGIN("the_si_identity_and_version_come_from_the_eit_header");
    reset_table();
    xit_psi_init(&psi);
    xit_psi_set_event_sink(&psi, sink, &g_table);
    len = build_schedule(section, 0x0400u, "First", "Second",
                         START_20261113_0455);
    set_section_version(section, len, 5u);
    make_packet(packet, 0x0012u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(g_table.count, 2u);
    XIT_CHECK_INT(g_events[0].tsid, 0x4011u);
    XIT_CHECK_INT(g_events[0].onid, 0x0001u);
    XIT_CHECK_INT(g_events[0].version, 5u);
    XIT_CHECK_INT(g_events[1].version, 5u);
    XIT_CHECK_INT(xit_psi_result(&psi)->eit_crc_errors, 0u);
}

/* [GUIDE-VERSION] An older EIT version is stale and must not replace newer
 * text; same/newer still merges. */
TEST_CASE(an_older_eit_version_is_stale_and_cannot_replace_newer_text)
{
    struct xit_psi psi;
    uint8_t section[512];
    uint8_t packet[188];
    size_t len;
    uint32_t seq;

    TEST_BEGIN("an_older_eit_version_is_stale_and_cannot_replace_newer_text");
    reset_table();
    xit_psi_init(&psi);
    xit_psi_set_event_sink(&psi, sink, &g_table);
    len = build_schedule(section, 0x0400u, "V5", "Second",
                         START_20261113_0455);
    set_section_version(section, len, 5u);
    make_packet(packet, 0x0012u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_STR(g_events[0].title, "V5");
    XIT_CHECK_INT(g_events[0].version, 5u);
    XIT_CHECK_INT(g_events[0].table_id, 0x50u);
    seq = g_events[0].seq;

    /* Older version, different non-empty text: ignored, sequence unchanged. */
    len = build_schedule(section, 0x0400u, "V4", "Second",
                         START_20261113_0455);
    set_section_version(section, len, 4u);
    make_packet(packet, 0x0012u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_STR(g_events[0].title, "V5");
    XIT_CHECK_INT(g_events[0].version, 5u);
    XIT_CHECK_INT(g_events[0].seq, seq);
    XIT_CHECK_INT(g_table.stale, 2u);

    /* Same version with empty text keeps the stored title. */
    len = build_schedule(section, 0x0400u, "", "Second",
                         START_20261113_0455);
    set_section_version(section, len, 5u);
    make_packet(packet, 0x0012u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_STR(g_events[0].title, "V5");

    /* Newer version corrects it. */
    len = build_schedule(section, 0x0400u, "V6", "Second",
                         START_20261113_0455);
    set_section_version(section, len, 6u);
    make_packet(packet, 0x0012u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_STR(g_events[0].title, "V6");
    XIT_CHECK_INT(g_events[0].version, 6u);
    XIT_CHECK(g_events[0].seq > seq);
}

/* [GUIDE-VERSION] A failed MPEG-2 CRC drops the section before it can reach
 * the sink; the drop is counted in the parse stats. Both EIT families (p/f
 * 0x4E and schedule 0x50+) are validated. */
TEST_CASE(a_failed_eit_crc_is_dropped_and_counted)
{
    struct xit_psi psi;
    uint8_t section[512];
    uint8_t packet[188];
    size_t len;

    TEST_BEGIN("a_failed_eit_crc_is_dropped_and_counted");
    reset_table();
    xit_psi_init(&psi);
    xit_psi_set_event_sink(&psi, sink, &g_table);
    len = build_schedule(section, 0x0400u, "Corrupt", "Second",
                         START_20261113_0455);
    section[30] ^= 0x5Au; /* inside the descriptor data, after the CRC was set */
    make_packet(packet, 0x0012u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(g_table.count, 0u);
    XIT_CHECK_INT(xit_psi_result(&psi)->eit_crc_errors, 1u);
    XIT_CHECK_INT(xit_psi_result(&psi)->eit_sections, 0u);

    /* A bad p/f section is counted too and never touches have_eit. */
    len = build_schedule(section, 0x0400u, "Corrupt now", "Next",
                         START_20261113_0455);
    section[0] = 0x4Eu;
    section[30] ^= 0x5Au;
    make_packet(packet, 0x0012u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(xit_psi_result(&psi)->eit_crc_errors, 2u);
    XIT_CHECK_INT(xit_psi_result(&psi)->have_eit, 0u);

    /* A valid schedule section still parses after the drops. */
    len = build_schedule(section, 0x0400u, "Recovered", "Second",
                         START_20261113_0455);
    make_packet(packet, 0x0012u, section, len);
    xit_psi_feed(&psi, packet, sizeof(packet));
    XIT_CHECK_INT(g_table.count, 2u);
    XIT_CHECK_STR(g_events[0].title, "Recovered");
    XIT_CHECK_INT(xit_psi_result(&psi)->eit_crc_errors, 2u);
    XIT_CHECK_INT(xit_psi_result(&psi)->eit_sections, 1u);
}

/* [GUIDE-RING] Full-cycle ch22 regression: 342 unique events across
 * 0x50..0x5F in a 1024-slot table, followed by an identical repeat cycle
 * (0 seq bumps / 0 evictions) and an extended-only (0x58) copy of event #0
 * (event_keep_text preserves its original title). */
TEST_CASE(ch22_342_event_cycle_keeps_all_events_and_no_repeat_churn)
{
    static struct xit_psi_event events[1024];
    struct xit_psi_event_table table;
    struct xit_psi psi;
    uint8_t section[512];
    uint8_t packet[188];
    uint32_t pass;
    uint32_t k;
    uint32_t seq_after_first;
    size_t len;

    TEST_BEGIN("ch22_342_event_cycle_keeps_all_events_and_no_repeat_churn");
    xit_psi_event_table_init(&table, events, 1024u);
    xit_psi_init(&psi);
    xit_psi_set_event_sink(&psi, sink, &table);

    seq_after_first = 0u;
    for (pass = 0u; pass < 2u; pass++) {
        for (k = 0u; k < 342u; k++) {
            uint8_t body[160];
            uint8_t desc[96];
            char title[32];
            char desc_txt[32];
            uint16_t sid = (uint16_t)(0x0408u + (k / 114u));
            uint32_t jst = START_20261113_0455 + k * 1800u + 9u * 3600u;
            uint16_t mjd = (uint16_t)(40587u + jst / 86400u);
            uint32_t sod = jst % 86400u;
            uint32_t hour = sod / 3600u;
            uint32_t minute = (sod / 60u) % 60u;
            uint32_t second = sod % 60u;
            size_t n = 0u;
            size_t d;

            (void)snprintf(title, sizeof(title), "Ch22 Title %u", (unsigned)k);
            (void)snprintf(desc_txt, sizeof(desc_txt), "Ch22 Desc %u",
                           (unsigned)k);
            d = put_short(desc, title, desc_txt);
            put16(&body[n], sid);
            n += 2u;
            body[n++] = 0xC1u;
            body[n++] = 0x00u;
            body[n++] = 0x00u;
            put16(&body[n], 0x1234u); /* tsid */
            n += 2u;
            put16(&body[n], 0x7FE8u); /* onid */
            n += 2u;
            body[n++] = 0x00u;
            body[n++] = 0x50u;
            put16(&body[n], (uint16_t)(k + 1u));
            n += 2u;
            body[n++] = (uint8_t)(mjd >> 8);
            body[n++] = (uint8_t)mjd;
            body[n++] = (uint8_t)(((hour / 10u) << 4) | (hour % 10u));
            body[n++] = (uint8_t)(((minute / 10u) << 4) | (minute % 10u));
            body[n++] = (uint8_t)(((second / 10u) << 4) | (second % 10u));
            body[n++] = 0x00u;
            body[n++] = 0x30u;
            body[n++] = 0x00u;
            body[n++] = (uint8_t)(d >> 8);
            body[n++] = (uint8_t)d;
            (void)memcpy(&body[n], desc, d);
            n += d;
            len = make_section(section, (uint8_t)(0x50u + (k % 16u)), body, n);
            make_packet(packet, 0x0012u, section, len);
            xit_psi_feed(&psi, packet, sizeof(packet));
        }
        if (pass == 0u) {
            XIT_CHECK_INT(table.count, 342u);
            XIT_CHECK_INT(table.seen, 342u);
            seq_after_first = table.last_seq;
            XIT_CHECK_INT(seq_after_first, 342u);
        } else {
            XIT_CHECK_INT(table.count, 342u);
            XIT_CHECK_INT(table.last_seq, seq_after_first);
        }
    }

    /* Extended-only (0x58) copy of event #0 (no 0x4D short descriptor):
     * event #0 must still be in slot 0 and retain its original title. */
    {
        uint8_t body[128];
        size_t pos = 0u;
        uint8_t desc_len;

        put16(&body[0], 0x0408u);
        body[2] = 0xC3u;
        body[3] = 0x00u;
        body[4] = 0x00u;
        put16(&body[5], 0x1234u);
        put16(&body[7], 0x7FE8u);
        body[9] = 0x00u;
        body[10] = 0x58u;
        pos = 11u;
        put16(&body[pos], 1u); /* event_id 1 = event #0 */
        body[pos + 2u] = 0xEFu; /* MJD 61357 */
        body[pos + 3u] = 0xADu;
        body[pos + 4u] = 0x04u; /* 04:55:00 */
        body[pos + 5u] = 0x55u;
        body[pos + 6u] = 0x00u;
        body[pos + 7u] = 0x00u;
        body[pos + 8u] = 0x30u;
        body[pos + 9u] = 0x00u;
        desc_len = 8u;
        body[pos + 10u] = (uint8_t)(desc_len >> 8);
        body[pos + 11u] = desc_len;
        pos += 12u;
        body[pos++] = 0x4Eu; /* extended_event_descriptor */
        body[pos++] = 6u;
        body[pos++] = 0x00u;
        body[pos++] = 'j';
        body[pos++] = 'p';
        body[pos++] = 'n';
        body[pos++] = 0u;
        body[pos++] = 0u;
        len = make_section(section, 0x58u, body, pos);
        make_packet(packet, 0x0012u, section, len);
        xit_psi_feed(&psi, packet, sizeof(packet));
    }
    XIT_CHECK_INT(table.count, 342u);
    XIT_CHECK_STR(events[0].title, "Ch22 Title 0");
}

TEST_MAIN_BEGIN()
    RUN(schedule_section_yields_every_event);
    RUN(schedule_tables_0x51_to_0x5f_parse);
    RUN(present_following_never_reaches_the_sink);
    RUN(an_unchanged_repeat_keeps_its_slot_and_sequence);
    RUN(changed_text_replaces_the_event_and_bumps_its_sequence);
    RUN(the_ring_reuses_the_oldest_slot_when_full);
    RUN(the_si_identity_and_version_come_from_the_eit_header);
    RUN(an_older_eit_version_is_stale_and_cannot_replace_newer_text);
    RUN(a_failed_eit_crc_is_dropped_and_counted);
    RUN(ch22_342_event_cycle_keeps_all_events_and_no_repeat_churn);
TEST_MAIN_END()
