/* xit_psi.h - [FIX5] the small PSI/SI collector used by the scan's service
 * discovery: PAT + PMT + SDT + EIT present/following.
 *
 * The scan tunes a frequency, waits for a lock, and then wants to know what is
 * on it. This module is the smallest parser that answers that question:
 *
 *   - PAT  (PID 0x0000, table 0x00): transport_stream_id and the PMT PIDs;
 *   - PMT  (the PAT's PMT PIDs, table 0x02): proves the programme's tables are
 *     present and names the main video elementary PID;
 *   - SDT  (PID 0x0011, table 0x42, actual TS): service_id, service_name and
 *     provider_name from the service_descriptor (0x48);
 *   - EIT  (PID 0x0012, table 0x4E, present/following actual TS): the *present*
 *     section (section_number 0) only -- the following event (section_number 1)
 *     is a different programme and must never replace it -- with the current
 *     event's short_event_descriptor (0x4D) event_name as now_title and its
 *     text as now_desc, plus the extended_event_descriptor (0x4E) item text
 *     as now_desc_long.
 *
 * Everything else is ignored: no EPG schedule harvesting, no descriptor other
 * than 0x48/0x4D, no CAT/NIT/TOT, no CRC validation (the sections are
 * collected as they arrive; a corrupt section can only produce wrong text, not
 * a wrong lock verdict, because the lock verdict comes from the demod).
 *
 * # Input shape
 *
 * The parser consumes 188-byte MPEG-TS packets with the standard 0x47 sync
 * byte. The stack's captured wire format carries 0x17 in byte 0 and the core
 * stream repairs it to 0x47 before the sink sees it (xit_stream.c), so both
 * the runner and the server hand this module already-normalised packets.
 * Packets are processed in order; a packet whose sync byte is not 0x47 is
 * skipped, and a transport-scrambled packet (transport_scrambling_control
 * != 0) is skipped because its payload cannot be parsed. PSI sections are
 * never scrambled in ISDB-T/ISDB-S (only PES payloads are), so a scrambled
 * packet carrying PSI would be a malformed stream.
 *
 * # Text
 *
 * [FIX7] SI text is ARIB STD-B24 and is decoded to UTF-8 by xit_arib.c, so
 * `services[].service_name`, `provider_name`, `now_title`, `now_desc` and
 * `now_desc_long` are valid UTF-8
 * for the runner JSON, the FFI ABI and the server JSON/UI. A DVB-style
 * encoding selector byte (0x01..0x14) keeps the historical pass-through: the
 * selector is dropped and the remaining bytes are copied with control bytes
 * turned into spaces. ISDB text is ARIB and does not use that selector.
 */
#ifndef XIT_PSI_H
#define XIT_PSI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bounds. 96 covers a whole BS/CS network's SDT-other mentions seen from one
 * transponder (the 2026-11-17 BS-1 capture names 66 unique services); the
 * scan needs every mention to place it by its home TSID. A section longer
 * than XIT_PSI_MAX_SECTION is dropped rather than truncated. */
#define XIT_PSI_MAX_SERVICES 96u
#define XIT_PSI_SERVICE_NAME_MAX 64u
#define XIT_PSI_PROVIDER_NAME_MAX 64u
#define XIT_PSI_NOW_TITLE_MAX 96u
/* [ENRICH2] The short_event_descriptor's text field is the current
 * programme's description; the extended_event_descriptor's item texts are its
 * best-effort long form. Both are decoded to UTF-8 and bounded here. */
#define XIT_PSI_NOW_DESC_MAX 512u
#define XIT_PSI_NOW_DESC_LONG_MAX 1536u
/* [ENRICHLIVE] 4096 is the MPEG-2 long-section ceiling (3-byte header plus a
 * 12-bit section_length of at most 4093). 1024 was below a real EIT p/f
 * section: the live TBS multiplex carries a 1564-byte following section, and
 * its 466-byte present section can grow past 1024 when a broadcaster fills the
 * extended_event_descriptor. Dropping those sections silently loses a whole
 * service's now_* fields, so the buffer covers the format's own maximum. */
