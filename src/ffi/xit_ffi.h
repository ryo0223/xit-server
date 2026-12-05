/* xit_ffi.h - the frozen flat C ABI (version 13) between the C core and the Rust
 * server; xit_ffi.c forwards every entry point into xit_ffi_ctx.c.
 *
 * [GUIDE-SI-KEY] Version 13 fixes the standing C/Rust version skew: the C
 * macro had stayed at 11 while server/xit-sys advertised 12. This change makes
 * both 13 because the guide event record now carries the EIT SI identity
 * (onid/tsid) and version_number; the old reserved u16 became
 * the version and table-id bytes and the record grew by four bytes (884 -> 888).
 *
 * ABI RULES (from REVIEW-ARCH 4.3.6 and 4.4; they are the contract, not advice):
 *
 *  - All buffers are caller-owned. xit_stream_read copies out of an internal ring;
 *    C retains no pointer after the call. It returns the byte count (> 0),
 *    0 only when cap == 0, or a negative status such as XIT_FFI_ERR_TIMEOUT,
 *    XIT_FFI_ERR_DISCONNECTED or XIT_FFI_ERR_CANCELLED.
 *  - xit_last_error returns a pointer owned by ctx and valid until the next FFI
 *    call on that context. Rust must copy it immediately.
 *  - ctx is NOT thread-safe. The Rust server wraps it in a Mutex or an actor; one
 *    USB thread owns command and stream lifecycle.
 *  - No Rust panic may cross the boundary. There are no callbacks from C into
 *    Rust in this ABI, so no unwinding can occur. If a future version adds one it
 *    must be a catch_unwind trampoline returning a negative status, and the crate
 *    must not use panic=abort.
 *  - Fixed-width types for wire and persisted data (uint8_t, uint32_t, int32_t,
 *    uint64_t); no bool, no packed structs over wire data. size_t appears only in
 *    this in-process C ABI, where both sides target the same machine.
 *  - xit_close stops the stream, cancels commands, releases the interface and
 *    frees the context. It is idempotent on NULL. Rust Drop calls it exactly once.
 *  - xit_open sends no command beyond standard enumeration/claim. `path` is
 *    backend-specific: NULL means "discover by VID/PID" on Linux; a test backend
 *    may use it as a fixture name.
 *
 * NAME NOTE (implementation constraint, read before touching the split): four of
 * these entry points share a name with a core function that has a different
 * signature (xit_stream_start, xit_stream_stop, xit_card_read, xit_card_write).
 * C has no overloading, so the Step 2 implementation is split: one
 * translation unit that includes the core headers and defines the work under
 * internal names, plus a thin xit_ffi.c that includes only this header and
 * forwards. Never include this header and the core headers in the same
 * translation unit. The ABI names below are kept exactly as reviewed because the
 * Rust crate binds to them.
 */
#ifndef XIT_FFI_H
#define XIT_FFI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XIT_FFI_VERSION 13

/* Status constants of the ABI.
 *
 * They mirror the core `xit_status` values in src/core/include/xit/xit_config.h
 * one for one (XIT_OK 0, XIT_ERR_ARG -1, ... XIT_ERR_NOMEM -15), so a consumer
 * binding from this header alone has every status the C side can return: this
 * header stays the sole boundary artifact. The XIT_FFI_ prefix is required, not
 * decorative: the unprefixed names belong to the core enum and would collide in
 * any translation unit that includes both headers (tests/test_ffi_header.c
 * deliberately does, to assert that these values equal their core counterparts).
 * Keep this block in sync with enum xit_status. */
#define XIT_FFI_OK 0
#define XIT_FFI_ERR_ARG (-1)
#define XIT_FFI_ERR_SPACE (-2)
#define XIT_FFI_ERR_IO (-3)
#define XIT_FFI_ERR_TIMEOUT (-4)
#define XIT_FFI_ERR_SHORT (-5)
#define XIT_FFI_ERR_LENGTH (-6)
#define XIT_FFI_ERR_CHECKSUM (-7)
#define XIT_FFI_ERR_SEQ (-8)
#define XIT_FFI_ERR_STATUS (-9)
#define XIT_FFI_ERR_RANGE (-10)
#define XIT_FFI_ERR_UNSUPPORTED (-11)
#define XIT_FFI_ERR_CANCELLED (-12)
#define XIT_FFI_ERR_DISCONNECTED (-13)
#define XIT_FFI_ERR_BUSY (-14)
#define XIT_FFI_ERR_NOMEM (-15)

