/* xit_fake.c - scripted command transport + synthetic stream transport.
 *
 * No USB, no threads, no allocation, no time: the fake only records OUT frames and
 * answers IN transfers from a script or from its automatic status-0 responder.
 */
#include "xit_fake.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "xit/xit_checksum.h"
#include "xit/xit_config.h"
#include "xit/xit_frame.h"
#include "xit/xit_protocol.h"

/* --- command transport ------------------------------------------------------ */

static int fake_open(void *ctx)
{
    struct xit_fake *f = (struct xit_fake *)ctx;

    if (f == NULL) {
        return XIT_ERR_ARG;
    }
    f->open_calls++;
    return XIT_OK;
}

static void fake_close(void *ctx)
{
    struct xit_fake *f = (struct xit_fake *)ctx;

    if (f != NULL) {
        f->close_calls++;
    }
}

static void fake_delay(void *ctx, uint32_t ms)
{
    struct xit_fake *f = (struct xit_fake *)ctx;

    if (f != NULL) {
        f->delay_total_ms += ms;
    }
}

static int fake_bulk_out(void *ctx, uint8_t ep, const void *data, size_t len,
                         uint32_t timeout_ms)
{
    struct xit_fake *f = (struct xit_fake *)ctx;
    const uint8_t *frame = (const uint8_t *)data;

    (void)timeout_ms;
    if (f == NULL || data == NULL) {
        return XIT_ERR_ARG;
    }
    if (ep != XIT_EP_CMD_OUT) {
        return XIT_ERR_ARG;
    }
    if (len > (size_t)XIT_FRAME_MAX) {
        return XIT_ERR_LENGTH;
    }
    if (f->out_count < (size_t)XIT_FAKE_MAX_FRAMES) {
        (void)memcpy(&f->out_frame[f->out_count][0], data, len);
        f->out_len[f->out_count] = len;
        f->out_count++;
    } else {
        f->out_dropped++;
    }
    /* Always remember the latest frame, recorded or dropped: the automatic
     * response must echo the sequence byte just sent, not the last ring entry. */
    (void)memcpy(f->last_out, data, len);
    f->last_len = len;

    /* [FIX3B] Exact, uncapped observations of the two register writes the scan
     * tests care about. A cmd 0x2b OUT frame is
     *   [len][0][2b][seq][n][addr_hi][addr_lo][data0]...[cs]
     * so the matcher needs at least 8 bytes. */
    if (len >= 8u && frame[XIT_OUT_OFF_CMD] == XIT_CMD_REG_WRITE &&
        frame[4] >= 1u) {
        uint16_t addr = (uint16_t)(((uint16_t)frame[5] << 8) | frame[6]);

        if (addr == 0x03C0u && frame[7] == 0x5Bu) {
            f->status_page_writes++;
        }
        if (f->fail_reg_armed != 0u && f->fail_reg_fired == 0u &&
            addr == f->fail_reg_addr && frame[7] == f->fail_reg_data0) {
            f->fail_reg_fired = 1u;
            f->fail_reg_active = 1u;
        }
    }
    return XIT_OK;
}

/* Builds a well-formed 5-byte status response for the last OUT frame's
 * sequence byte. [FIX3B] Used by the one-shot register-write refusal. */
static int fake_status_response(struct xit_fake *f, uint8_t status,
                                uint8_t *data, size_t cap, size_t *actual)
{
    size_t total = (size_t)XIT_FRAME_MIN;
    uint16_t cs;

    if (f->last_len == 0u) {
        return XIT_ERR_IO;
    }
    if (total > cap) {
        return XIT_ERR_SPACE;
    }
    data[0] = (uint8_t)(total - 1u);
    data[1] = f->last_out[XIT_OUT_OFF_SEQ];
    data[2] = status;
    cs = xit_checksum(data, total);
    data[total - 2u] = (uint8_t)(cs >> 8);
    data[total - 1u] = (uint8_t)(cs & 0xFFu);
    *actual = total;
    return XIT_OK;
}