#define XIT_PSI_MAX_SECTION 4096u
#define XIT_PSI_MAX_PIDS 8u

/* [EPG] The EIT schedule tables (0x50..0x5F, own TS) carry one event per
 * record. A capture or a live stream may see thousands of events for a full
 * 8-day horizon, so the collector is a bounded caller-owned table: the caller
 * decides the capacity and every dropped event is counted, never hidden. */
#define XIT_PSI_EVENT_TITLE_MAX 96u
#define XIT_PSI_EVENT_DESC_MAX 256u
#define XIT_PSI_EVENT_DESC_LONG_MAX 512u

/* One schedule event, decoded. `start_time`/`duration` are Unix seconds and
 * seconds (0 when the wire field was absent or implausible); `genre` is the
 * content_descriptor's level byte (0 = none) and `genre_user` its user
 * nibble. `seq` is assigned by the table (0 = an empty slot). */
struct xit_psi_event {
    uint16_t service_id;
    uint16_t event_id;
    /* [GUIDE-SI-KEY] The EIT section's own SI identity: the schedule table's
     * transport_stream_id and original_network_id (section bytes 8..12). The
     * guide store keys a service by this home identity, not by the frequency
     * the capture happened to visit. 0 means the section header was not in the
     * clear (the device-framed path) and the caller must fall back. */
    uint16_t onid;
    uint16_t tsid;
    uint32_t start_time;
    uint32_t duration;
    uint8_t genre;
    uint8_t genre_user;
    /* [GUIDE-VERSION] The EIT section's 5-bit version_number and its table id
     * (0x50..0x5F). The version is scoped to one table: a 0x50 copy and a
     * 0x58 copy of the same event have independent version cycles, so the
     * "older" rule applies only when the table id matches; cross-table copies
     * keep TITLEFIX's field-wise merge. (The old u16 was wholly reserved, so
     * this reuses its two bytes and the layout does not move.) */
    uint8_t version;
    uint8_t table_id;
    uint32_t seq;
    char title[XIT_PSI_EVENT_TITLE_MAX];
    char desc[XIT_PSI_EVENT_DESC_MAX];
    char desc_long[XIT_PSI_EVENT_DESC_LONG_MAX];
};

/* A fixed ring of events. The table is a view over caller-owned storage; it
 * never allocates. A re-seen event (same service/event/start) with the same
 * text keeps its slot and sequence number, so a repeating EIT cycle does not
 * look like thousands of new events. A later copy that omits text (the
 * far-horizon schedule table, or a sub-service's 0xD6-only copy) keeps the
 * stored non-empty title/desc/genre; any other content change replaces the
 * entry and bumps its sequence. */
struct xit_psi_event_table {
    struct xit_psi_event *items;
    size_t cap;
    size_t count;
    size_t next;
    size_t seen;
    size_t changed;
    /* [GUIDE-VERSION] Re-seen copies dropped because their EIT version was
     * older than the stored one. Counted, never silently discarded. */
    size_t stale;
    uint32_t last_seq;
};

/* The sink a parser calls for every decoded schedule event. */
typedef void (*xit_psi_event_fn)(void *ctx, const struct xit_psi_event *event);

/* One service found on the frequency. `service_name` is empty when the SDT
 * has not named it yet (an EIT can arrive before the SDT); `now_title` is
 * empty when no EIT p/f short event was captured. All strings are
 * NUL-terminated. */