/* Opaque context. */
typedef struct xit_ctx xit_ctx;

/* Opens a device. Returns NULL on failure. When err/err_cap allow, err is
 * cleared to the empty string on entry, a failure replaces it with a
 * NUL-terminated message, and success leaves it empty. */
xit_ctx *xit_open(const char *backend, const char *path, char *err,
                  size_t err_cap);

/* Closes and frees a context. NULL is a no-op. */
void xit_close(xit_ctx *ctx);

/* Runs the captured initialisation. exact_replay != 0 uses the captured sequence
 * bytes and no retries; 0 re-frames with the running sequence. */
int xit_init(xit_ctx *ctx, int exact_replay);

/* Selects band (0 = ISDB-T, 1 = ISDB-S) and tunes to freq_hz. */
int xit_tune(xit_ctx *ctx, int band, uint64_t freq_hz);

/* One lock poll; writes the lock state byte (0x00/0x02/0x03/0x10) to *out.
 * [FIX8] The poll is the band's acquisition unit: the one-byte 0x03c8 page for
 * ISDB-T, and the vendor's three-byte page for ISDB-S (five-frame arm + a
 * 3-byte read). `*out` is always the mapped semantic state, so an ISDB-S lock
 * reports 0x03 exactly like a terrestrial one; xit_lock_page() additionally
 * returns the raw page. */
int xit_lock(xit_ctx *ctx, uint8_t *out);

/* [FIX8] One lock poll with the raw acquisition page. Identical device traffic
 * to xit_lock(); `*out` receives the mapped semantic state as above, `page`
 * receives the raw bytes and `*page_len` their count: 3 for an ISDB-S tune,
 * 1 for ISDB-T. `page` may be NULL, and any output pointer may be NULL; a NULL
 * ctx or an all-NULL output set is XIT_FFI_ERR_ARG. Returns the poll's status. */
#define XIT_FFI_SAT_PAGE_LEN 3u
int xit_lock_page(xit_ctx *ctx, uint8_t *out, uint8_t *page,
                  uint32_t *page_len);

/* Starts the TS stream with the given URB chain geometry. */
int xit_stream_start(xit_ctx *ctx, uint32_t urb_count, uint32_t urb_size);

/* Copies at most cap bytes of repaired TS into buf. Blocks up to timeout_ms. */
int32_t xit_stream_read(xit_ctx *ctx, uint8_t *buf, size_t cap,
                        uint32_t timeout_ms);

/* Stops the stream and waits for quiescence.
 * [FIX2D] The wait is bounded (XIT_FFI_STOP_TOTAL_MS, 900 ms, in 300 ms
 * slices). If the backend cannot confirm the cancellation inside that budget
 * the call returns XIT_FFI_ERR_TIMEOUT, the ring is already stopped, and the
 * owner thread keeps driving the backend and retrying the stop until the
 * transfers are freed; a later xit_stream_stop() then returns XIT_FFI_OK and a
 * new start is not refused with XIT_FFI_ERR_BUSY. */
int xit_stream_stop(xit_ctx *ctx);

/* CCP-1 (approved, PLAN-STEP2.md section 17.2): read-only stream counters.
 * Fills the caller's variables with the core's accepted/forwarded counters
 * (buffers, bytes, fixed, bad) and the FFI ring's dropped byte count. Any
 * output pointer may be NULL. bytes and dropped are always multiples of 188.
 * [FIX2D] The values are the owner thread's last published snapshot (one pump
 * slice behind at most) rather than a read of the live core object, so this
 * call never waits for the pump or for a stop.
 * The ring policy is drop-oldest: a slow consumer never stops the stream; every
 * dropped whole packet is counted in *dropped. Returns XIT_FFI_OK on success and
 * XIT_FFI_ERR_ARG when ctx is NULL or every output pointer is NULL. */
int xit_stream_stats(xit_ctx *ctx, uint64_t *buffers, uint64_t *bytes,
                     uint64_t *fixed, uint64_t *bad, uint64_t *dropped);

/* [FIX4] The terrestrial channel scan, exposed one channel at a time so the
 * server's actor can interleave it with its job queue and bound every device
 * call. A whole scan is xit_scan_begin() followed by one xit_scan_channel()
 * for each of the 40 channels 13..52; the channel plan lives in C, not in the
 * caller (xit_scan_plan()). See FIX4-REPORT.md for the design.
 *
 * A scan cannot run while a stream is started: the FFI refuses with
 * XIT_FFI_ERR_BUSY. The caller's sequencing is explicit and restores nothing:
 * the server stops the stream before xit_scan_begin() and leaves it stopped
 * after the scan.
 *
 * Fake-backend fixtures (documented in src/ffi/README.md, no product effect on
 * libusb): the `path` may carry scanms=<ms> (sleep per channel), scanfail=<n>
 * (fail the nth channel with XIT_FFI_ERR_IO) and lockpat=<b.b...> (the lock
 * byte cycled per channel). They exist so the offline scan tests can script a
 * multi-channel result through this ABI alone. */

