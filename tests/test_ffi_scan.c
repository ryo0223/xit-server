/* test_ffi_scan.c - [FIX4] the terrestrial scan through the C ABI.
 *
 * The scan lives behind three additive entry points: xit_scan_plan() (the
 * 40-channel plan), xit_scan_begin() (prepare the open session) and
 * xit_scan_channel() (one channel). This suite drives them through the fake
 * backend only, using the fixture keys the ABI documents:
 *
 *   lockpat=3.16   the lock byte cycles per channel, so the 40 rows are a
 *                  scripted mixture (odd channels locked with AGC 3, even
 *                  channels no_signal with agc null);
 *   scanfail=3     the third channel fails outright with XIT_FFI_ERR_IO, after
 *                  two rows completed, which proves a failed scan leaves the
 *                  session usable (a tune still works afterwards).
 *
 * It also pins the rejections: a scan begin is BUSY while a stream is active,
 * a channel without a begin is BUSY, an out-of-range channel is RANGE, and a
 * NULL context is ARG with deterministic zeroed outputs. No hardware is
 * involved; the fake's command transport is the same one the runner's dry run
 * uses.
 */
#include "test.h"

#include "xit_ffi.h"

/* Status constants only; the core card/stream headers must not be included in
 * this TU (the four D6 names collide with the ABI declarations). */
#include "xit/xit_config.h"

static xit_ctx *open_scan_ctx(const char *path)
{
    char err[256];
    xit_ctx *ctx;

    err[0] = '\0';
    ctx = xit_open("fake", path, err, sizeof(err));
    if (ctx == NULL) {
        (void)fprintf(stderr, "  open(fake, %s) failed: %s\n",
                      (path != NULL) ? path : "(null)", err);
    }
    return ctx;
}

/* One channel's ABI outputs, filled by scan_one(). */
struct scan_out {
    uint32_t lock;
    uint32_t agc;
    uint32_t acquire_ms;
    uint32_t error_step;
    int32_t error_status;
    uint32_t error_device_status;
};

static int scan_one(xit_ctx *ctx, uint32_t channel, struct scan_out *out)
{
    out->lock = 0xEEEEEEEEu;
    out->agc = 0xEEEEEEEEu;
    out->acquire_ms = 0xEEEEEEEEu;
    out->error_step = 0xEEEEEEEEu;
    out->error_status = -12345;
    out->error_device_status = 0xEEEEEEEEu;
    return xit_scan_channel(ctx, channel, &out->lock, &out->agc,
                            &out->acquire_ms, &out->error_step,
                            &out->error_status, &out->error_device_status);
}

static void plan_table(void)
{
    uint32_t index;
    uint32_t channel = 0u;
    uint64_t freq_hz = 0u;

    for (index = 0u; index < XIT_FFI_SCAN_CHANNELS; index++) {
        uint64_t want = 473142000ull + (uint64_t)index * 6000000ull;

        XIT_CHECK_INT(xit_scan_plan(index, &channel, &freq_hz), XIT_FFI_OK);
        XIT_CHECK_INT(channel, 13u + index);
        XIT_CHECK_INT(freq_hz, want);
        /* The wire conversion is kHz; a scan centre must not truncate. */
        XIT_CHECK_INT(freq_hz % 1000ull, 0u);
    }
    /* The brief's anchors. */
    XIT_CHECK_INT(xit_scan_plan(0u, &channel, &freq_hz), XIT_FFI_OK);
    XIT_CHECK_INT(freq_hz, 473142000ull); /* ch13 */
    XIT_CHECK_INT(xit_scan_plan(9u, &channel, &freq_hz), XIT_FFI_OK);
    XIT_CHECK_INT(channel, 22u);
    XIT_CHECK_INT(freq_hz, 527142000ull); /* ch22 */
    XIT_CHECK_INT(xit_scan_plan(11u, &channel, &freq_hz), XIT_FFI_OK);
    XIT_CHECK_INT(channel, 24u);
    XIT_CHECK_INT(freq_hz, 539142000ull); /* ch24 */
    XIT_CHECK_INT(xit_scan_plan(14u, &channel, &freq_hz), XIT_FFI_OK);
    XIT_CHECK_INT(channel, 27u);
    XIT_CHECK_INT(freq_hz, 557142000ull); /* ch27 */
    XIT_CHECK_INT(xit_scan_plan(39u, &channel, &freq_hz), XIT_FFI_OK);
    XIT_CHECK_INT(channel, 52u);
    XIT_CHECK_INT(freq_hz, 707142000ull); /* ch52 */

    XIT_CHECK_INT(xit_scan_plan(XIT_FFI_SCAN_CHANNELS, &channel, &freq_hz),
                  XIT_FFI_ERR_RANGE);
    XIT_CHECK_INT(xit_scan_plan(0u, NULL, NULL), XIT_FFI_ERR_ARG);
    XIT_CHECK_INT(xit_scan_plan(0u, &channel, NULL), XIT_FFI_OK);
    XIT_CHECK_INT(channel, 13u);
    XIT_CHECK_INT(xit_scan_plan(0u, NULL, &freq_hz), XIT_FFI_OK);
    XIT_CHECK_INT(freq_hz, 473142000ull);
}