struct xit_psi_service {
    uint16_t service_id;
    /* [GUIDE-SI-KEY] The service_descriptor's service_type byte (0 when the
     * section carried no 0x48 descriptor). Only 0x01 (digital TV) and 0xA1
     * (special/臨時) are guide/scan services; `filtered` is 1 for every other
     * decoded type. The record stays in this C result so the fixture test can
     * name every dropped type, but the FFI service records and the guide event
     * stream drop it at ingest. */
    uint8_t service_type;
    uint8_t filtered;
    /* [GHOSTDEDUP] The service's HOME transport identity, read from the SDT
     * section that named it: `home_tsid` is the section's transport_stream_id
     * and `original_network_id` its original_network_id. `sdt_actual` is 1
     * when table 0x42 (SDT actual, the service's own TS) named it, 0 when only
     * table 0x46 (SDT other, a network-wide mention) did. `home_known` is 0
     * for the device-framed path, where the section header is inside the
     * vendor's 16-byte opaque prefix and the identity is not recoverable; the
     * caller then falls back to the PAT programme loop. */
    uint16_t home_tsid;
    uint16_t original_network_id;
    uint8_t sdt_actual;
    uint8_t home_known;
    /* [ENRICH] The service's PMT PID and main video elementary PID, from the
     * PAT/PMT pair. 0 means the stream did not name one. */
    uint16_t pmt_pid;
    uint16_t video_pid;
    /* [LATCHFIX] The programme's first audio elementary PID, by the same rule
     * the video PID uses. 0 when the PMT named none. The HLS encoder pins this
     * PID with `-map 0:i:0x...`. */
    uint16_t audio_pid;
    /* [ENRICH] The present event (EIT p/f, first event of table 0x4E):
     * start_time is the event's start converted from the MJD + BCD JST
     * encoding to Unix epoch seconds; duration is seconds. Both are 0 when
     * no EIT present event was captured. */
    uint32_t start_time;
    uint32_t duration;
    uint8_t have_now;
    char service_name[XIT_PSI_SERVICE_NAME_MAX];
    char provider_name[XIT_PSI_PROVIDER_NAME_MAX];
    char now_title[XIT_PSI_NOW_TITLE_MAX];
    /* [ENRICH2] The present event's description: the text field of the same
     * short_event_descriptor (0x4D) whose name became now_title, and the
     * concatenated item text of the event's extended_event_descriptor (0x4E)
     * segments (a non-empty trailing free-text field is appended too). Both
     * empty when the event does not carry them. */
    char now_desc[XIT_PSI_NOW_DESC_MAX];
    char now_desc_long[XIT_PSI_NOW_DESC_LONG_MAX];
};

/* What the parser has collected. `have_*` are evidence flags: `have_pat`,
 * `have_pmt` and `have_sdt` together with a non-zero `service_count` are the
 * "PAT + PMT + SDT with at least one named service" completion condition
 * ([FIX10]: a satellite SDT section can be valid and still name no service,
 * because its only service_id sits in the device's opaque prefix). `tsid` is
 * the transport_stream_id read from the PAT (or the SDT when no PAT arrived
 * yet): it is the stream's own TSID, not a value inferred from the frequency.
 */
struct xit_psi_result {
    uint16_t tsid;
    uint16_t network_id;
    uint8_t have_tsid;
    uint8_t have_network_id;
    uint8_t have_pat;
    uint8_t have_pmt;
    uint8_t have_sdt;
    /* [GHOSTDEDUP] 1 once table 0x42 (actual TS) was seen, as opposed to only
     * a 0x46 network-wide mention. A standard capture is not complete until
     * the actual table names the services on this TS. */
    uint8_t have_sdt_actual;
    uint8_t have_eit;
    size_t service_count;
    struct xit_psi_service services[XIT_PSI_MAX_SERVICES];
    /* [ENRICH] The PAT's programme loop (programme number -> PMT PID), for the
     * scan capture's per-service video PID lookup. [LATCHFIX] The same loop
     * carries the first audio PID, because the HLS encoder pins both. */
    size_t program_count;
    uint16_t program_ids[XIT_PSI_MAX_PIDS];
    uint16_t program_pmt_pids[XIT_PSI_MAX_PIDS];
    uint16_t program_video_pids[XIT_PSI_MAX_PIDS];
    uint16_t program_audio_pids[XIT_PSI_MAX_PIDS];
    /* [GUIDE-SI-KEY] Services decoded from a service_descriptor whose type is
     * neither 0x01 nor 0xA1. The FFI records and guide events drop them; this
     * counter lets the fixture test prove every dropped one was non-TV. */
    size_t services_filtered;
    /* [GUIDE-VERSION] EIT sections (p/f 0x4E and schedule 0x50..0x5F) whose
     * MPEG-2 CRC32 did not check out. A failed section is dropped before any
     * parse; the counter is the parse stat the tests read (not /api/status). */
    size_t eit_crc_errors;
    size_t eit_sections;
};