/* The number of terrestrial channels the plan covers (13..52). */
#define XIT_FFI_SCAN_CHANNELS 40u

/* The "not read / not applicable" sentinel for the uint32_t scan outputs. It is
 * outside every real value: an AGC byte is 0..255 and the acquisition window is
 * 1200 ms. */
#define XIT_FFI_SCAN_NONE 0xFFFFFFFFu

/* Maps scan index 0..39 to the physical channel 13..52 and its centre in Hz
 * (473142 + (ch-13)*6000 kHz). Returns XIT_FFI_OK, XIT_FFI_ERR_RANGE for an
 * index outside 0..39, or XIT_FFI_ERR_ARG when both outputs are NULL. */
int xit_scan_plan(uint32_t index, uint32_t *channel, uint64_t *freq_hz);

/* Prepares the already-open device for a scan: runs the captured session-open
 * replay once if this device session has not run it yet. Returns
 * XIT_FFI_ERR_BUSY while a stream is started or still draining, and the
 * session-open's own status if the replay fails. A re-init or a device reopen
 * forgets the preparation. */
int xit_scan_begin(xit_ctx *ctx);

/* Runs ONE terrestrial channel on the session prepared by xit_scan_begin().
 *
 * Outputs (any may be NULL):
 *   *lock          XIT_FFI_SCAN_LOCK_NO_SIGNAL (0), _LOCKED (1) or _ERROR (2)
 *   *agc           the raw AGC byte when the status block ran, else
 *                  XIT_FFI_SCAN_NONE (no signal, or a status-block error)
 *   *acquire_ms    the wall-clock acquisition time when the channel locked,
 *                  else XIT_FFI_SCAN_NONE
 *   *error_step    XIT_FFI_SCAN_STEP_NONE/_TUNE/_ACQUIRE/_STATUS_BLOCK
 *   *error_status  the negative XIT_FFI_ERR_* code of the failing command
 *   *error_device_status  the wire status byte when the failure was a device
 *                  refusal (XIT_FFI_ERR_STATUS), else 0
 * The error outputs are meaningful only when *lock == XIT_FFI_SCAN_LOCK_ERROR.
 *
 * Returns XIT_FFI_OK for a channel that was attempted, including a per-channel
 * device error (that is a row, not a failed scan; the caller continues), or a
 * negative status for a caller error: XIT_FFI_ERR_ARG (NULL ctx), XIT_FFI_ERR_
 * RANGE (a channel outside 13..52), XIT_FFI_ERR_BUSY (no successful begin, or a
 * stream is active). On a negative return every output is zeroed and the
 * channel must not be recorded. */
int xit_scan_channel(xit_ctx *ctx, uint32_t channel,
                     uint32_t *lock, uint32_t *agc, uint32_t *acquire_ms,
                     uint32_t *error_step, int32_t *error_status,
                     uint32_t *error_device_status);

/* [FIX5] The three scan targets and the satellite plans. BS and CS share the
 * ISDB-S tuning path but are separate target sets. The plans live in C
 * (xit_scan_target_plan()); Rust does not duplicate a frequency table. */
#define XIT_FFI_SCAN_TARGET_TERRESTRIAL 0u
#define XIT_FFI_SCAN_TARGET_BS 1u
#define XIT_FFI_SCAN_TARGET_CS 2u
#define XIT_FFI_SCAN_TARGET_COUNT 3u
#define XIT_FFI_SCAN_BS_COUNT 12u
#define XIT_FFI_SCAN_CS_COUNT 12u

/* [FIX5] Service discovery. A locked entry's stream is parsed for
 * PAT/PMT/SDT/EIT p/f for up to the brief's ~3 s cap (or until the tables are
 * complete). The caller receives a bounded array of these; all strings are
 * NUL-terminated, and an absent name/title is the empty string. The struct is
 * plain caller-owned data (uint16_t + three char arrays, no pointers). */