/* Builds the automatic status-0 response for the last recorded OUT frame. */
static int fake_auto_response(struct xit_fake *f, uint8_t *data, size_t cap,
                              size_t *actual)
{
    const uint8_t *out;
    const uint8_t *payload = f->payload;
    size_t payload_len = f->payload_len;
    size_t total;
    uint8_t seq;
    uint16_t cs;
    size_t i;

    if (f->auto_ok == 0u || f->last_len == 0u) {
        return XIT_ERR_IO;
    }
    out = f->last_out;
    /* [FIX8] A wide payload answers only a 0x2a read that asks for exactly its
     * length, so a 3-byte satellite acquisition page and the one-byte tune
     * reads can share one context. */
    if (f->wide_payload_len != 0u && out[XIT_OUT_OFF_CMD] == XIT_CMD_REG_READ &&
        (size_t)out[XIT_OUT_OFF_ARGS] == f->wide_payload_len) {
        payload = f->wide_payload;
        payload_len = f->wide_payload_len;
    }
    total = XIT_FRAME_MIN + payload_len;
    if (total > cap) {
        return XIT_ERR_SPACE;
    }

    seq = (uint8_t)(out[XIT_OUT_OFF_SEQ] + f->seq_delta);
    data[0] = (uint8_t)(total - 1u);
    data[1] = seq;
    data[2] = f->auto_status;
    for (i = 0u; i < payload_len; i++) {
        data[XIT_IN_OFF_DATA + i] = payload[i];
    }
    cs = xit_checksum(data, total);
    if (f->corrupt_checksum != 0u) {
        cs = (uint16_t)(cs ^ 0x0001u);
    }
    data[total - 2u] = (uint8_t)(cs >> 8);
    data[total - 1u] = (uint8_t)(cs & 0xFFu);
    *actual = total;
    return XIT_OK;
}

static int fake_bulk_in(void *ctx, uint8_t ep, void *data, size_t cap,
                        size_t *actual, uint32_t timeout_ms)
{
    struct xit_fake *f = (struct xit_fake *)ctx;
    const struct xit_fake_script *sc = NULL;

    (void)timeout_ms;
    if (f == NULL || data == NULL || actual == NULL) {
        return XIT_ERR_ARG;
    }
    if (ep != XIT_EP_CMD_IN) {
        return XIT_ERR_ARG;
    }
    *actual = 0u;

    if (f->script_pos < f->script_count) {
        sc = &f->script[f->script_pos];
        f->script_pos++;
    }

    if (sc != NULL) {
        switch (sc->mode) {
        case XIT_FAKE_MODE_ERROR:
            return sc->status;
        case XIT_FAKE_MODE_EMPTY:
            return XIT_OK; /* zero-length IN: *actual stays 0 */
        case XIT_FAKE_MODE_FRAME:
            if (sc->len > cap) {
                return XIT_ERR_SPACE;
            }
            if (sc->len != 0u) {
                (void)memcpy(data, &sc->frame[0], sc->len);
            }
            *actual = sc->len;
            return XIT_OK;
        default:
            break; /* AUTO falls through */
        }
    }

    /* [FIX3B] The armed one-shot refusal belongs to the frame just sent, so it
     * answers before the automatic responder and then disarms. */
    if (f->fail_reg_active != 0u) {
        int rc;

        f->fail_reg_active = 0u;
        rc = fake_status_response(f, f->fail_reg_status, (uint8_t *)data, cap,
                                  actual);
        if (rc == XIT_OK && *actual <= sizeof(f->fail_frame)) {
            (void)memcpy(f->fail_frame, data, *actual);
            f->fail_frame_len = *actual;
        }
        return rc;
    }

    return fake_auto_response(f, (uint8_t *)data, cap, actual);
}

void xit_fake_init(struct xit_fake *f)
{
    if (f == NULL) {
        return;
    }
    (void)memset(f, 0, sizeof(*f));
    f->auto_ok = 1u;
    f->io.ctx = f;
    f->io.open = fake_open;
    f->io.close = fake_close;
    f->io.bulk_out = fake_bulk_out;
    f->io.bulk_in = fake_bulk_in;
    f->io.delay_ms = fake_delay;
}

const struct xit_cmd_transport *xit_fake_transport(struct xit_fake *f)
{
    if (f == NULL) {
        return NULL;
    }
    return &f->io;
}

void xit_fake_set_auto(struct xit_fake *f, int on)
{
    if (f != NULL) {
        f->auto_ok = (on != 0) ? 1u : 0u;
    }
}

void xit_fake_set_status(struct xit_fake *f, uint8_t status)
{
    if (f != NULL) {
        f->auto_status = status;
    }
}

void xit_fake_set_seq_delta(struct xit_fake *f, int delta)
{
    if (f != NULL) {
        f->seq_delta = (uint8_t)(delta & 0xFF);
    }
}

void xit_fake_set_checksum_corrupt(struct xit_fake *f, int on)
{
    if (f != NULL) {
        f->corrupt_checksum = (on != 0) ? 1u : 0u;
    }
}

void xit_fake_set_wide_payload(struct xit_fake *f, const uint8_t *data,
                               size_t len)
{
    if (f == NULL) {
        return;
    }
    if (data == NULL || len == 0u) {
        f->wide_payload_len = 0u;
        return;
    }
    if (len > (size_t)XIT_FAKE_MAX_PAYLOAD) {
        len = (size_t)XIT_FAKE_MAX_PAYLOAD;
    }
    (void)memcpy(f->wide_payload, data, len);
    f->wide_payload_len = len;
}