/* Device-framed PSI scanner.
 *
 * The stick replaces the pointer field and the first 15 section bytes with a
 * 16-byte opaque block: packet[4] is a device byte and packet[5..19] carry
 * section bytes 0..14; section byte 15 is clear at packet[20] and the clear
 * section tail starts at packet[21] (section byte 16).  The section header,
 * table id, CRC and the first entries are therefore not observable.  This
 * scanner reads the clear tail with the same framing xit_psi uses for the
 * scan's PAT/SDT and reconstructs the PAT's program -> PMT PID loop, a PMT's
 * CA descriptor (system low byte + ECM PID) and a clear ECM packet on that PID.
 */
struct xit_psi_vendor_gate {
    uint8_t have_pat;
    uint8_t have_pmt;
    uint8_t have_ca;
    uint8_t have_ecm;
    uint8_t clear; /* 0 when a PAT/PMT/ECM packet was transport-scrambled */
    uint16_t ca_system; /* low byte observed; high byte is in the opaque block */
    uint16_t ecm_pid;
    size_t program_count;
    uint16_t programs[XIT_PSI_MAX_PIDS];
    uint16_t pmt_pids[XIT_PSI_MAX_PIDS];
};

/* One in-flight section per PID of interest. The parser watches PID 0, the
 * PAT's PMT PIDs and PIDs 0x11/0x12. */
struct xit_psi_section {
    uint16_t pid;
    uint8_t active;
    uint8_t used;
    size_t len;
    size_t need;
    uint8_t buf[XIT_PSI_MAX_SECTION];
};

/* The parser object. It is about 9 KiB, so callers allocate it statically or
 * on the heap; it never allocates internally. */
struct xit_psi {
    struct xit_psi_section sections[XIT_PSI_MAX_PIDS];
    struct xit_psi_result result;
    /* [FIX6] 1 once the first feed has resolved the 188-byte packet grid. A
     * caller may hand the parser a raw wire buffer whose first packet starts
     * mid-stream (the ch24 sample is 20 bytes into a packet); the parser drops
     * that leading fragment once, exactly like the core stream sink. */
    uint8_t aligned;
    /* [FIX6] A feed may split a packet (the runner's ring reads in 752-byte
     * chunks). The fragment is carried to the next feed so the parser never
     * loses the 188-byte grid. */
    uint8_t carry[188];
    size_t carry_len;
    /* [FIX6] A raw first feed that does not start with a sync is held until
     * four packets are available, so a short chunk cannot lock the parser to
     * the wrong grid. A feed that starts with 0x17/0x47 skips this buffer. */
    uint8_t probe[4u * 188u];
    size_t probe_len;
    /* [FIX7] The clear tail of the device-framed SDT, carried across TS
     * packets: `sdt_tail[0]` is the first service's descriptor_loop_length low
     * byte and the rest is the service loop. A section that spans packets is
     * completed here instead of being re-read as if every packet were a
     * section start. */
    uint8_t sdt_tail[XIT_PSI_MAX_SECTION];
    size_t sdt_tail_len;
    uint8_t sdt_open;
    /* [FIX10] The continuity counter of the SDT start packet whose tail is in
     * `sdt_tail`. A continuation is appended only when its CC is the next one;
     * a lost or out-of-order packet must not be spliced into the section. */
    uint8_t sdt_cc;
    /* [EPG] The schedule-event sink. NULL means schedule tables 0x50..0x5F are
     * parsed only for the evidence flag, exactly like an unconsumed p/f view.
     * Set after xit_psi_init(), which zeroes the parser. */
    xit_psi_event_fn event_sink;
    void *event_ctx;
};