static void begin_requires_a_stopped_stream(void)
{
    xit_ctx *ctx = open_scan_ctx("buffers=0,size=16544,bps=0");
    struct scan_out out;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_FFI_OK);
    XIT_CHECK_INT(xit_stream_start(ctx, 4u, 16544u), XIT_FFI_OK);
    /* A stream owns the backend's transfers: the scan refuses to start. */
    XIT_CHECK_INT(xit_scan_begin(ctx), XIT_FFI_ERR_BUSY);
    XIT_CHECK_INT(xit_stream_stop(ctx), XIT_FFI_OK);
    /* The caller's sequencing is "stop first"; nothing restarts it. */
    XIT_CHECK_INT(xit_scan_begin(ctx), XIT_FFI_OK);
    /* A second begin is a cheap idempotent preparation of the same session. */
    XIT_CHECK_INT(xit_scan_begin(ctx), XIT_FFI_OK);
    XIT_CHECK_INT(scan_one(ctx, 13u, &out), XIT_FFI_OK);
    XIT_CHECK_INT(out.lock, XIT_FFI_SCAN_LOCK_LOCKED);
    xit_close(ctx);
}

static void channel_requires_a_begin(void)
{
    xit_ctx *ctx = open_scan_ctx(NULL);
    struct scan_out out;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_FFI_OK);
    XIT_CHECK_INT(scan_one(ctx, 13u, &out), XIT_FFI_ERR_BUSY);
    /* A refused channel must not be recordable as a row. */
    XIT_CHECK_INT(out.lock, XIT_FFI_SCAN_LOCK_NO_SIGNAL);
    XIT_CHECK_INT(out.agc, XIT_FFI_SCAN_NONE);
    XIT_CHECK_INT(out.acquire_ms, XIT_FFI_SCAN_NONE);
    XIT_CHECK_INT(out.error_step, XIT_FFI_SCAN_STEP_NONE);
    XIT_CHECK_INT(out.error_status, 0);
    XIT_CHECK_INT(out.error_device_status, 0u);

    /* A re-init ends the prepared session: the next channel needs a begin. */
    XIT_CHECK_INT(xit_scan_begin(ctx), XIT_FFI_OK);
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_FFI_OK);
    XIT_CHECK_INT(scan_one(ctx, 13u, &out), XIT_FFI_ERR_BUSY);
    xit_close(ctx);
}

/* The scripted 40-channel result: odd channels locked (AGC 3), even channels
 * no_signal (agc null, acquire null), one device session, no re-open. The
 * pattern cycles, so a second scan starts from the first byte again. */
static void full_scripted_scan(void)
{
    xit_ctx *ctx = open_scan_ctx("lockpat=3.16");
    struct scan_out out;
    uint32_t index;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_FFI_OK);
    XIT_CHECK_INT(xit_scan_begin(ctx), XIT_FFI_OK);
    for (index = 0u; index < XIT_FFI_SCAN_CHANNELS; index++) {
        uint32_t channel = 13u + index;
        int want_locked = ((index % 2u) == 0u);

        XIT_CHECK_INT(scan_one(ctx, channel, &out), XIT_FFI_OK);
        XIT_CHECK_INT(out.lock, want_locked ? XIT_FFI_SCAN_LOCK_LOCKED
                                            : XIT_FFI_SCAN_LOCK_NO_SIGNAL);
        XIT_CHECK_INT(out.error_step, XIT_FFI_SCAN_STEP_NONE);
        XIT_CHECK_INT(out.error_status, 0);
        XIT_CHECK_INT(out.error_device_status, 0u);
        if (want_locked) {
            XIT_CHECK_INT(out.agc, 3u);
            XIT_CHECK(out.acquire_ms != XIT_FFI_SCAN_NONE);
        } else {
            /* [FIX3B] No status block on a no-signal channel: agc null. */
            XIT_CHECK_INT(out.agc, XIT_FFI_SCAN_NONE);
            XIT_CHECK_INT(out.acquire_ms, XIT_FFI_SCAN_NONE);
        }
    }

    /* A second scan on the same context works and restarts the pattern. */
    XIT_CHECK_INT(xit_scan_begin(ctx), XIT_FFI_OK);
    XIT_CHECK_INT(scan_one(ctx, 13u, &out), XIT_FFI_OK);
    XIT_CHECK_INT(out.lock, XIT_FFI_SCAN_LOCK_LOCKED);
    XIT_CHECK_INT(out.agc, 3u);
    xit_close(ctx);
}

/* The failed-scan robustness pin: a channel job that fails outright is a
 * negative status (not a row); the device context stays usable, so a tune and
 * a fresh scan both work afterwards. */