void xit_fake_set_payload(struct xit_fake *f, const uint8_t *data, size_t len)
{
    if (f == NULL) {
        return;
    }
    if (len > (size_t)XIT_FAKE_MAX_PAYLOAD) {
        len = (size_t)XIT_FAKE_MAX_PAYLOAD;
    }
    if (data != NULL && len != 0u) {
        (void)memcpy(f->payload, data, len);
    }
    f->payload_len = (data != NULL) ? len : 0u;
}

void xit_fake_fail_reg_write(struct xit_fake *f, uint16_t addr, uint8_t data0,
                             uint8_t status)
{
    if (f == NULL) {
        return;
    }
    f->fail_reg_addr = addr;
    f->fail_reg_data0 = data0;
    f->fail_reg_status = status;
    f->fail_reg_armed = 1u;
    f->fail_reg_fired = 0u;
    f->fail_reg_active = 0u;
}

int xit_fake_push_error(struct xit_fake *f, int status)
{
    struct xit_fake_script *sc;

    if (f == NULL || f->script_count >= (size_t)XIT_FAKE_MAX_SCRIPT) {
        return XIT_ERR_NOMEM;
    }
    sc = &f->script[f->script_count];
    (void)memset(sc, 0, sizeof(*sc));
    sc->mode = XIT_FAKE_MODE_ERROR;
    sc->status = status;
    f->script_count++;
    return XIT_OK;
}

int xit_fake_push_zero_length(struct xit_fake *f)
{
    struct xit_fake_script *sc;

    if (f == NULL || f->script_count >= (size_t)XIT_FAKE_MAX_SCRIPT) {
        return XIT_ERR_NOMEM;
    }
    sc = &f->script[f->script_count];
    (void)memset(sc, 0, sizeof(*sc));
    sc->mode = XIT_FAKE_MODE_EMPTY;
    f->script_count++;
    return XIT_OK;
}

int xit_fake_push_frame(struct xit_fake *f, const uint8_t *frame, size_t len)
{
    struct xit_fake_script *sc;

    if (f == NULL || frame == NULL || len > (size_t)XIT_FRAME_MAX) {
        return XIT_ERR_ARG;
    }
    if (f->script_count >= (size_t)XIT_FAKE_MAX_SCRIPT) {
        return XIT_ERR_NOMEM;
    }
    sc = &f->script[f->script_count];
    (void)memset(sc, 0, sizeof(*sc));
    sc->mode = XIT_FAKE_MODE_FRAME;
    (void)memcpy(&sc->frame[0], frame, len);
    sc->len = len;
    f->script_count++;
    return XIT_OK;
}

size_t xit_fake_out_count(const struct xit_fake *f)
{
    return (f != NULL) ? f->out_count : 0u;
}

const uint8_t *xit_fake_out_frame(const struct xit_fake *f, size_t index,
                                  size_t *len)
{
    if (f == NULL || index >= f->out_count) {
        return NULL;
    }
    if (len != NULL) {
        *len = f->out_len[index];
    }
    return &f->out_frame[index][0];
}

uint32_t xit_fake_delay_total(const struct xit_fake *f)
{
    return (f != NULL) ? f->delay_total_ms : 0u;
}

uint32_t xit_fake_status_page_writes(const struct xit_fake *f)
{
    return (f != NULL) ? f->status_page_writes : 0u;
}

/* --- synthetic stream transport --------------------------------------------- */

static int fake_stream_start(void *ctx, xit_ts_sink_fn sink, void *sink_ctx,
                             const struct xit_stream_config *cfg)
{
    struct xit_fake_stream *s = (struct xit_fake_stream *)ctx;

    if (s == NULL || sink == NULL) {
        return XIT_ERR_ARG;
    }
    if (s->started != 0u) {
        return XIT_ERR_BUSY;
    }
    s->sink = sink;
    s->sink_ctx = sink_ctx;
    if (cfg != NULL) {
        s->cfg = *cfg;
    }
    s->stream_offset = 0u;
    s->buffers_sent = 0u;
    s->started = 1u;
    return XIT_OK;
}

static int fake_stream_stop(void *ctx, uint32_t timeout_ms)
{
    struct xit_fake_stream *s = (struct xit_fake_stream *)ctx;

    (void)timeout_ms;
    if (s == NULL) {
        return XIT_ERR_ARG;
    }
    s->stop_calls++;
    /* [FIX2D] Fixture: a backend whose cancellation is not confirmed yet. The
     * stream stays started, exactly as a real transport does when its reap
     * times out, so the caller must retry (xit_stream.h). */
    if (s->stop_failures != 0u) {
        s->stop_failures--;
        return XIT_ERR_TIMEOUT;
    }
    s->started = 0u;
    return XIT_OK;
}

void xit_fake_stream_init(struct xit_fake_stream *s, uint8_t *buf, size_t cap)
{
    if (s == NULL) {
        return;
    }
    (void)memset(s, 0, sizeof(*s));
    s->buf = buf;
    s->buf_cap = (buf != NULL) ? cap : 0u;
    s->io.ctx = s;
    s->io.start = fake_stream_start;
    s->io.stop = fake_stream_stop;
}