#define XIT_FFI_SCAN_MAX_SERVICES 96u
#define XIT_FFI_SCAN_SERVICE_NAME_MAX 64u
#define XIT_FFI_SCAN_PROVIDER_NAME_MAX 64u
#define XIT_FFI_SCAN_TITLE_MAX 96u
/* [ENRICH2] The present event's short description and the concatenated
 * extended_event_descriptor item text. */
#define XIT_FFI_SCAN_DESC_MAX 512u
#define XIT_FFI_SCAN_DESC_LONG_MAX 1536u

struct xit_ffi_service {
    uint16_t service_id;
    char service_name[XIT_FFI_SCAN_SERVICE_NAME_MAX];
    char provider_name[XIT_FFI_SCAN_PROVIDER_NAME_MAX];
    char now_title[XIT_FFI_SCAN_TITLE_MAX];
    /* [ENRICH] The service's PMT and main video PID from the stream's
     * PAT/PMT, 0 when the stream did not name one. [EPG] `audio_pid` is the
     * first audio elementary PID by the same rule; the recorder's PID filter
     * needs it, because a saved programme without audio is not a programme. */
    uint16_t pmt_pid;
    uint16_t video_pid;
    uint16_t audio_pid;
    /* [ENRICH] The present event (EIT p/f table 0x4E, first event): start in
     * Unix epoch seconds (converted from the MJD + BCD JST encoding) and
     * duration in seconds. Both 0 when no present event was captured;
     * `have_now` is 1 when start_time is meaningful. */
    uint32_t start_time;
    uint32_t duration;
    uint8_t have_now;
    /* [ENRICH2] The present event's description: the short_event_descriptor
     * text (`now_desc`) and the extended_event_descriptor item text joined in
     * wire order plus any trailing free text (`now_desc_long`). Empty strings
     * when absent. */
    char now_desc[XIT_FFI_SCAN_DESC_MAX];
    char now_desc_long[XIT_FFI_SCAN_DESC_LONG_MAX];
    /* [GHOSTDEDUP] The service's HOME transport identity. `home_tsid` is the
     * SDT section's transport_stream_id (0 when unknown) and
     * `original_network_id` its network. `on_this_ts` is 1 when the service
     * belongs to the transponder that was just captured (named by SDT actual,
     * or by the PAT when the device framing hid the table id); 0 means the
     * record is an SDT-other mention and must be keyed by `home_tsid`, not by
     * the visited frequency. `home_known` is 0 when the device's opaque prefix
     * hid the section header. */
    uint16_t home_tsid;
    uint16_t original_network_id;
    uint8_t on_this_ts;
    uint8_t home_known;
};

/* The number of entries in a target's plan (40 / 12 / 12). Returns
 * XIT_FFI_OK, XIT_FFI_ERR_ARG for an unknown target or a NULL count. */
int xit_scan_target_plan_count(uint32_t target, uint32_t *count);

/* Maps (target, index) to its plan entry: the terrestrial physical channel or
 * the satellite transponder number, the centre in Hz, the satellite 24-bit
 * wire field (0 for terrestrial) and the label ("ch13" / "BS-01" / "CS-2").
 * The label is copied into the caller's buffer (NUL-terminated). Any output
 * pointer may be NULL. Returns XIT_FFI_OK, XIT_FFI_ERR_ARG for an unknown
 * target or a NULL/zero label buffer, or XIT_FFI_ERR_RANGE for an index past
 * the plan. */
int xit_scan_target_plan(uint32_t target, uint32_t index, uint32_t *channel,
                         uint64_t *freq_hz, uint32_t *wire_field, char *label,
                         size_t label_cap);

/* [GHOSTDEDUP] The transport_stream_id the curated satellite TSID table
 * assigns to plan entry (target, index). Returns XIT_FFI_OK and stores it in
 * *tsid, XIT_FFI_ERR_ARG for a NULL output or unknown target, and
 * XIT_FFI_ERR_RANGE for an index past the plan, a terrestrial target, or a
 * satellite entry the table does not know. The mapping is the one
 * xit_tune_tsid.c already owns; this is a read, not a tune. */
int xit_scan_plan_tsid(uint32_t target, uint32_t index, uint32_t *tsid);

/* [FIX5] Prepares the open session for one target: runs the captured
 * session-open replay once if this device session has not run it yet, then
 * selects the ISDB-S band once for a satellite target (the replay already did
 * the terrestrial band select). Returns XIT_FFI_ERR_BUSY while a stream is
 * started or draining, XIT_FFI_ERR_ARG for an unknown target, and the replay
 * or band select's own status on failure. A re-init or device reopen forgets
 * the preparation. */