static void failed_scan_leaves_the_session_usable(void)
{
    xit_ctx *ctx = open_scan_ctx("lockpat=3,scanfail=3");
    struct scan_out out;
    uint8_t lock_byte = 0u;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_FFI_OK);
    XIT_CHECK_INT(xit_scan_begin(ctx), XIT_FFI_OK);
    XIT_CHECK_INT(scan_one(ctx, 13u, &out), XIT_FFI_OK);
    XIT_CHECK_INT(out.lock, XIT_FFI_SCAN_LOCK_LOCKED);
    XIT_CHECK_INT(scan_one(ctx, 14u, &out), XIT_FFI_OK);
    XIT_CHECK_INT(out.lock, XIT_FFI_SCAN_LOCK_LOCKED);

    /* The third channel fails before it runs: the caller gets IO, not a row. */
    XIT_CHECK_INT(scan_one(ctx, 15u, &out), XIT_FFI_ERR_IO);
    XIT_CHECK_INT(out.lock, XIT_FFI_SCAN_LOCK_NO_SIGNAL);
    XIT_CHECK_INT(out.agc, XIT_FFI_SCAN_NONE);
    XIT_CHECK_INT(out.acquire_ms, XIT_FFI_SCAN_NONE);

    /* The device session is still usable: a normal tune and lock poll work. */
    XIT_CHECK_INT(xit_tune(ctx, 0, 539142000ull), XIT_FFI_OK);
    XIT_CHECK_INT(xit_lock(ctx, &lock_byte), XIT_FFI_OK);
    XIT_CHECK_INT(lock_byte, 0x03);

    /* And a new scan can start and complete its first channel. */
    XIT_CHECK_INT(xit_scan_begin(ctx), XIT_FFI_OK);
    XIT_CHECK_INT(scan_one(ctx, 13u, &out), XIT_FFI_OK);
    XIT_CHECK_INT(out.lock, XIT_FFI_SCAN_LOCK_LOCKED);
    xit_close(ctx);
}

static void channel_arguments(void)
{
    xit_ctx *ctx = open_scan_ctx(NULL);
    struct scan_out out;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_FFI_OK);
    XIT_CHECK_INT(xit_scan_begin(ctx), XIT_FFI_OK);

    XIT_CHECK_INT(scan_one(ctx, 12u, &out), XIT_FFI_ERR_RANGE);
    XIT_CHECK_INT(scan_one(ctx, 53u, &out), XIT_FFI_ERR_RANGE);
    XIT_CHECK_INT(scan_one(ctx, 0u, &out), XIT_FFI_ERR_RANGE);
    XIT_CHECK_INT(scan_one(ctx, 255u, &out), XIT_FFI_ERR_RANGE);

    /* Every output is optional, including all of them. */
    XIT_CHECK_INT(xit_scan_channel(ctx, 13u, NULL, NULL, NULL, NULL, NULL, NULL),
                  XIT_FFI_OK);
    XIT_CHECK_INT(xit_scan_begin(NULL), XIT_FFI_ERR_ARG);
    XIT_CHECK_INT(xit_scan_channel(NULL, 13u, &out.lock, &out.agc,
                                   &out.acquire_ms, &out.error_step,
                                   &out.error_status, &out.error_device_status),
                  XIT_FFI_ERR_ARG);
    XIT_CHECK_INT(out.lock, XIT_FFI_SCAN_LOCK_NO_SIGNAL);
    XIT_CHECK_INT(out.agc, XIT_FFI_SCAN_NONE);
    xit_close(ctx);
}

/* The fixture parser is part of the ABI's documented fake `path`; a malformed
 * value must refuse the open, not silently select a different script. */
static void malformed_scan_fixtures_are_refused(void)
{
    char err[256];
    static const char *const bad[] = {
        "lockpat=", "lockpat=3.", "lockpat=.3", "lockpat=3.256",
        "lockpat=3..16", "scanms=3001", "scanfail=x"
    };
    size_t i;

    for (i = 0u; i < sizeof(bad) / sizeof(bad[0]); i++) {
        err[0] = '\0';
        XIT_CHECK(xit_open("fake", bad[i], err, sizeof(err)) == NULL);
        XIT_CHECK(err[0] != '\0');
    }
}

/* [FIX5] The three target plans. BS-01 and the two capture-proven satellite
 * frequencies are the brief's cross-checks; the CS grid's last entry is the
 * capture's CS-257 transponder (12.731 GHz). */