const struct xit_stream_transport *xit_fake_stream_transport(
    struct xit_fake_stream *s)
{
    if (s == NULL) {
        return NULL;
    }
    return &s->io;
}

/* --- [FIX5] the PSI multiplex fixture -------------------------------------- */

/* MPEG-2 CRC-32 (poly 0x04C11DB7, initial 0xFFFFFFFF, no final xor), as used
 * by the PSI section trailer. */
static uint32_t psi_crc32(const uint8_t *data, size_t len)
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

/* [FIX7] SI text is ARIB STD-B24. The fake multiplex names its services like a
 * real ISDB broadcaster does: ESC ( B designates the alphanumeric set to G0,
 * then the ASCII bytes follow. Without the designation the parser (correctly)
 * reads G0 as Kanji, because that is the ARIB initial state. */
static const uint8_t psi_arib_alnum[3] = {0x1Bu, 0x28u, 0x42u};

/* Appends a CRC to `body` and frames it as a PSI section in `out` (which must
 * hold XIT_TS_PACKET_SIZE bytes). Returns the section length (header included)
 * or 0 when it does not fit. */
static size_t psi_section(uint8_t *out, uint8_t table_id, uint16_t ext,
                          const uint8_t *body, size_t body_len)
{
    size_t section_length = body_len + 4u; /* body + CRC */
    size_t total = 3u + section_length;
    uint32_t crc;

    if (total > (size_t)XIT_TS_PACKET_SIZE) {
        return 0u;
    }
    out[0] = table_id;
    out[1] = (uint8_t)(0xB0u | ((section_length >> 8) & 0x0Fu));
    out[2] = (uint8_t)(section_length & 0xFFu);
    if (body_len != 0u) {
        (void)memcpy(&out[3], body, body_len);
    }
    crc = psi_crc32(out, 3u + body_len);
    out[3u + body_len] = (uint8_t)(crc >> 24);
    out[4u + body_len] = (uint8_t)(crc >> 16);
    out[5u + body_len] = (uint8_t)(crc >> 8);
    out[6u + body_len] = (uint8_t)crc;
    (void)ext;
    return total;
}

/* Wraps one section in a 188-byte TS packet: 0x17 (the captured wire sync, so
 * the core's repair path is exercised), PUSI, the PID, payload-only, and 0xFF
 * stuffing after the section. */
static void psi_packet(uint8_t *packet, uint16_t pid, const uint8_t *section,
                       size_t section_len)
{
    (void)memset(packet, 0xFF, XIT_TS_PACKET_SIZE);
    packet[0] = XIT_TS_SYNC_WIRE;
    packet[1] = (uint8_t)(0x40u | ((pid >> 8) & 0x1Fu));
    packet[2] = (uint8_t)(pid & 0xFFu);
    packet[3] = 0x10u; /* payload only, continuity counter 0 */
    packet[4] = 0x00u; /* pointer_field */
    if (section_len != 0u) {
        (void)memcpy(&packet[5], section, section_len);
    }
}

/* [EPG] The fixed schedule anchor the plain setter uses: 2026-11-13
 * 00:00:00 JST, so the C fixture's bytes do not depend on the wall clock. */
#define XIT_FAKE_SCHEDULE_EPOCH 1762959600u

static void fake_put16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
}

/* [EPG] Copies one ARIB alphanumeric string (designation + ASCII). */
static size_t psi_arib_put(uint8_t *dst, const char *text)
{
    size_t len = strlen(text);

    (void)memcpy(dst, psi_arib_alnum, sizeof(psi_arib_alnum));
    (void)memcpy(&dst[sizeof(psi_arib_alnum)], text, len);
    return sizeof(psi_arib_alnum) + len;
}

/* [EPG] Frames one EIT schedule section carrying exactly one event, anchored
 * at Unix `start`. Kept to one section per event because the fake's image is
 * packet-sized: a multi-event section would not fit a single TS packet. */