/* Clears the parser and its result. */
void xit_psi_init(struct xit_psi *psi);

/* Feeds any number of bytes. `len` need not be a multiple of 188: a trailing
 * partial packet is ignored (the core stream only forwards whole packets, so
 * this only matters to a caller feeding a raw buffer).
 *
 * [FIX6] The feed accepts both the standard 0x47 sync and the stick's wire
 * 0x17 marker. If the first feed does not start on the 188-byte grid, the
 * parser resolves the grid from four consecutive syncs and drops the leading
 * fragment. It also recognises the device's PSI framing: one byte after the TS
 * header followed by an opaque prefix whose section header is not in the clear,
 * and parses the clear loop after it. A standard 0x47 stream is parsed exactly
 * as before.
 *
 * [FIX7] For the SDT the opaque prefix is 15 bytes (the 11-byte section header
 * plus the first service's service_id/flags/running bits); the first service's
 * descriptor_loop_length low byte is clear at payload byte 20 and the clear
 * descriptor loop starts at byte 21. A section start (PUSI=1) supplies the
 * prefix and the first part of the loop; a continuation (PUSI=0) supplies the
 * next 184 bytes of the same section from byte 4. Both are accumulated in
 * `sdt_tail`, so a service list that spans TS packets still parses. */
void xit_psi_feed(struct xit_psi *psi, const uint8_t *data, size_t len);

/* [TRANSFORM-DEBUG7] Scans a repaired 188-byte buffer for the device-framed
 * PAT/PMT/CA/ECM chain.  Returns 1 only when the whole chain is present and
 * clear, 0 otherwise.  `out` is always filled (zeroed when no PAT is found). */
int xit_psi_vendor_gate_scan(const uint8_t *data, size_t len,
                             uint16_t card_ca,
                             struct xit_psi_vendor_gate *out);

/* The completion condition: PAT + PMT + SDT collected and at least one
 * service named. [FIX10] the service requirement is what keeps a satellite
 * capture running past a zero-service SDT section. */
int xit_psi_complete(const struct xit_psi *psi);

/* Borrowed view of the collected result (never NULL when psi is non-NULL). */
const struct xit_psi_result *xit_psi_result(const struct xit_psi *psi);

/* The service with `service_id`, or NULL. */
const struct xit_psi_service *xit_psi_find_service(const struct xit_psi *psi,
                                                   uint16_t service_id);

/* [EPG] Installs the schedule-event sink (NULL detaches). Every event of every
 * section of tables 0x50..0x5F (EIT schedule, own TS) that the feed completes
 * is decoded with the same ARIB text path as the p/f view and handed to
 * `sink`. The p/f tables (0x4E) never call the sink: they only feed the
 * service's now_* fields. */
void xit_psi_set_event_sink(struct xit_psi *psi, xit_psi_event_fn sink,
                            void *ctx);

/* [EPG] Initialises a bounded event table over caller-owned storage. A NULL
 * or zero-capacity table accepts nothing and stays countable. */
void xit_psi_event_table_init(struct xit_psi_event_table *table,
                              struct xit_psi_event *items, size_t cap);

/* [EPG] Inserts one event, or replaces the entry with the same
 * (service_id, event_id, start_time) when its content changed. New/changed
 * entries get a fresh `seq`; an unchanged repeat keeps its slot and sequence.
 * When the ring is full the oldest slot is reused, so the newest events are
 * always the ones a drain sees. */
void xit_psi_event_table_add(struct xit_psi_event_table *table,
                             const struct xit_psi_event *event);

#ifdef __cplusplus
}
#endif

#endif /* XIT_PSI_H */