static void target_plans(void)
{
    uint32_t count = 0u;
    uint32_t channel = 0u;
    uint32_t wire_field = 0u;
    uint64_t freq_hz = 0u;
    char label[16];

    XIT_CHECK_INT(xit_scan_target_plan_count(XIT_FFI_SCAN_TARGET_TERRESTRIAL,
                                             &count),
                  XIT_FFI_OK);
    XIT_CHECK_INT(count, 40u);
    XIT_CHECK_INT(xit_scan_target_plan_count(XIT_FFI_SCAN_TARGET_BS, &count),
                  XIT_FFI_OK);
    XIT_CHECK_INT(count, 12u);
    XIT_CHECK_INT(xit_scan_target_plan_count(XIT_FFI_SCAN_TARGET_CS, &count),
                  XIT_FFI_OK);
    XIT_CHECK_INT(count, 12u);
    XIT_CHECK_INT(xit_scan_target_plan_count(99u, &count), XIT_FFI_ERR_ARG);

    XIT_CHECK_INT(xit_scan_target_plan(XIT_FFI_SCAN_TARGET_BS, 0u, &channel,
                                       &freq_hz, &wire_field, label,
                                       sizeof(label)),
                  XIT_FFI_OK);
    XIT_CHECK_INT(channel, 1u);
    XIT_CHECK_INT(freq_hz, 11727480000ull); /* BS-01 */
    XIT_CHECK_INT(wire_field, 262370u);
    XIT_CHECK_STR(label, "BS-01");

    XIT_CHECK_INT(xit_scan_target_plan(XIT_FFI_SCAN_TARGET_BS, 7u, &channel,
                                       &freq_hz, &wire_field, label,
                                       sizeof(label)),
                  XIT_FFI_OK);
    XIT_CHECK_INT(channel, 15u);
    XIT_CHECK_INT(freq_hz, 11996000000ull); /* BS-15 */
    XIT_CHECK_INT(wire_field, 329500u);
    XIT_CHECK_STR(label, "BS-15");

    XIT_CHECK_INT(xit_scan_target_plan(XIT_FFI_SCAN_TARGET_BS, 11u, &channel,
                                       &freq_hz, &wire_field, label,
                                       sizeof(label)),
                  XIT_FFI_OK);
    XIT_CHECK_INT(channel, 23u);
    XIT_CHECK_INT(freq_hz, 12149440000ull); /* BS-23 */
    XIT_CHECK_STR(label, "BS-23");

    XIT_CHECK_INT(xit_scan_target_plan(XIT_FFI_SCAN_TARGET_CS, 0u, &channel,
                                       &freq_hz, &wire_field, label,
                                       sizeof(label)),
                  XIT_FFI_OK);
    XIT_CHECK_INT(channel, 2u);
    XIT_CHECK_INT(freq_hz, 12291000000ull); /* CS-2 */
    XIT_CHECK_INT(wire_field, 403250u);
    XIT_CHECK_STR(label, "CS-2");

    XIT_CHECK_INT(xit_scan_target_plan(XIT_FFI_SCAN_TARGET_CS, 1u, &channel,
                                       &freq_hz, &wire_field, label,
                                       sizeof(label)),
                  XIT_FFI_OK);
    XIT_CHECK_INT(freq_hz, 12331000000ull); /* CS-4 */
    XIT_CHECK_INT(wire_field, 413250u);

    XIT_CHECK_INT(xit_scan_target_plan(XIT_FFI_SCAN_TARGET_CS, 11u, &channel,
                                       &freq_hz, &wire_field, label,
                                       sizeof(label)),
                  XIT_FFI_OK);
    XIT_CHECK_INT(channel, 24u);
    XIT_CHECK_INT(freq_hz, 12731000000ull); /* CS-24, the CS-257 transponder */
    XIT_CHECK_INT(wire_field, 513250u);
    XIT_CHECK_STR(label, "CS-24");

    XIT_CHECK_INT(xit_scan_target_plan(XIT_FFI_SCAN_TARGET_CS, 12u, &channel,
                                       &freq_hz, &wire_field, label,
                                       sizeof(label)),
                  XIT_FFI_ERR_RANGE);
    XIT_CHECK_INT(xit_scan_target_plan(99u, 0u, &channel, &freq_hz,
                                       &wire_field, label, sizeof(label)),
                  XIT_FFI_ERR_ARG);
    XIT_CHECK_INT(xit_scan_target_plan(XIT_FFI_SCAN_TARGET_BS, 0u, NULL, NULL,
                                       NULL, NULL, 0u),
                  XIT_FFI_ERR_ARG);
    /* Every output but the label is optional. */
    XIT_CHECK_INT(xit_scan_target_plan(XIT_FFI_SCAN_TARGET_BS, 0u, NULL, NULL,
                                       NULL, label, sizeof(label)),
                  XIT_FFI_OK);
    XIT_CHECK_STR(label, "BS-01");
}

/* [FIX5] A scripted satellite walk across the BS plan: odd entries locked
 * (AGC 3), even entries no_signal, and every locked entry's service capture
 * returns the generated two-service multiplex. CS then runs on the same
 * context (the band is already selected; a second begin is idempotent). */