static size_t psi_eit_schedule(uint8_t *section, uint16_t tsid,
                               uint16_t service, uint16_t event_id,
                               uint32_t start, uint32_t duration,
                               const char *title, const char *text,
                               const char *item, const char *free_text,
                               uint8_t genre)
{
    uint8_t body[512];
    uint8_t descriptors[256];
    size_t n = 0u;
    size_t d = 0u;
    size_t title_len = sizeof(psi_arib_alnum) + strlen(title);
    size_t text_len = sizeof(psi_arib_alnum) + strlen(text);
    size_t item_len = sizeof(psi_arib_alnum) + strlen(item);
    size_t free_len = sizeof(psi_arib_alnum) + strlen(free_text);
    size_t short_len = 3u + 1u + title_len + 1u + text_len;
    size_t items_len = (1u + item_len) + (1u + item_len); /* label + item */
    size_t ext_len = 1u + 3u + 1u + items_len + 1u + free_len;
    size_t loop_len = 2u + short_len + 2u + ext_len + 4u;
    uint32_t jst = start + 9u * 3600u;
    uint32_t day = jst / 86400u;
    uint32_t sod = jst % 86400u;
    uint16_t mjd = (uint16_t)(40587u + day);
    uint32_t hour = sod / 3600u;
    uint32_t minute = (sod / 60u) % 60u;
    uint32_t second = sod % 60u;

    fake_put16(&body[n], service);
    n += 2u;
    body[n++] = 0xC1u; /* version 0, current/next 0 */
    body[n++] = 0x00u; /* section_number */
    body[n++] = 0x00u; /* last_section_number */
    fake_put16(&body[n], tsid);
    n += 2u;
    fake_put16(&body[n], 0x0001u); /* original_network_id */
    n += 2u;
    body[n++] = 0x00u; /* segment_last_section_number */
    body[n++] = 0x50u; /* last_table_id */
    fake_put16(&body[n], event_id);
    n += 2u;
    body[n++] = (uint8_t)(mjd >> 8);
    body[n++] = (uint8_t)mjd;
    body[n++] = (uint8_t)(((hour / 10u) << 4) | (hour % 10u));
    body[n++] = (uint8_t)(((minute / 10u) << 4) | (minute % 10u));
    body[n++] = (uint8_t)(((second / 10u) << 4) | (second % 10u));
    {
        uint32_t dh = duration / 3600u;
        uint32_t dm = (duration / 60u) % 60u;
        uint32_t ds = duration % 60u;

        body[n++] = (uint8_t)(((dh / 10u) << 4) | (dh % 10u));
        body[n++] = (uint8_t)(((dm / 10u) << 4) | (dm % 10u));
        body[n++] = (uint8_t)(((ds / 10u) << 4) | (ds % 10u));
    }
    body[n++] = 0xF0u; /* running_status 0, free_CA 0, loop hi nibble 0 */
    body[n++] = (uint8_t)(loop_len & 0xFFu);

    descriptors[d++] = 0x4Du;
    descriptors[d++] = (uint8_t)short_len;
    descriptors[d++] = 'j';
    descriptors[d++] = 'p';
    descriptors[d++] = 'n';
    descriptors[d++] = (uint8_t)title_len;
    d += psi_arib_put(&descriptors[d], title);
    descriptors[d++] = (uint8_t)text_len;
    d += psi_arib_put(&descriptors[d], text);

    descriptors[d++] = 0x4Eu;
    descriptors[d++] = (uint8_t)ext_len;
    descriptors[d++] = 0x00u; /* descriptor_number 0, last 0 (4+4 bits) */
    descriptors[d++] = 'j';
    descriptors[d++] = 'p';
    descriptors[d++] = 'n';
    descriptors[d++] = (uint8_t)items_len;
    descriptors[d++] = (uint8_t)item_len;
    d += psi_arib_put(&descriptors[d], item); /* the item label is skipped */
    descriptors[d++] = (uint8_t)item_len;
    d += psi_arib_put(&descriptors[d], item);
    descriptors[d++] = (uint8_t)free_len;
    d += psi_arib_put(&descriptors[d], free_text);

    descriptors[d++] = 0x54u; /* content descriptor: genre */
    descriptors[d++] = 0x02u;
    descriptors[d++] = genre;
    descriptors[d++] = 0x00u;

    (void)memcpy(&body[n], descriptors, d);
    n += d;
    return psi_section(section, 0x50u, service, body, n);
}