int xit_scan_begin_target(xit_ctx *ctx, uint32_t target);

/* [FIX5] Runs ONE plan entry on the session prepared by
 * xit_scan_begin_target(). The outputs are exactly xit_scan_channel()'s. A
 * per-entry device error is a row (XIT_FFI_OK with lock = _ERROR); a negative
 * return means the entry was not attempted and every output is zeroed. */
int xit_scan_entry(xit_ctx *ctx, uint32_t target, uint32_t index,
                   uint32_t *lock, uint32_t *agc, uint32_t *acquire_ms,
                   uint32_t *error_step, int32_t *error_status,
                   uint32_t *error_device_status);

/* [FIX8] xit_scan_entry() plus the raw acquisition page. For an ISDB-S entry
 * `page` receives the last 3-byte 0x03c8 page (locked or not) and `*page_len`
 * is 3. A terrestrial entry reports `*page_len` 0: its page is one byte and its
 * raw value is not part of the pre-FIX8 row, so nothing is fabricated here.
 * The page is written only when the acquisition completed a poll, so on a tune
 * error `*page_len` is 0 too. Every other output, and the return contract, is
 * exactly xit_scan_entry()'s; that function is this one with page == NULL. */
int xit_scan_entry_page(xit_ctx *ctx, uint32_t target, uint32_t index,
                        uint32_t *lock, uint32_t *agc, uint32_t *acquire_ms,
                        uint32_t *error_step, int32_t *error_status,
                        uint32_t *error_device_status, uint8_t *page,
                        uint32_t *page_len);

/* [FIX5] Service discovery on the entry xit_scan_entry() just locked: starts
 * the stack's normal stream path on the current frequency, parses
 * PAT/PMT/SDT/EIT p/f for at most ~3 s (stopping early once PAT + PMT + SDT
 * are collected), stops the stream, and copies up to `cap` services into
 * `services`. `*count` is the number written; `*tsid`/`*have_tsid` report the
 * transport_stream_id the stream itself carried (0 when no PAT/SDT was
 * parsed). `*elapsed_ms` is the wall clock the capture took. A locked entry
 * with no parseable tables is count 0, not an error. Returns XIT_FFI_OK,
 * XIT_FFI_ERR_ARG (NULL ctx or services with cap 0), XIT_FFI_ERR_BUSY (no
 * prepared scan, or a stream is already active) or the stream's status. */
int xit_scan_capture(xit_ctx *ctx, struct xit_ffi_service *services,
                     uint32_t cap, uint32_t *count, uint32_t *tsid,
                     uint32_t *have_tsid, uint32_t *elapsed_ms);

/* [EPG] One decoded EIT schedule event (tables 0x50..0x5F, own TS). The
 * struct is plain caller-owned data. `seq` is the collector's sequence: a new
 * or textually changed event gets a higher number than any earlier one, so a
 * caller that remembers the last sequence it handled can drain only what is
 * new (the live collector). `genre` is the content_descriptor's level byte
 * (0 = absent), split by the server into level_1/level_2 nibbles, and
 * `genre_user` its user nibble. */
#define XIT_FFI_GUIDE_MAX_EVENTS 1024u
#define XIT_FFI_GUIDE_TITLE_MAX 96u
#define XIT_FFI_GUIDE_DESC_MAX 256u
#define XIT_FFI_GUIDE_DESC_LONG_MAX 512u

struct xit_ffi_guide_event {
    uint16_t service_id;
    uint16_t event_id;
    /* [GUIDE-SI-KEY] The EIT schedule section's own SI identity. The server's
     * write path keys the guide service by (onid, tsid, service_id) and falls
     * back to (band, freq_hz, service_id) only when the header was not in the
     * clear (0/0). */
    uint16_t onid;
    uint16_t tsid;
    uint32_t start_time; /* Unix epoch seconds, JST-corrected */
    uint32_t duration;   /* seconds */
    uint8_t genre;
    uint8_t genre_user;
    /* [GUIDE-VERSION] The EIT section's 5-bit version_number and its table id.
     * A re-seen event older than the stored version of the SAME table is
     * ignored by the collector and the store; a copy from another schedule
     * table still merges field-wise (its version cycle is independent). */
    uint8_t version;
    uint8_t table_id;
    uint32_t seq; /* collector sequence, 0 = empty slot */
    char title[XIT_FFI_GUIDE_TITLE_MAX];
    char desc[XIT_FFI_GUIDE_DESC_MAX];
    char desc_long[XIT_FFI_GUIDE_DESC_LONG_MAX];
};