static void satellite_scan_with_services(void)
{
    xit_ctx *ctx = open_scan_ctx("lockpat=3.16,psimux=1");
    struct scan_out out;
    struct xit_ffi_service services[4];
    uint32_t count = 0u;
    uint32_t tsid = 0u;
    uint32_t have_tsid = 0u;
    uint32_t elapsed = 0u;
    uint32_t index;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_FFI_OK);
    XIT_CHECK_INT(xit_scan_entry(ctx, XIT_FFI_SCAN_TARGET_BS, 0u, &out.lock,
                                 &out.agc, &out.acquire_ms, &out.error_step,
                                 &out.error_status, &out.error_device_status),
                  XIT_FFI_ERR_BUSY);
    XIT_CHECK_INT(xit_scan_begin_target(ctx, XIT_FFI_SCAN_TARGET_BS),
                  XIT_FFI_OK);
    for (index = 0u; index < XIT_FFI_SCAN_BS_COUNT; index++) {
        int want_locked = ((index % 2u) == 0u);

        XIT_CHECK_INT(xit_scan_entry(ctx, XIT_FFI_SCAN_TARGET_BS, index,
                                     &out.lock, &out.agc, &out.acquire_ms,
                                     &out.error_step, &out.error_status,
                                     &out.error_device_status),
                      XIT_FFI_OK);
        XIT_CHECK_INT(out.lock, want_locked ? XIT_FFI_SCAN_LOCK_LOCKED
                                            : XIT_FFI_SCAN_LOCK_NO_SIGNAL);
        XIT_CHECK_INT(xit_scan_capture(ctx, services, 4u, &count, &tsid,
                                       &have_tsid, &elapsed),
                      XIT_FFI_OK);
        if (want_locked) {
            XIT_CHECK_INT(count, 2u);
            XIT_CHECK_INT(tsid, 0x1234u);
            XIT_CHECK_INT(have_tsid, 1u);
            XIT_CHECK_INT(services[0].service_id, 0x0400u);
            XIT_CHECK_STR(services[0].service_name, "XIT Fake 1");
            XIT_CHECK_STR(services[0].provider_name, "XIT");
            XIT_CHECK_STR(services[0].now_title, "Fake Programme 1");
            /* [AUDIOPID] The FAKE PMT's ES walk reaches the ABI record: PMT,
             * video and the first audio ES (AAC 0x0F, PID 0x0102). */
            XIT_CHECK_INT(services[0].pmt_pid, 0x0100u);
            XIT_CHECK_INT(services[0].video_pid, 0x0101u);
            XIT_CHECK_INT(services[0].audio_pid, 0x0102u);
            XIT_CHECK_STR(services[1].service_name, "XIT Fake 2");
            XIT_CHECK_STR(services[1].now_title, "Fake Programme 2");
            /* The second programme's PMT has video only: the ES walk must
             * leave audio 0 rather than inventing or copying the video PID. */
            XIT_CHECK_INT(services[1].pmt_pid, 0x0101u);
            XIT_CHECK_INT(services[1].video_pid, 0x0103u);
            XIT_CHECK_INT(services[1].audio_pid, 0u);
            /* [GHOSTDEDUP] The SDT-actual identity reaches the ABI: this
             * service is on the captured TS and its home is its TSID. */
            XIT_CHECK_INT(services[0].on_this_ts, 1u);
            XIT_CHECK_INT(services[0].home_known, 1u);
            XIT_CHECK_INT(services[0].home_tsid, 0x1234u);
            XIT_CHECK_INT(services[0].original_network_id, 1u);
        } else {
            XIT_CHECK_INT(count, 0u);
            XIT_CHECK_INT(have_tsid, 0u);
        }
    }
    /* The CS plan on the same prepared session: the band select is repeated
     * (harmless) and the walk starts from the plan's first entry. */
    XIT_CHECK_INT(xit_scan_begin_target(ctx, XIT_FFI_SCAN_TARGET_CS),
                  XIT_FFI_OK);
    XIT_CHECK_INT(xit_scan_entry(ctx, XIT_FFI_SCAN_TARGET_CS, 0u, &out.lock,
                                 &out.agc, &out.acquire_ms, &out.error_step,
                                 &out.error_status, &out.error_device_status),
                  XIT_FFI_OK);
    XIT_CHECK_INT(out.lock, XIT_FFI_SCAN_LOCK_LOCKED);

    /* Argument fences. */
    XIT_CHECK_INT(xit_scan_begin_target(ctx, 99u), XIT_FFI_ERR_ARG);
    XIT_CHECK_INT(xit_scan_begin_target(NULL, XIT_FFI_SCAN_TARGET_BS),
                  XIT_FFI_ERR_ARG);
    XIT_CHECK_INT(xit_scan_entry(ctx, 99u, 0u, NULL, NULL, NULL, NULL, NULL,
                                 NULL),
                  XIT_FFI_ERR_ARG);
    XIT_CHECK_INT(xit_scan_entry(ctx, XIT_FFI_SCAN_TARGET_CS, 12u, NULL, NULL,
                                 NULL, NULL, NULL, NULL),
                  XIT_FFI_ERR_RANGE);
    XIT_CHECK_INT(xit_scan_capture(ctx, NULL, 4u, &count, &tsid, &have_tsid,
                                   &elapsed),
                  XIT_FFI_ERR_ARG);
    XIT_CHECK_INT(xit_scan_capture(ctx, services, 0u, &count, &tsid,
                                   &have_tsid, &elapsed),
                  XIT_FFI_ERR_ARG);
    XIT_CHECK_INT(xit_scan_capture(NULL, services, 4u, &count, &tsid,
                                   &have_tsid, &elapsed),
                  XIT_FFI_ERR_ARG);
    xit_close(ctx);
}