void xit_fake_stream_set_psi_at(struct xit_fake_stream *s, uint16_t tsid,
                                uint32_t service_count, uint32_t now)
{
    uint8_t body[XIT_TS_PACKET_SIZE];
    uint8_t section[XIT_TS_PACKET_SIZE];
    size_t body_len;
    size_t section_len;
    uint32_t i;

    if (s == NULL) {
        return;
    }
    s->psi = 0u;
    s->psi_packet_count = 0u;
    s->psi_start = 0u;
    s->psi_tsid = tsid;
    if (service_count == 0u) {
        return;
    }
    /* Three fixed tables + two p/f sections + three schedule sections per
     * service; the fake carries at most four services (the real fixture uses
     * two). */
    if (service_count > 4u) {
        service_count = 4u;
    }
    s->psi_service_count = service_count;

    /* PAT: tsid, version/current/next, section 0 of 0, then one programme per
     * service with its PMT PID 0x0100 + n. */
    body_len = 0u;
    body[body_len++] = (uint8_t)(tsid >> 8);
    body[body_len++] = (uint8_t)tsid;
    body[body_len++] = 0xC1u;
    body[body_len++] = 0x00u;
    body[body_len++] = 0x00u;
    for (i = 0u; i < service_count; i++) {
        uint16_t program = (uint16_t)(0x0400u + i);
        uint16_t pmt_pid = (uint16_t)(0x0100u + i);

        body[body_len++] = (uint8_t)(program >> 8);
        body[body_len++] = (uint8_t)program;
        body[body_len++] = (uint8_t)(0xE0u | ((pmt_pid >> 8) & 0x1Fu));
        body[body_len++] = (uint8_t)pmt_pid;
    }
    section_len = psi_section(section, 0x00u, tsid, body, body_len);
    psi_packet(s->psi_packets[s->psi_packet_count], 0x0000u, section,
               section_len);
    s->psi_packet_count++;

    /* PMT: one per service is not needed; the parser only needs one valid PMT
     * on a PAT-named PID. The first programme's PMT is enough. */
    body_len = 0u;
    body[body_len++] = 0x04u;
    body[body_len++] = 0x00u;
    body[body_len++] = 0xC1u;
    body[body_len++] = 0x00u;
    body[body_len++] = 0x00u;
    body[body_len++] = 0xE1u; /* PCR PID 0x0101 */
    body[body_len++] = 0x01u;
    body[body_len++] = 0xF0u; /* program_info_length 0 */
    body[body_len++] = 0x00u;
    /* [ENRICH] One main video ES (MPEG-2, PID 0x0101) so the scan capture can
     * name the service's video PID offline. */
    body[body_len++] = 0x02u; /* stream_type: MPEG-2 video */
    body[body_len++] = 0xE1u;
    body[body_len++] = 0x01u;
    body[body_len++] = 0xF0u; /* ES_info_length 0 */
    body[body_len++] = 0x00u;
    /* [AUDIOPID] The first audio ES (AAC ADTS, PID 0x0102). It is here so the
     * fake-backend scan exercises the same PMT walk the real device does and
     * the ABI record's audio_pid is observable offline. */
    body[body_len++] = 0x0Fu; /* stream_type: AAC ADTS */
    body[body_len++] = 0xE1u;
    body[body_len++] = 0x02u;
    body[body_len++] = 0xF0u; /* ES_info_length 0 */
    body[body_len++] = 0x00u;
    section_len = psi_section(section, 0x02u, 0x0400u, body, body_len);
    psi_packet(s->psi_packets[s->psi_packet_count], 0x0100u, section,
               section_len);
    s->psi_packet_count++;

    /* [AUDIOPID] The second programme's PMT deliberately has video only: it is
     * the no-audio control, so a scan harvest that invents an audio PID or
     * copies the video PID fails offline. Only two services are generated, so
     * this covers the whole fixture. */
    body_len = 0u;
    body[body_len++] = 0x04u;
    body[body_len++] = 0x01u;
    body[body_len++] = 0xC1u;
    body[body_len++] = 0x00u;
    body[body_len++] = 0x00u;
    body[body_len++] = 0xE1u; /* PCR PID 0x0103 */
    body[body_len++] = 0x03u;
    body[body_len++] = 0xF0u; /* program_info_length 0 */
    body[body_len++] = 0x00u;
    body[body_len++] = 0x02u; /* stream_type: MPEG-2 video */
    body[body_len++] = 0xE1u;
    body[body_len++] = 0x03u;
    body[body_len++] = 0xF0u; /* ES_info_length 0 */
    body[body_len++] = 0x00u;
    section_len = psi_section(section, 0x02u, 0x0401u, body, body_len);
    psi_packet(s->psi_packets[s->psi_packet_count], 0x0101u, section,
               section_len);
    s->psi_packet_count++;

    /* SDT (actual TS): every service, each with a 0x48 service descriptor. */
    body_len = 0u;
    body[body_len++] = (uint8_t)(tsid >> 8);
    body[body_len++] = (uint8_t)tsid;
    body[body_len++] = 0xC1u;
    body[body_len++] = 0x00u;
    body[body_len++] = 0x00u;
    body[body_len++] = 0x00u; /* original_network_id */
    body[body_len++] = 0x01u;
    body[body_len++] = 0xFFu; /* reserved */
    for (i = 0u; i < service_count; i++) {
        char name[32];
        char provider[8] = "XIT";
        size_t name_len;
        size_t descriptor_len;

        (void)snprintf(name, sizeof(name), "XIT Fake %u", (unsigned)(i + 1u));
        name_len = sizeof(psi_arib_alnum) + strlen(name);
        descriptor_len = 1u + 1u + sizeof(psi_arib_alnum) + strlen(provider) +
                         1u + name_len;
        body[body_len++] = (uint8_t)((0x0400u + i) >> 8);
        body[body_len++] = (uint8_t)(0x0400u + i);
        body[body_len++] = 0xFCu; /* reserved + EIT flags, both clear */
        body[body_len++] =
            (uint8_t)(0xF0u | (((descriptor_len + 2u) >> 8) & 0x0Fu));
        body[body_len++] = (uint8_t)((descriptor_len + 2u) & 0xFFu);
        body[body_len++] = 0x48u;
        body[body_len++] = (uint8_t)descriptor_len;
        body[body_len++] = 0x01u; /* service type: digital TV */
        body[body_len++] = (uint8_t)(sizeof(psi_arib_alnum) + strlen(provider));
        (void)memcpy(&body[body_len], psi_arib_alnum, sizeof(psi_arib_alnum));
        body_len += sizeof(psi_arib_alnum);
        (void)memcpy(&body[body_len], provider, strlen(provider));
        body_len += strlen(provider);
        body[body_len++] = (uint8_t)name_len;
        (void)memcpy(&body[body_len], psi_arib_alnum, sizeof(psi_arib_alnum));
        body_len += sizeof(psi_arib_alnum);
        (void)memcpy(&body[body_len], name, strlen(name));
        body_len += strlen(name);
    }
    section_len = psi_section(section, 0x42u, tsid, body, body_len);
    psi_packet(s->psi_packets[s->psi_packet_count], 0x0011u, section,
               section_len);
    s->psi_packet_count++;

    /* EIT p/f (actual TS): one section per service, one present event with a
     * 0x4D short_event_descriptor. */
    for (i = 0u; i < service_count; i++) {
        char title[48];
        char text[64];
        size_t title_len;
        size_t text_len;
        size_t descriptor_len;

        (void)snprintf(title, sizeof(title), "Fake Programme %u",
                       (unsigned)(i + 1u));
        title_len = sizeof(psi_arib_alnum) + strlen(title);
        /* [ENRICH2] A non-empty short description so the offline scan also
         * exercises now_desc through the ABI and the store. */
        (void)snprintf(text, sizeof(text), "Fake description %u",
                       (unsigned)(i + 1u));
        text_len = sizeof(psi_arib_alnum) + strlen(text);
        descriptor_len = 3u + 1u + title_len + 1u + text_len;
        body_len = 0u;
        body[body_len++] = (uint8_t)((0x0400u + i) >> 8);
        body[body_len++] = (uint8_t)(0x0400u + i);
        body[body_len++] = 0xC1u;
        body[body_len++] = 0x00u;
        body[body_len++] = 0x00u;
        body[body_len++] = (uint8_t)(tsid >> 8);
        body[body_len++] = (uint8_t)tsid;
        body[body_len++] = 0x00u; /* original_network_id */
        body[body_len++] = 0x01u;
        body[body_len++] = 0x00u; /* segment_last_section_number */
        body[body_len++] = 0x4Eu; /* last_table_id */
        body[body_len++] = 0x00u; /* event_id */
        body[body_len++] = 0x01u;
        /* [ENRICH] A fixed present event: MJD 61357 (2026-11-13), 04:55:00
         * JST, duration 03:05:00. Non-zero so the offline capture exercises
         * the start/duration conversion instead of the "absent" sentinel. */
        body[body_len++] = 0xEFu;
        body[body_len++] = 0xADu;
        body[body_len++] = 0x04u;
        body[body_len++] = 0x55u;
        body[body_len++] = 0x00u;
        body[body_len++] = 0x03u;
        body[body_len++] = 0x05u;
        body[body_len++] = 0x00u;
        body[body_len++] =
            (uint8_t)(0xF0u | (((descriptor_len + 2u) >> 8) & 0x0Fu));
        body[body_len++] = (uint8_t)((descriptor_len + 2u) & 0xFFu);
        body[body_len++] = 0x4Du;
        body[body_len++] = (uint8_t)descriptor_len;
        body[body_len++] = 'j';
        body[body_len++] = 'p';
        body[body_len++] = 'n';
        body[body_len++] = (uint8_t)title_len;
        (void)memcpy(&body[body_len], psi_arib_alnum, sizeof(psi_arib_alnum));
        body_len += sizeof(psi_arib_alnum);
        (void)memcpy(&body[body_len], title, strlen(title));
        body_len += strlen(title);
        body[body_len++] = (uint8_t)text_len;
        (void)memcpy(&body[body_len], psi_arib_alnum, sizeof(psi_arib_alnum));
        body_len += sizeof(psi_arib_alnum);
        (void)memcpy(&body[body_len], text, strlen(text));
        body_len += strlen(text);
        section_len = psi_section(section, 0x4Eu, 0x0400u, body, body_len);
        psi_packet(s->psi_packets[s->psi_packet_count], 0x0012u, section,
                   section_len);
        s->psi_packet_count++;
    }
    /* [EPG] EIT schedule (0x50): three future events per service, so the
     * offline guide has a real horizon and one event is close enough to fire a
     * recording inside a test. `now` is the anchor the caller chose. */
    for (i = 0u; i < service_count; i++) {
        static const uint32_t offsets[3] = {10u, 600u, 3600u};
        static const uint32_t durations[3] = {6u, 1800u, 3600u};
        uint32_t k;

        for (k = 0u; k < 3u; k++) {
            char title[40];
            char text[48];
            char item[48];
            char free_text[24];

            (void)snprintf(title, sizeof(title), "Fake Schedule %u-%u",
                           (unsigned)(i + 1u), (unsigned)(k + 1u));
            (void)snprintf(text, sizeof(text), "Schedule text %u",
                           (unsigned)(i + 1u));
            (void)snprintf(item, sizeof(item), "Long description %u",
                           (unsigned)(i + 1u));
            (void)snprintf(free_text, sizeof(free_text), "epg");
            section_len = psi_eit_schedule(
                section, tsid, (uint16_t)(0x0400u + i),
                (uint16_t)(1u + k), now + offsets[k], durations[k], title, text,
                item, free_text, (uint8_t)(0x70u + (uint8_t)k));
            if (section_len == 0u) {
                continue;
            }
            psi_packet(s->psi_packets[s->psi_packet_count], 0x0012u, section,
                       section_len);
            s->psi_packet_count++;
        }
    }
    s->psi = 1u;
}

