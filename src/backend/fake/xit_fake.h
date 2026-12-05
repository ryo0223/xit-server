/* xit_fake.h - scripted command transport and synthetic stream transport.
 *
 * Two jobs:
 *   1. prove the whole chain offline (no hardware, no libusb) - the runner's
 *      --dry-run path and the unit tests use this backend;
 *   2. inject the fault cases the retry policy is defined on: zero-length IN,
 *      transport timeout, wrong sequence, corrupt checksum, non-zero status.
 *
 * Memory: the object contains its recording buffers, so it is large (about 70 KiB)
 * and must be allocated statically or on the heap by the caller; it never
 * allocates internally. Both returned transport vtables are owned by the object.
 */
#ifndef XIT_FAKE_H
#define XIT_FAKE_H

#include <stddef.h>
#include <stdint.h>

#include "xit/xit_config.h"
#include "xit/xit_device.h"
#include "xit/xit_stream.h"

#ifdef __cplusplus
extern "C" {
#endif

/* V-CCP3-1: raised from 1024u. A single fake context driving a cold tune now
 * emits 1266 frames (2 x 408 init + 7 + 233 + 7 + 198 + 5 lock; BRIEF-CCP12
 * made the lock poll five frames and BRIEF-CCP11 added the terrestrial
 * postamble's two f424 toggles). Diagnostic recording only; no product code or
 * wire byte is affected.
 *
 * [PROBE2] Reaching the cap no longer corrupts the automatic response: it
 * echoes last_out (the frame just sent), not the last recorded ring entry, so
 * a multi-second watch that emits thousands of frames still gets correct
 * sequence bytes. Recording past the cap is dropped, as before. */
#define XIT_FAKE_MAX_FRAMES 2048u
#define XIT_FAKE_MAX_SCRIPT 64u
#define XIT_FAKE_MAX_PAYLOAD 64u

enum xit_fake_mode {
    XIT_FAKE_MODE_AUTO = 0,   /* fall through to the automatic response */
    XIT_FAKE_MODE_ERROR = 1,  /* fail the IN transfer with `status`     */
    XIT_FAKE_MODE_EMPTY = 2,  /* zero-length IN transfer                */
    XIT_FAKE_MODE_FRAME = 3   /* return the programmed frame verbatim   */
};

struct xit_fake_script {
    uint8_t mode;
    int status;
    uint8_t frame[XIT_FRAME_MAX];
    size_t len;
};

struct xit_fake {
    struct xit_cmd_transport io; /* returned by xit_fake_transport() */

    uint8_t out_frame[XIT_FAKE_MAX_FRAMES][XIT_FRAME_MAX];
    size_t out_len[XIT_FAKE_MAX_FRAMES];
    size_t out_count;
    size_t out_dropped;
    /* The most recent OUT frame, kept outside the diagnostic ring. The
     * automatic response echoes THIS frame's sequence byte, so a run longer
     * than XIT_FAKE_MAX_FRAMES (a multi-second PROBE2 watch emits thousands of
     * frames) still gets correct responses instead of the stale ring entry's
     * sequence byte. Recording stays capped; behaviour does not. */
    uint8_t last_out[XIT_FRAME_MAX];
    size_t last_len;

    struct xit_fake_script script[XIT_FAKE_MAX_SCRIPT];
    size_t script_count;
    size_t script_pos;

    uint8_t auto_ok;
    uint8_t auto_status;
    uint8_t seq_delta;
    uint8_t corrupt_checksum;
    uint8_t payload[XIT_FAKE_MAX_PAYLOAD];
    size_t payload_len;
    /* [FIX8] A second automatic payload used only when the OUT frame is a
     * 0x2a REG_READ whose requested length equals wide_payload_len (the 3-byte
     * satellite acquisition page). Zero means "no wide payload": every read
     * keeps the ordinary `payload`. This lets one context serve the tune's
     * one-byte reads and the acquisition's three-byte read without either
     * seeing the other's length. */
    uint8_t wide_payload[XIT_FAKE_MAX_PAYLOAD];
    size_t wide_payload_len;

    uint32_t delay_total_ms;
    uint32_t open_calls;
    uint32_t close_calls;

    /* [FIX3B] One-shot refusal of a specific register write. The scan tests use
     * it to model the two hardware refusals that matter here: pre-tune step 4
     * (0x2b -> 0x03cc, data 00 00, status 0x15) and the status block's AGC page
     * select (0x2b -> 0x03c0, data 5b, status 0x15). The matcher fires on the
     * next OUT frame with cmd 0x2b, the configured address and first data byte,
     * and answers it with `fail_reg_status`; after that the automatic responder
     * takes over again. */
    uint16_t fail_reg_addr;
    uint8_t fail_reg_data0;
    uint8_t fail_reg_status;
    uint8_t fail_reg_armed;
    uint8_t fail_reg_fired;
    uint8_t fail_reg_active;
    /* The exact 5-byte refusal the armed matcher produced, for tests that pin
     * the wire frame (the bench's `04 43 15 bc ea`). */
    uint8_t fail_frame[XIT_FRAME_MIN];
    size_t fail_frame_len;

    /* [FIX3B] Count of page-5b writes actually put on the wire: cmd 0x2b,
     * address 0x03c0, first data byte 0x5b. A status block walks two fields on
     * page 5b (AGC and field 3), so one block emits two of these. The scan must
     * emit them only on a locked channel. This is a counter, not part of the
     * recorded-frame ring, so it stays exact past XIT_FAKE_MAX_FRAMES. */
    uint32_t status_page_writes;
};

/* Initialises the command transport. Automatic status-0 echo responses are on. */
void xit_fake_init(struct xit_fake *f);

/* The command transport vtable; pass it to xit_device_init(). */
const struct xit_cmd_transport *xit_fake_transport(struct xit_fake *f);

/* --- response programming (applies to the next IN transfers, in order) ------ */

/* Automatic response: echo the OUT sequence byte (+ seq_delta), set auto_status and
 * the configured payload, compute a correct checksum unless corrupt_checksum. */
void xit_fake_set_auto(struct xit_fake *f, int on);
void xit_fake_set_status(struct xit_fake *f, uint8_t status);
void xit_fake_set_seq_delta(struct xit_fake *f, int delta);
void xit_fake_set_checksum_corrupt(struct xit_fake *f, int on);
/* Payload used by automatic responses (length 0..XIT_FAKE_MAX_PAYLOAD). */
void xit_fake_set_payload(struct xit_fake *f, const uint8_t *data, size_t len);

/* [FIX8] Payload used by automatic responses to a 0x2a REG_READ whose requested
 * length is exactly `len` (1..XIT_FAKE_MAX_PAYLOAD). len 0 or data NULL clears
 * it. Any other read keeps xit_fake_set_payload()'s bytes. */
void xit_fake_set_wide_payload(struct xit_fake *f, const uint8_t *data,
                               size_t len);

/* Queue one fault or verbatim response for the next IN transfers. */
int xit_fake_push_error(struct xit_fake *f, int status);
int xit_fake_push_zero_length(struct xit_fake *f);
int xit_fake_push_frame(struct xit_fake *f, const uint8_t *frame, size_t len);

/* [FIX3B] Arm a one-shot refusal of the next cmd 0x2b register write to `addr`
 * whose first data byte is `data0`. The refusal is a well-formed 5-byte
 * response carrying `status`; the command engine reports XIT_ERR_STATUS. A
 * later call re-arms the matcher. */
void xit_fake_fail_reg_write(struct xit_fake *f, uint16_t addr, uint8_t data0,
                             uint8_t status);

/* --- inspection ------------------------------------------------------------ */

size_t xit_fake_out_count(const struct xit_fake *f);
/* Borrowed view of recorded OUT frame `index`; NULL when out of range. */
const uint8_t *xit_fake_out_frame(const struct xit_fake *f, size_t index,
                                  size_t *len);
uint32_t xit_fake_delay_total(const struct xit_fake *f);
/* [FIX3B] Count of cmd 0x2b writes to 0x03c0 with first data byte 0x5b. */
uint32_t xit_fake_status_page_writes(const struct xit_fake *f);

/* --- synthetic stream transport -------------------------------------------- */

#define XIT_FAKE_PSI_MAX_PACKETS 40u

struct xit_fake_stream {
    struct xit_stream_transport io; /* returned by xit_fake_stream_transport() */
    uint8_t *buf;                   /* caller-owned transfer buffer            */
    size_t buf_cap;
    xit_ts_sink_fn sink;
    void *sink_ctx;
    struct xit_stream_config cfg;
    uint64_t stream_offset;         /* global position, for a continuous grid  */
    uint32_t buffers_sent;
    uint32_t stop_calls;
    /* [FIX2D] Test fixture: the next N stop calls answer XIT_ERR_TIMEOUT
     * before the stream really stops. It models a backend that cannot confirm a
     * cancellation for a while, which is the path the FFI's bounded stop/retry
     * and draining loop must survive. The FFI pauses between retries, so N is
     * roughly N x 5 ms of refusal. 0 = never refuse. */
    uint32_t stop_failures;
    uint8_t started;
    /* [FIX5] PSI fixture: when `psi` is set the pump emits a small valid
     * MPEG-TS multiplex (PAT, PMT, SDT and one EIT p/f per service) instead of
     * the synthetic pattern, so service discovery can be driven offline. The
     * packets carry 0x17 in byte 0 exactly like the captured wire format; the
     * core stream repairs it to 0x47 before the sink sees it. */
    uint8_t psi;
    uint16_t psi_tsid;
    uint32_t psi_service_count;
    size_t psi_packet_count;
    uint8_t psi_packets[XIT_FAKE_PSI_MAX_PACKETS][XIT_TS_PACKET_SIZE];
    /* [TRANSFORM-DEBUG3] Byte offset into the (repeating) multiplex image at
     * which delivery starts. A value that is not a multiple of 188 makes the
     * first transfer begin mid-packet, exactly like a USB boundary. */
    size_t psi_start;
};

/* buf/cap is the backend-owned transfer buffer; cap must be a multiple of 188 for
 * whole-packet tests (any value is accepted). */
void xit_fake_stream_init(struct xit_fake_stream *s, uint8_t *buf, size_t cap);
const struct xit_stream_transport *xit_fake_stream_transport(
    struct xit_fake_stream *s);

/* [FIX5] Switches the pump to a generated PSI multiplex. `service_count` is
 * clamped to 1..(XIT_FAKE_PSI_MAX_PACKETS - 3); service ids are 0x0400 + n,
 * names "XIT Fake <n>", provider "XIT", current titles "Fake Programme <n>".
 * The TSID is the caller's. Calling it with service_count 0 restores the
 * synthetic pattern. */
void xit_fake_stream_set_psi(struct xit_fake_stream *s, uint16_t tsid,
                             uint32_t service_count);

/* [EPG] The same multiplex, with the EIT schedule events anchored at `now`
 * (Unix seconds) so the three fake schedule events start 10 s, 10 min and
 * 1 h after it. The plain setter above uses the fixed XIT_FAKE_SCHEDULE_EPOCH
 * so C tests stay byte-deterministic; the FFI's fake PSI fixture calls this
 * one with the wall clock, which is what makes an offline recording fire. */
void xit_fake_stream_set_psi_at(struct xit_fake_stream *s, uint16_t tsid,
                                uint32_t service_count, uint32_t now);

/* [TRANSFORM-DEBUG3] Starts delivery `start` bytes into the generated
 * multiplex image, so the first buffer begins mid-packet exactly like a USB
 * transfer boundary (start % 188 == 0 keeps the historical aligned shape).
 * Requires a preceding xit_fake_stream_set_psi() with a non-zero service count;
 * the image repeats every psi_packet_count * 188 bytes. */
void xit_fake_stream_set_psi_phase(struct xit_fake_stream *s, size_t start);

/* [TRANSFORM-DEBUG5] Test fixture: overwrite the image byte at the delivery
 * start with 0x17. Combined with a mid-packet phase this makes the first
 * transfer begin with a byte that looks like a wire sync without being one,
 * which is the bench shape that latched the wrong grid. Requires a preceding
 * xit_fake_stream_set_psi() and set_psi_phase() (start defaults to 0, where the
 * byte is already 0x17 and the call is a no-op). */
void xit_fake_stream_force_start_sync(struct xit_fake_stream *s);

/* Delivers `buffers` synthetic transfers of `buffer_len` bytes (clamped to buf_cap)
 * to the sink, exactly as an async backend would after start() returned.
 * The synthetic stream is CONTINUOUS across calls: every 188-byte boundary of the
 * whole stream (not of each buffer) carries `marker`, so a packet split between two
 * buffers is completed by the core's carry exactly as on the wire. All other bytes
 * are a deterministic pattern, so a test can prove nothing else changed.
 * In PSI mode the stream is the generated multiplex instead, delivered as a
 * continuous byte image (so the 188 grid survives any buffer length) and
 * `marker` is ignored.
 * Returns the number of buffers delivered, or a negative xit_status if not started
 * or the sink asked to stop. */
int xit_fake_stream_pump(struct xit_fake_stream *s, size_t buffers,
                         size_t buffer_len, uint8_t marker);

#ifdef __cplusplus
}
#endif

#endif /* XIT_FAKE_H */