/* [FIX5] With no PSI in the fake stream, the capture has no PAT/SDT TSID; the
 * CCP-25 record-proven table supplies BS-01's 0x4011. The stream's own PAT
 * would win when present (satellite_scan_with_services pins 0x1234). */
static void satellite_capture_without_tables_uses_the_tsid_table(void)
{
    xit_ctx *ctx = open_scan_ctx("lockpat=3");
    struct scan_out out;
    struct xit_ffi_service services[4];
    uint32_t count = 0u;
    uint32_t tsid = 0u;
    uint32_t have_tsid = 0u;
    uint32_t elapsed = 0u;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_FFI_OK);
    XIT_CHECK_INT(xit_scan_begin_target(ctx, XIT_FFI_SCAN_TARGET_BS),
                  XIT_FFI_OK);
    XIT_CHECK_INT(xit_scan_entry(ctx, XIT_FFI_SCAN_TARGET_BS, 0u, &out.lock,
                                 &out.agc, &out.acquire_ms, &out.error_step,
                                 &out.error_status, &out.error_device_status),
                  XIT_FFI_OK);
    XIT_CHECK_INT(out.lock, XIT_FFI_SCAN_LOCK_LOCKED);
    XIT_CHECK_INT(xit_scan_capture(ctx, services, 4u, &count, &tsid,
                                   &have_tsid, &elapsed),
                  XIT_FFI_OK);
    XIT_CHECK_INT(count, 0u);
    XIT_CHECK_INT(have_tsid, 1u);
    XIT_CHECK_INT(tsid, 0x4011u);
    xit_close(ctx);
}

/* [FIX5] A capture before any locked entry is an empty list, not an error. */
static void capture_before_a_lock_is_empty(void)
{
    xit_ctx *ctx = open_scan_ctx("lockpat=16,psimux=1");
    struct scan_out out;
    struct xit_ffi_service services[2];
    uint32_t count = 9u;
    uint32_t tsid = 9u;
    uint32_t have_tsid = 9u;
    uint32_t elapsed = 9u;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_FFI_OK);
    XIT_CHECK_INT(xit_scan_begin_target(ctx, XIT_FFI_SCAN_TARGET_BS),
                  XIT_FFI_OK);
    XIT_CHECK_INT(xit_scan_entry(ctx, XIT_FFI_SCAN_TARGET_BS, 0u, &out.lock,
                                 &out.agc, &out.acquire_ms, &out.error_step,
                                 &out.error_status, &out.error_device_status),
                  XIT_FFI_OK);
    XIT_CHECK_INT(out.lock, XIT_FFI_SCAN_LOCK_NO_SIGNAL);
    XIT_CHECK_INT(xit_scan_capture(ctx, services, 2u, &count, &tsid,
                                   &have_tsid, &elapsed),
                  XIT_FFI_OK);
    XIT_CHECK_INT(count, 0u);
    XIT_CHECK_INT(tsid, 0u);
    XIT_CHECK_INT(have_tsid, 0u);
    xit_close(ctx);
}

/* [FIX5] The live EIT view: the C owner's sink parses the flowing stream, so
 * the server gets the current service's now_title at zero tuner cost. */
static void live_services_from_the_stream(void)
{
    xit_ctx *ctx = open_scan_ctx("buffers=0,size=16384,bps=0,psimux=1");
    struct xit_ffi_service services[4];
    uint32_t count = 9u;
    uint32_t tsid = 0u;
    uint32_t have_tsid = 0u;
    uint8_t buffer[188u * 4u];
    int got_data = 0;
    int attempt;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_FFI_OK);
    XIT_CHECK_INT(xit_tune(ctx, 1, 11727480000ull), XIT_FFI_OK);
    /* Before a stream the view is empty, not an error. */
    XIT_CHECK_INT(xit_live_services(ctx, services, 4u, &count, &tsid,
                                    &have_tsid),
                  XIT_FFI_OK);
    XIT_CHECK_INT(count, 0u);
    XIT_CHECK_INT(xit_stream_start(ctx, 4u, 16384u), XIT_FFI_OK);
    for (attempt = 0; attempt < 20 && got_data == 0; attempt++) {
        int32_t read = xit_stream_read(ctx, buffer, sizeof(buffer), 200u);

        if (read > 0) {
            got_data = 1;
        }
    }
    XIT_CHECK(got_data != 0);
    XIT_CHECK_INT(xit_live_services(ctx, services, 4u, &count, &tsid,
                                    &have_tsid),
                  XIT_FFI_OK);
    XIT_CHECK_INT(count, 2u);
    XIT_CHECK_INT(have_tsid, 1u);
    XIT_CHECK_INT(tsid, 0x1234u);
    XIT_CHECK_STR(services[0].service_name, "XIT Fake 1");
    XIT_CHECK_STR(services[0].now_title, "Fake Programme 1");
    XIT_CHECK_INT(xit_stream_stop(ctx), XIT_FFI_OK);
    XIT_CHECK_INT(xit_live_services(NULL, services, 4u, &count, &tsid,
                                    &have_tsid),
                  XIT_FFI_ERR_ARG);
    xit_close(ctx);
}