void xit_fake_stream_set_psi(struct xit_fake_stream *s, uint16_t tsid,
                             uint32_t service_count)
{
    xit_fake_stream_set_psi_at(s, tsid, service_count,
                               XIT_FAKE_SCHEDULE_EPOCH);
}

/* [TRANSFORM-DEBUG3] Starts delivery at `start` bytes into the multiplex image.
 * See the header: the image repeats, so a start that is not on the 188 grid
 * produces a continuous mid-packet stream exactly like a USB transfer boundary. */
void xit_fake_stream_set_psi_phase(struct xit_fake_stream *s, size_t start)
{
    if (s == NULL || s->psi_packet_count == 0u) {
        return;
    }
    s->psi_start = start % (s->psi_packet_count * (size_t)XIT_TS_PACKET_SIZE);
    s->stream_offset = 0u;
}

/* [TRANSFORM-DEBUG5] Test fixture: make the first delivered byte 0x17 even
 * though the delivery starts mid-packet. See the header. */
void xit_fake_stream_force_start_sync(struct xit_fake_stream *s)
{
    size_t image_len;

    if (s == NULL || s->psi == 0u || s->psi_packet_count == 0u) {
        return;
    }
    image_len = s->psi_packet_count * (size_t)XIT_TS_PACKET_SIZE;
    s->psi_packets[0][s->psi_start % image_len] = XIT_TS_SYNC_WIRE;
}