/* [EPG] xit_scan_capture() plus the schedule events the same bounded dwell
 * harvested. `events`/`event_cap` is a caller-owned array of
 * xit_ffi_guide_event; `*event_count` is the number written and
 * `*event_seen` the number the parser saw (>= event_count when the ring
 * recycled, so a caller can report coverage honestly). Passing
 * events == NULL (or event_cap == 0) is exactly xit_scan_capture(). Returns
 * the same statuses as xit_scan_capture(). */
int xit_scan_capture_guide(xit_ctx *ctx, struct xit_ffi_service *services,
                           uint32_t cap, uint32_t *count, uint32_t *tsid,
                           uint32_t *have_tsid, uint32_t *elapsed_ms,
                           struct xit_ffi_guide_event *events,
                           uint32_t event_cap, uint32_t *event_count,
                           uint32_t *event_seen);

/* [EPG] The live schedule view of the running stream (zero tuner cost, the
 * same live PSI collector as xit_live_services). Copies up to `event_cap`
 * events whose `seq` is greater than `since` into `events`, and reports the
 * highest sequence copied in `*last_seq` (unchanged when nothing was copied)
 * plus the total number the collector holds in `*event_count`. A caller
 * drains by looping until `*event_count == 0` or `*last_seq` stops moving.
 * `since` 0 reads the whole table. The table is a 1024-slot ring: events
 * beyond that horizon are counted by the collector but no longer readable. */
int xit_live_guide(xit_ctx *ctx, uint32_t since,
                   struct xit_ffi_guide_event *events, uint32_t event_cap,
                   uint32_t *event_count, uint32_t *last_seq);

/* [FIX5] The live EIT view of the running stream: the same PSI collector the
 * scan capture uses is fed from the stream sink at zero tuner cost, so the
 * server can show the currently-tuned service's now_title while a stream is
 * being consumed (and while a listings refresh is queued behind it). The
 * result is whatever the flowing TS has carried since the stream started; an
 * empty list is normal for a scrambled/empty stream. */
int xit_live_services(xit_ctx *ctx, struct xit_ffi_service *services,
                      uint32_t cap, uint32_t *count, uint32_t *tsid,
                      uint32_t *have_tsid);

/* [LATCHFIX] The live PAT programme loop of the running stream: one record per
 * programme in PAT order with its PMT PID and its first video and audio
 * elementary PIDs. The live service records only carry the video PID; the HLS
 * encoder pins both, so this is the audio PID's source. It reads the same PSI
 * collector as xit_live_services at zero tuner cost; a stream that has not
 * carried a PAT/PMT yet (or a scrambled/empty one) writes 0. `count` receives
 * the number written (<= cap). Returns XIT_FFI_OK or XIT_FFI_ERR_ARG (NULL ctx,
 * or NULL programs with a non-zero cap). */
#define XIT_FFI_MAX_LIVE_PROGRAMS 8u

struct xit_ffi_program_pids {
    uint16_t program_number;
    uint16_t pmt_pid;
    uint16_t video_pid;
    uint16_t audio_pid;
};

int xit_live_programs(xit_ctx *ctx, struct xit_ffi_program_pids *programs,
                      uint32_t cap, uint32_t *count);

/* The xit_scan_channel() lock values. They match the core's
 * XIT_SCAN_LOCK_* / XIT_SCAN_STEP_* constants one for one. */
#define XIT_FFI_SCAN_LOCK_NO_SIGNAL 0u
#define XIT_FFI_SCAN_LOCK_LOCKED 1u
#define XIT_FFI_SCAN_LOCK_ERROR 2u
#define XIT_FFI_SCAN_STEP_NONE 0u
#define XIT_FFI_SCAN_STEP_TUNE 1u
#define XIT_FFI_SCAN_STEP_ACQUIRE 2u
#define XIT_FFI_SCAN_STEP_STATUS_BLOCK 3u

/* Raw opaque card read/write. No APDU/T=1 semantics, ever. */
int xit_card_read(xit_ctx *ctx, uint8_t *buf, size_t cap, size_t *n);
int xit_card_write(xit_ctx *ctx, const uint8_t *buf, size_t n);

/* Last error text for ctx; invalidated by the next call on the same context.
 * A NULL context returns a static "no context" string: never NULL, and never a
 * dereference of ctx. */
const char *xit_last_error(xit_ctx *ctx);

#ifdef __cplusplus
}
#endif

#endif /* XIT_FFI_H */