/* [FIX8] The satellite acquisition page through the frozen ABI. A satellite
 * tune's lock poll returns the mapped state and the raw 3-byte page; the plain
 * one-output call returns the same state. A satellite scan entry reports the
 * same page; a terrestrial entry reports page_len 0 (its one-byte page is not
 * part of the pre-FIX8 row). */
static void satellite_page_through_the_abi(void)
{
    xit_ctx *ctx = open_scan_ctx("lockpat=3");
    struct scan_out out;
    uint8_t state = 0u;
    uint8_t page[3] = {0u, 0u, 0u};
    uint32_t page_len = 0u;

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_FFI_OK);
    XIT_CHECK_INT(xit_tune(ctx, 1, 11996000000ull), XIT_FFI_OK);
    XIT_CHECK_INT(xit_lock_page(ctx, &state, page, &page_len), XIT_FFI_OK);
    XIT_CHECK_INT(state, 0x03u);
    XIT_CHECK_INT(page_len, 3u);
    XIT_CHECK_INT(page[0], 0x35u);
    XIT_CHECK_INT(page[1], 0x00u);
    XIT_CHECK_INT(page[2], 0x7Cu);
    XIT_CHECK_INT(xit_lock(ctx, &state), XIT_FFI_OK);
    XIT_CHECK_INT(state, 0x03u);
    XIT_CHECK_INT(xit_lock_page(ctx, NULL, NULL, NULL), XIT_FFI_ERR_ARG);
    XIT_CHECK_INT(xit_lock_page(NULL, &state, page, &page_len),
                  XIT_FFI_ERR_ARG);

    XIT_CHECK_INT(xit_scan_begin_target(ctx, XIT_FFI_SCAN_TARGET_BS),
                  XIT_FFI_OK);
    (void)memset(page, 0, sizeof(page));
    page_len = 0u;
    XIT_CHECK_INT(xit_scan_entry_page(
                      ctx, XIT_FFI_SCAN_TARGET_BS, 0u, &out.lock, &out.agc,
                      &out.acquire_ms, &out.error_step, &out.error_status,
                      &out.error_device_status, page, &page_len),
                  XIT_FFI_OK);
    XIT_CHECK_INT(out.lock, XIT_FFI_SCAN_LOCK_LOCKED);
    XIT_CHECK_INT(out.agc, 0x7Cu);
    XIT_CHECK_INT(page_len, 3u);
    XIT_CHECK_INT(page[0], 0x35u);
    XIT_CHECK_INT(page[1], 0x00u);
    XIT_CHECK_INT(page[2], 0x7Cu);
    xit_close(ctx);

    /* Terrestrial keeps its one-byte poll and reports no raw page. */
    ctx = open_scan_ctx("lockpat=3");
    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_FFI_OK);
    XIT_CHECK_INT(xit_tune(ctx, 0, 473142000ull), XIT_FFI_OK);
    page_len = 99u;
    XIT_CHECK_INT(xit_lock_page(ctx, &state, page, &page_len), XIT_FFI_OK);
    XIT_CHECK_INT(state, 0x03u);
    XIT_CHECK_INT(page_len, 1u);
    XIT_CHECK_INT(page[0], 0x03u);
    xit_close(ctx);
}

/* [GUIDE-RING] Full-cycle ch22 (342-event) regression through the frozen
 * ABI 13 FFI ring: scan_capture_guide returns all 342 events, live_guide
 * returns all 342 with 0 repeat churn and preserves event #0's title after
 * an 0x58 extended-only copy, and an ABI-13 caller passing event_cap = 256
 * drains 256 + 86 = 342 events across two cursor calls. */