/* Copies `buffer_len` bytes of a repeating image starting `start` bytes in and
 * `stream_offset` bytes into the run. The position carries across calls, so the
 * 188 grid stays continuous for any buffer length. */
static void emit_image(struct xit_fake_stream *s, size_t buffer_len,
                       const uint8_t *image, size_t image_len, size_t start)
{
    size_t k;

    for (k = 0u; k < buffer_len; k++) {
        size_t index =
            (size_t)((start + s->stream_offset + k) % (uint64_t)image_len);

        s->buf[k] = image[index];
    }
}

int xit_fake_stream_pump(struct xit_fake_stream *s, size_t buffers,
                         size_t buffer_len, uint8_t marker)
{
    size_t i;
    size_t k;

    if (s == NULL || s->buf == NULL || s->sink == NULL || s->started == 0u) {
        return XIT_ERR_ARG;
    }
    if (buffer_len > s->buf_cap) {
        buffer_len = s->buf_cap;
    }

    for (i = 0u; i < buffers; i++) {
        if (s->psi != 0u && s->psi_packet_count != 0u) {
            /* [TRANSFORM-DEBUG3] Byte-continuous image: the old packet-slot
             * copy inserted 0xFF filler whenever buffer_len was not a multiple
             * of 188, which shifted every following packet off the grid. */
            emit_image(s, buffer_len, &s->psi_packets[0][0],
                       s->psi_packet_count * (size_t)XIT_TS_PACKET_SIZE,
                       s->psi_start);
        } else {
            for (k = 0u; k < buffer_len; k++) {
                uint64_t position = s->stream_offset + (uint64_t)k;

                if ((position % (uint64_t)XIT_TS_PACKET_SIZE) == 0u) {
                    s->buf[k] = marker;
                } else {
                    s->buf[k] = (uint8_t)((position * 7u + 3u) & 0xFFu);
                }
            }
        }
        s->stream_offset += (uint64_t)buffer_len;
        s->buffers_sent++;
        if (s->sink(s->sink_ctx, s->buf, buffer_len, 0u) == XIT_SINK_STOP) {
            return (int)s->buffers_sent;
        }
    }
    return (int)s->buffers_sent;
}