static void ch22_342_event_cycle_through_ffi_ring_and_abi13_cap(void)
{
    static struct xit_ffi_service services[8];
    static struct xit_ffi_guide_event events[XIT_FFI_GUIDE_MAX_EVENTS];
    static struct xit_ffi_guide_event legacy[256];
    uint32_t svc_count = 0u;
    uint32_t tsid = 0u;
    uint32_t have_tsid = 0u;
    uint32_t elapsed = 0u;
    uint32_t ev_count = 0u;
    uint32_t ev_seen = 0u;
    uint32_t last_seq = 0u;
    uint32_t prev_seq = 0u;
    uint32_t total = 0u;
    uint32_t i;
    uint8_t buf[188u * 4u];
    int got_data = 0;
    int attempt;
    xit_ctx *ctx = open_scan_ctx(
        "buffers=0,size=16384,bps=0,lockpat=3,psimux=1,psiguide=342");

    XIT_CHECK(ctx != NULL);
    if (ctx == NULL) {
        return;
    }
    XIT_CHECK_INT(xit_init(ctx, 1), XIT_FFI_OK);

    /* 1. Scan capture path: all 342 unique events returned, 0 lost. */
    XIT_CHECK_INT(xit_scan_begin_target(ctx, XIT_FFI_SCAN_TARGET_TERRESTRIAL),
                  XIT_FFI_OK);
    {
        struct scan_out out;
        XIT_CHECK_INT(scan_one(ctx, 13u, &out), XIT_FFI_OK);
        XIT_CHECK_INT(out.lock, XIT_FFI_SCAN_LOCK_LOCKED);
    }
    XIT_CHECK_INT(xit_scan_capture_guide(ctx, services, 8u, &svc_count, &tsid,
                                         &have_tsid, &elapsed, events,
                                         XIT_FFI_GUIDE_MAX_EVENTS, &ev_count,
                                         &ev_seen),
                  XIT_FFI_OK);
    XIT_CHECK_INT(ev_count, 342u);
    XIT_CHECK(ev_seen >= 342u);
    XIT_CHECK_STR(events[0].title, "Ch22 Event 0");

    /* 2. Live guide path: all 342 events, 0 repeat churn, event #0 title kept. */
    XIT_CHECK_INT(xit_tune(ctx, 0, 527142000ull), XIT_FFI_OK);
    XIT_CHECK_INT(xit_stream_start(ctx, 4u, 16384u), XIT_FFI_OK);
    for (attempt = 0; attempt < 20 && got_data == 0; attempt++) {
        if (xit_stream_read(ctx, buf, sizeof(buf), 200u) > 0) {
            got_data = 1;
        }
    }
    XIT_CHECK(got_data != 0);

    XIT_CHECK_INT(xit_live_guide(ctx, 0u, events, XIT_FFI_GUIDE_MAX_EVENTS,
                                 &ev_count, &last_seq),
                  XIT_FFI_OK);
    XIT_CHECK_INT(ev_count, 342u);
    XIT_CHECK(last_seq > 0u);
    {
        int found_ev0 = 0;
        for (i = 0u; i < ev_count; i++) {
            if (events[i].event_id == 1u) {
                XIT_CHECK_STR(events[i].title, "Ch22 Event 0");
                XIT_CHECK_STR(events[i].desc_long,
                              "Extended only copy for event 0");
                found_ev0 = 1;
            }
        }
        XIT_CHECK_INT(found_ev0, 1);
    }

    /* Subsequent poll after repeat cycle must yield 0 new events and keep last_seq. */
    prev_seq = last_seq;
    XIT_CHECK_INT(xit_live_guide(ctx, prev_seq, events,
                                 XIT_FFI_GUIDE_MAX_EVENTS, &ev_count,
                                 &last_seq),
                  XIT_FFI_OK);
    XIT_CHECK_INT(ev_count, 0u);
    XIT_CHECK_INT(last_seq, prev_seq);

    /* 3. ABI-13 backward-cap compatibility: event_cap = 256 drains 256 + 86 = 342
     * across two cursor calls with strictly ascending seq. */
    last_seq = 0u;
    XIT_CHECK_INT(xit_live_guide(ctx, 0u, legacy, 256u, &ev_count, &last_seq),
                  XIT_FFI_OK);
    XIT_CHECK_INT(ev_count, 256u);
    for (i = 1u; i < ev_count; i++) {
        XIT_CHECK(legacy[i].seq > legacy[i - 1u].seq);
    }
    total += ev_count;
    prev_seq = last_seq;

    XIT_CHECK_INT(xit_live_guide(ctx, prev_seq, legacy, 256u, &ev_count,
                                 &last_seq),
                  XIT_FFI_OK);
    XIT_CHECK_INT(ev_count, 86u);
    XIT_CHECK(legacy[0].seq > prev_seq);
    for (i = 1u; i < ev_count; i++) {
        XIT_CHECK(legacy[i].seq > legacy[i - 1u].seq);
    }
    total += ev_count;
    XIT_CHECK_INT(total, 342u);

    XIT_CHECK_INT(xit_stream_stop(ctx), XIT_FFI_OK);
    xit_close(ctx);
}

TEST_MAIN_BEGIN()
    RUN(plan_table);
    RUN(begin_requires_a_stopped_stream);
    RUN(channel_requires_a_begin);
    RUN(full_scripted_scan);
    RUN(failed_scan_leaves_the_session_usable);
    RUN(channel_arguments);
    RUN(malformed_scan_fixtures_are_refused);
    RUN(target_plans);
    RUN(satellite_scan_with_services);
    RUN(satellite_capture_without_tables_uses_the_tsid_table);
    RUN(capture_before_a_lock_is_empty);
    RUN(live_services_from_the_stream);
    RUN(satellite_page_through_the_abi);
    RUN(ch22_342_event_cycle_through_ffi_ring_and_abi13_cap);
TEST_MAIN_END()
