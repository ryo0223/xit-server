/* test_scan.c - [FIX3] the terrestrial channel scan: mapping, serialisation
 * and the per-channel composition.
 *
 * Four parts:
 *   - the channel -> Hz table is pinned at the anchors the brief names
 *     (ch24 = 539142000, ch22 = 527142000, ch27 = 557142000) and every one of
 *     the 40 channels is checked against 473142 + (ch-13)*6000 kHz;
 *   - the JSON and human-readable serialisers are checked byte for byte
 *     against fixed rows, including the acquire_ms null rule, the agc null rule
 *     for a no-signal channel and the error object of an ERROR row;
 *   - xit_scan_run() is driven against the fake backend: 40 rows in one device
 *     session, locked and no-signal arms, the captured pre-tune pacing, the
 *     status block only after a lock, and no re-open;
 *   - [FIX3B] the two per-channel error paths: a refused pre-tune write (the
 *     bench's exact abort) and a refused status-block page select. Both record
 *     the channel as "error" and continue with the remaining channels.
 *
 * The runner-level CTest cases in tests/CMakeLists.txt pin the CLI wiring and
 * the summary lines; this file pins the data and the composition.
 */
#include "test.h"

#include <stdio.h>
#include <string.h>

#include "xit/xit_config.h"
#include "xit/xit_device.h"
#include "xit/xit_replay.h"
#include "xit/xit_tune.h"
#include "scan.h"
#include "xit_fake.h"

/* --- the channel table ----------------------------------------------------- */

static void channel_table_anchors(void)
{
    uint64_t hz = 0u;


    /* The brief's three ground-truth anchors: the two receivable bench
     * channels and the UHF-27 value VERIFY-CCP15 uses. */
    XIT_CHECK_INT(xit_scan_terrestrial_freq_hz(13u, &hz), XIT_OK);
    XIT_CHECK_INT(hz, 473142000ull);
    XIT_CHECK_INT(xit_scan_terrestrial_freq_hz(22u, &hz), XIT_OK);
    XIT_CHECK_INT(hz, 527142000ull);
    XIT_CHECK_INT(xit_scan_terrestrial_freq_hz(24u, &hz), XIT_OK);
    XIT_CHECK_INT(hz, 539142000ull);
    XIT_CHECK_INT(xit_scan_terrestrial_freq_hz(27u, &hz), XIT_OK);
    XIT_CHECK_INT(hz, 557142000ull);
    XIT_CHECK_INT(xit_scan_terrestrial_freq_hz(52u, &hz), XIT_OK);
    XIT_CHECK_INT(hz, 707142000ull);
}

static void channel_table_formula(void)
{
    unsigned channel;

    for (channel = XIT_SCAN_TERR_FIRST_CHANNEL;
         channel <= XIT_SCAN_TERR_LAST_CHANNEL; channel++) {
        uint64_t hz = 0u;
        uint64_t want = 473142000ull +
                        (uint64_t)(channel - 13u) * 6000000ull;

        XIT_CHECK_INT(xit_scan_terrestrial_freq_hz(channel, &hz), XIT_OK);
        XIT_CHECK_INT(hz, want);
        /* Every centre is an exact kHz multiple: the core's wire conversion
         * (khz = Hz / 1000) must not truncate a scan frequency. */
        XIT_CHECK_INT(hz % 1000ull, 0u);
    }
}

static void channel_table_range(void)
{
    uint64_t hz = 0u;

    XIT_CHECK_INT(xit_scan_terrestrial_freq_hz(12u, &hz), XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_scan_terrestrial_freq_hz(53u, &hz), XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_scan_terrestrial_freq_hz(0u, &hz), XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_scan_terrestrial_freq_hz(255u, &hz), XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_scan_terrestrial_freq_hz(13u, NULL), XIT_ERR_ARG);
}

/* --- names ----------------------------------------------------------------- */

static void scan_state_names(void)
{
    XIT_CHECK_STR(xit_scan_lock_name(XIT_SCAN_LOCK_LOCKED), "locked");
    XIT_CHECK_STR(xit_scan_lock_name(XIT_SCAN_LOCK_NO_SIGNAL), "no_signal");
    XIT_CHECK_STR(xit_scan_lock_name(XIT_SCAN_LOCK_ERROR), "error");
    XIT_CHECK_STR(xit_scan_error_step_name(XIT_SCAN_STEP_NONE), "none");
    XIT_CHECK_STR(xit_scan_error_step_name(XIT_SCAN_STEP_TUNE), "tune");
    XIT_CHECK_STR(xit_scan_error_step_name(XIT_SCAN_STEP_ACQUIRE), "acquire");
    XIT_CHECK_STR(xit_scan_error_step_name(XIT_SCAN_STEP_STATUS_BLOCK),
                  "status_block");
}

/* --- serialisation --------------------------------------------------------- */

static void read_tmpfile(FILE *f, char *buf, size_t cap)
{
    size_t n;

    XIT_CHECK(f != NULL);
    if (f == NULL) {
        buf[0] = '\0';
        return;
    }
    (void)fflush(f);
    (void)rewind(f);
    n = fread(buf, 1u, cap - 1u, f);
    buf[n] = '\0';
}

static void json_rows(void)
{
    static const char want[] =
        "[\n"
        "  {\"channel\":13,\"freq_hz\":473142000,\"lock\":\"no_signal\","
        "\"agc\":null,\"acquire_ms\":null},\n"
        "  {\"channel\":24,\"freq_hz\":539142000,\"lock\":\"locked\","
        "\"agc\":124,\"acquire_ms\":812},\n"
        "  {\"channel\":25,\"freq_hz\":545142000,\"lock\":\"error\","
        "\"agc\":null,\"acquire_ms\":null,\"error\":{\"step\":"
        "\"status_block\",\"status\":-9,\"device_status\":21,\"name\":"
        "\"device reported non-zero status\"}},\n"
        "  {\"channel\":26,\"freq_hz\":551142000,\"lock\":\"error\","
        "\"agc\":null,\"acquire_ms\":null,\"error\":{\"step\":\"tune\","
        "\"status\":-4,\"device_status\":0,\"name\":\"transport timeout\"}}\n"
        "]\n";
    struct xit_scan_result rows[4];
    char buf[2048];
    FILE *f;

    (void)memset(rows, 0, sizeof(rows));
    rows[0].channel = 13u;
    rows[0].freq_hz = 473142000ull;
    rows[0].locked = XIT_SCAN_LOCK_NO_SIGNAL;
    /* No status block on a no-signal channel: have_agc stays 0 and the JSON
     * writes agc null even if the raw byte happens to be non-zero. */
    rows[0].agc = 0x0Eu;
    rows[1].channel = 24u;
    rows[1].freq_hz = 539142000ull;
    rows[1].locked = XIT_SCAN_LOCK_LOCKED;
    rows[1].have_agc = 1u;
    rows[1].agc = 0x7Cu;
    rows[1].have_acquire_ms = 1u;
    rows[1].acquire_ms = 812u;
    rows[2].channel = 25u;
    rows[2].freq_hz = 545142000ull;
    rows[2].locked = XIT_SCAN_LOCK_ERROR;
    rows[2].error_step = XIT_SCAN_STEP_STATUS_BLOCK;
    rows[2].error_status = XIT_ERR_STATUS;
    rows[2].error_device_status = 0x15u;
    rows[3].channel = 26u;
    rows[3].freq_hz = 551142000ull;
    rows[3].locked = XIT_SCAN_LOCK_ERROR;
    rows[3].error_step = XIT_SCAN_STEP_TUNE;
    rows[3].error_status = XIT_ERR_TIMEOUT;

    f = tmpfile();
    XIT_CHECK_INT(xit_scan_write_json(f, rows, 4u), XIT_OK);
    read_tmpfile(f, buf, sizeof(buf));
    XIT_CHECK_STR(buf, want);
    if (f != NULL) {
        (void)fclose(f);
    }

    f = tmpfile();
    XIT_CHECK_INT(xit_scan_write_json(f, NULL, 0u), XIT_OK);
    read_tmpfile(f, buf, sizeof(buf));
    XIT_CHECK_STR(buf, "[\n]\n");
    if (f != NULL) {
        (void)fclose(f);
    }

    XIT_CHECK_INT(xit_scan_write_json(NULL, rows, 4u), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_scan_write_json(NULL, NULL, 1u), XIT_ERR_ARG);
}

/* [FIX7] A real ch24 service name (テレビ朝日) must reach the scan JSON as
 * UTF-8. Before FIX7 the core stored the raw ARIB bytes and this document was
 * not valid UTF-8. */
static void json_service_name_is_utf8(void)
{
    static const char want[] =
        "  \"terrestrial\":{\n"
        "    \"target\":\"terrestrial\",\n"
        "    \"results\":[\n"
        "      {\"plan\":\"terrestrial\",\"band\":\"isdb-t\","
        "\"label\":\"ch24\",\"channel\":24,\"freq_hz\":539142000,"
        "\"lock\":\"locked\",\"agc\":124,\"acquire_ms\":812,"
        "\"services\":[{\"service_id\":1065,"
        "\"service_name\":\"テレビ朝日\","
        "\"provider_name\":null,\"now_title\":null}]}\n"
        "    ]\n"
        "  }";
    struct xit_scan_row row;
    char buf[2048];
    FILE *f;

    (void)memset(&row, 0, sizeof(row));
    row.result.target = XIT_SCAN_TARGET_TERRESTRIAL;
    row.result.channel = 24u;
    row.result.freq_hz = 539142000ull;
    row.result.locked = XIT_SCAN_LOCK_LOCKED;
    row.result.have_agc = 1u;
    row.result.agc = 0x7Cu;
    row.result.have_acquire_ms = 1u;
    row.result.acquire_ms = 812u;
    (void)snprintf(row.label, sizeof(row.label), "ch24");
    row.service_count = 1u;
    row.services[0].service_id = 0x0429u;
    (void)memcpy(row.services[0].service_name,
                 "\xE3\x83\x86\xE3\x83\xAC\xE3\x83\x93"
                 "\xE6\x9C\x9D\xE6\x97\xA5",
                 sizeof("\xE3\x83\x86\xE3\x83\xAC\xE3\x83\x93"
                        "\xE6\x9C\x9D\xE6\x97\xA5"));

    f = tmpfile();
    XIT_CHECK_INT(xit_scan_write_target_json(
                      f, XIT_SCAN_TARGET_TERRESTRIAL, &row, 1u),
                  XIT_OK);
    read_tmpfile(f, buf, sizeof(buf));
    XIT_CHECK_STR(buf, want);
    if (f != NULL) {
        (void)fclose(f);
    }
}

static void human_table(void)
{
    struct xit_scan_result rows[4];
    char buf[4096];
    FILE *f;

    (void)memset(rows, 0, sizeof(rows));
    rows[0].channel = 13u;
    rows[0].freq_hz = 473142000ull;
    rows[0].locked = XIT_SCAN_LOCK_NO_SIGNAL;
    rows[0].agc = 0x0Eu; /* ignored: have_agc is 0 */
    rows[1].channel = 24u;
    rows[1].freq_hz = 539142000ull;
    rows[1].locked = XIT_SCAN_LOCK_LOCKED;
    rows[1].have_agc = 1u;
    rows[1].agc = 0x7Cu;
    rows[1].have_acquire_ms = 1u;
    rows[1].acquire_ms = 812u;
    rows[2].channel = 25u;
    rows[2].freq_hz = 545142000ull;
    rows[2].locked = XIT_SCAN_LOCK_ERROR;
    rows[2].error_step = XIT_SCAN_STEP_STATUS_BLOCK;
    rows[2].error_status = XIT_ERR_STATUS;
    rows[2].error_device_status = 0x15u;
    rows[3].channel = 26u;
    rows[3].freq_hz = 551142000ull;
    rows[3].locked = XIT_SCAN_LOCK_ERROR;
    rows[3].error_step = XIT_SCAN_STEP_TUNE;
    rows[3].error_status = XIT_ERR_TIMEOUT;

    f = tmpfile();
    XIT_CHECK(f != NULL);
    if (f != NULL) {
        xit_scan_print_table(f, rows, 4u);
        xit_scan_print_summary(f, rows, 4u);
        read_tmpfile(f, buf, sizeof(buf));
        XIT_CHECK(strstr(buf, "channel  freq_hz") != NULL);
        XIT_CHECK(strstr(buf, "13       473142000    no_signal   -     -") !=
                  NULL);
        XIT_CHECK(strstr(buf, "24       539142000    locked      0x7c  812") !=
                  NULL);
        XIT_CHECK(strstr(buf, "25       545142000    error       -     -") !=
                  NULL);
        XIT_CHECK(strstr(buf, "status_block: device reported non-zero status") !=
                  NULL);
        XIT_CHECK(strstr(buf, "tune: transport timeout") != NULL);
        XIT_CHECK(strstr(buf, "scan summary      4 channel(s): 1 locked, 1 "
                              "no_signal, 2 error") != NULL);
        (void)fclose(f);
    }
    XIT_CHECK_STR(xit_scan_lock_name(1), "locked");
    XIT_CHECK_STR(xit_scan_lock_name(0), "no_signal");
    XIT_CHECK_STR(xit_scan_lock_name(2), "error");
}

/* --- the scan composition against the fake backend ------------------------- */

/* Runs the whole 40-channel scan on a fresh fake device. `marker` is the byte
 * every automatic read returns (0x03 = locked, 0x10 = no signal). The scan
 * always requests the captured pre-tune pacing, so every tune must add the
 * generated 67 ms and the status block must be sent exactly once per locked
 * channel and never on a no-signal channel. */
static void scan_fake_arm(uint8_t marker, uint8_t want_locked, uint8_t want_agc)
{
    struct xit_fake fake;
    struct xit_device dev;
    struct xit_scan_config cfg;
    struct xit_scan_result rows[XIT_SCAN_TERR_CHANNEL_COUNT];
    size_t count = 0u;
    unsigned failed = 0u;
    size_t i;

    xit_fake_init(&fake);
    xit_fake_set_payload(&fake, &marker, 1u);
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);

    /* A too-small result array must be refused before the first frame. */
    {
        uint32_t before = dev.commands;

        XIT_CHECK_INT(xit_scan_run(&dev, NULL, rows,
                                   XIT_SCAN_TERR_CHANNEL_COUNT - 1u, &count,
                                   &failed),
                      XIT_ERR_SPACE);
        XIT_CHECK_INT(dev.commands, before);
    }

    (void)memset(&cfg, 0, sizeof(cfg));
    cfg.window_ms = 20u;
    cfg.interval_ms = 1u;
    cfg.settle_ms = 0u;
    cfg.skip_preamble = 1u;
    cfg.pretune_delays = 1u;
    cfg.progress = NULL;

    XIT_CHECK_INT(xit_scan_run(&dev, &cfg, rows, XIT_SCAN_TERR_CHANNEL_COUNT,
                               &count, &failed),
                  XIT_OK);
    XIT_CHECK_INT(count, XIT_SCAN_TERR_CHANNEL_COUNT);
    XIT_CHECK_INT(failed, 0u);
    for (i = 0u; i < count; i++) {
        XIT_CHECK_INT(rows[i].channel, 13u + (unsigned)i);
        XIT_CHECK_INT(rows[i].freq_hz,
                      473142000ull + (uint64_t)i * 6000000ull);
        XIT_CHECK_INT(rows[i].locked, want_locked);
        XIT_CHECK_INT(rows[i].error_step, XIT_SCAN_STEP_NONE);
        XIT_CHECK_INT(rows[i].error_status, XIT_OK);
        XIT_CHECK_INT(rows[i].have_agc, want_locked);
        XIT_CHECK_INT(rows[i].agc, want_agc);
        XIT_CHECK_INT(rows[i].have_acquire_ms, want_locked);
        if (want_locked == 0u) {
            XIT_CHECK_INT(rows[i].acquire_ms, 0u);
        }
    }
    /* One session: the scan never re-opens the device. */
    XIT_CHECK_INT(fake.open_calls, 1u);
    XIT_CHECK_INT(fake.close_calls, 0u);
    /* [FIX3B] The status block runs only after a lock; one block writes page
     * 5b twice (AGC and field 3). */
    XIT_CHECK_INT(xit_fake_status_page_writes(&fake),
                  (want_locked != 0u)
                      ? 2u * (uint32_t)XIT_SCAN_TERR_CHANNEL_COUNT
                      : 0u);
    /* [FIX3B] Every tune replayed the captured pacing (67 ms per tune). */
    XIT_CHECK(xit_fake_delay_total(&fake) >=
              67u * (uint32_t)XIT_SCAN_TERR_CHANNEL_COUNT);
    xit_device_fini(&dev);
    XIT_CHECK_INT(fake.close_calls, 1u);
}

static void scan_fake_locked(void)
{
    scan_fake_arm(0x03u, XIT_SCAN_LOCK_LOCKED, 0x03u);
}

static void scan_fake_no_signal(void)
{
    scan_fake_arm(0x10u, XIT_SCAN_LOCK_NO_SIGNAL, 0x00u);
}

/* Pins the pacing itself: with the settle at zero and a one-poll acquisition
 * window, the only delays are the generated pre-tune waits, exactly 67 ms per
 * channel on the terrestrial table. */
static void scan_fake_pretune_pacing(void)
{
    struct xit_fake fake;
    struct xit_device dev;
    struct xit_scan_config cfg;
    struct xit_scan_result rows[XIT_SCAN_TERR_CHANNEL_COUNT];
    size_t count = 0u;
    unsigned failed = 0u;
    uint8_t marker = 0x03u;

    xit_fake_init(&fake);
    xit_fake_set_payload(&fake, &marker, 1u);
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);
    (void)memset(&cfg, 0, sizeof(cfg));
    cfg.window_ms = 1u;
    cfg.interval_ms = 1u;
    cfg.settle_ms = 0u;
    cfg.skip_preamble = 1u;
    cfg.pretune_delays = 1u;
    XIT_CHECK_INT(xit_scan_run(&dev, &cfg, rows, XIT_SCAN_TERR_CHANNEL_COUNT,
                               &count, &failed),
                  XIT_OK);
    XIT_CHECK_INT(count, XIT_SCAN_TERR_CHANNEL_COUNT);
    XIT_CHECK_INT(xit_fake_delay_total(&fake),
                  67u * (uint32_t)XIT_SCAN_TERR_CHANNEL_COUNT);
    xit_device_fini(&dev);
}

/* [FIX3B] The bench's exact abort: the first post-session 0x2b, the pre-tune
 * block's step 4 write (0x03cc <- 00 00), is refused with 0x15. The scan must
 * record channel 13 as ERROR/tune and continue; channel 14 must succeed. */
static void scan_fake_tune_error_continues(void)
{
    struct xit_fake fake;
    struct xit_device dev;
    struct xit_scan_config cfg;
    struct xit_scan_result rows[XIT_SCAN_TERR_CHANNEL_COUNT];
    size_t count = 0u;
    unsigned failed = 0u;
    uint8_t marker = 0x03u;
    size_t i;

    xit_fake_init(&fake);
    xit_fake_set_payload(&fake, &marker, 1u);
    xit_fake_fail_reg_write(&fake, 0x03CCu, 0x00u, 0x15u);
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);
    (void)memset(&cfg, 0, sizeof(cfg));
    cfg.window_ms = 20u;
    cfg.interval_ms = 1u;
    cfg.skip_preamble = 1u;
    cfg.pretune_delays = 1u;

    XIT_CHECK_INT(xit_scan_run(&dev, &cfg, rows, XIT_SCAN_TERR_CHANNEL_COUNT,
                               &count, &failed),
                  XIT_OK);
    XIT_CHECK_INT(count, XIT_SCAN_TERR_CHANNEL_COUNT);
    XIT_CHECK_INT(failed, 13u);
    XIT_CHECK_INT(rows[0].channel, 13u);
    XIT_CHECK_INT(rows[0].locked, XIT_SCAN_LOCK_ERROR);
    XIT_CHECK_INT(rows[0].error_step, XIT_SCAN_STEP_TUNE);
    XIT_CHECK_INT(rows[0].error_status, XIT_ERR_STATUS);
    XIT_CHECK_INT(rows[0].error_device_status, 0x15u);
    XIT_CHECK_INT(rows[0].have_agc, 0u);
    XIT_CHECK_INT(rows[0].have_acquire_ms, 0u);
    for (i = 1u; i < count; i++) {
        XIT_CHECK_INT(rows[i].locked, XIT_SCAN_LOCK_LOCKED);
        XIT_CHECK_INT(rows[i].have_agc, 1u);
        XIT_CHECK_INT(rows[i].agc, 0x03u);
        XIT_CHECK_INT(rows[i].error_step, XIT_SCAN_STEP_NONE);
    }
    /* The failed tune never reached its status block; the other 39 did, two
     * page-5b writes each. */
    XIT_CHECK_INT(xit_fake_status_page_writes(&fake), 2u * 39u);
    xit_device_fini(&dev);
}

/* [FIX3B] A locked channel whose status block is refused (the page select
 * returns 0x15) is recorded as ERROR/status_block and the scan continues. */
static void scan_fake_status_block_error_continues(void)
{
    struct xit_fake fake;
    struct xit_device dev;
    struct xit_scan_config cfg;
    struct xit_scan_result rows[XIT_SCAN_TERR_CHANNEL_COUNT];
    size_t count = 0u;
    unsigned failed = 0u;
    uint8_t marker = 0x03u;
    size_t i;

    xit_fake_init(&fake);
    xit_fake_set_payload(&fake, &marker, 1u);
    xit_fake_fail_reg_write(&fake, 0x03C0u, 0x5Bu, 0x15u);
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);
    (void)memset(&cfg, 0, sizeof(cfg));
    cfg.window_ms = 20u;
    cfg.interval_ms = 1u;
    cfg.skip_preamble = 1u;
    cfg.pretune_delays = 1u;

    XIT_CHECK_INT(xit_scan_run(&dev, &cfg, rows, XIT_SCAN_TERR_CHANNEL_COUNT,
                               &count, &failed),
                  XIT_OK);
    XIT_CHECK_INT(count, XIT_SCAN_TERR_CHANNEL_COUNT);
    XIT_CHECK_INT(failed, 13u);
    XIT_CHECK_INT(rows[0].channel, 13u);
    XIT_CHECK_INT(rows[0].locked, XIT_SCAN_LOCK_ERROR);
    XIT_CHECK_INT(rows[0].error_step, XIT_SCAN_STEP_STATUS_BLOCK);
    XIT_CHECK_INT(rows[0].error_status, XIT_ERR_STATUS);
    XIT_CHECK_INT(rows[0].error_device_status, 0x15u);
    XIT_CHECK_INT(rows[0].have_agc, 0u);
    for (i = 1u; i < count; i++) {
        XIT_CHECK_INT(rows[i].locked, XIT_SCAN_LOCK_LOCKED);
        XIT_CHECK_INT(rows[i].have_agc, 1u);
        XIT_CHECK_INT(rows[i].agc, 0x03u);
        XIT_CHECK_INT(rows[i].error_step, XIT_SCAN_STEP_NONE);
    }
    /* The refused page select was still put on the wire; the 39 later blocks
     * each sent two page-5b writes. */
    XIT_CHECK_INT(xit_fake_status_page_writes(&fake), 1u + 2u * 39u);
    xit_device_fini(&dev);
}

/* [FIX3B] The bench's exact wire frame, reproduced end to end on the fake: a
 * real init replay (408 commands) and session open (167 commands) leave the
 * running sequence at 0x3f; the scan's first tune then sends pre-tune steps
 * 0..3, and step 4 (the first 0x2b, 0x03cc <- 00 00) is the fifth command,
 * sequence 0x43. A 0x15 refusal there is exactly `04 43 15 bc ea` - the frame
 * in scan-run2.log/scan-run4.log. This pins both the diagnosis (the abort is a
 * TUNE step, not the status block) and the sequence arithmetic. */
static void scan_fake_bench_frame_is_pretune_step4(void)
{
    static const uint8_t want_frame[5] = {0x04u, 0x43u, 0x15u, 0xBCu, 0xEAu};
    struct xit_fake fake;
    struct xit_device dev;
    struct xit_replay_policy policy;
    struct xit_scan_config cfg;
    struct xit_scan_result rows[XIT_SCAN_TERR_CHANNEL_COUNT];
    size_t count = 0u;
    unsigned failed = 0u;
    uint8_t marker = 0x10u;
    const uint8_t *frame;
    size_t len = 0u;

    xit_fake_init(&fake);
    xit_fake_set_payload(&fake, &marker, 1u);
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);
    (void)memset(&policy, 0, sizeof(policy));
    policy.exact_seq = 1u;
    policy.stop_on_error = 1u;
    policy.use_delays = 0u;
    XIT_CHECK_INT(xit_replay_init(&dev, &policy), XIT_OK);
    XIT_CHECK_INT(xit_replay_startup(&dev, &policy), XIT_OK);
    /* 408 + 167 = 575 attempts, 575 mod 256 = 63 = 0x3f. */
    XIT_CHECK_INT(dev.next_seq, 0x3Fu);

    /* Arm after the replays: only the scan's first tune may consume it. */
    xit_fake_fail_reg_write(&fake, 0x03CCu, 0x00u, 0x15u);

    (void)memset(&cfg, 0, sizeof(cfg));
    cfg.window_ms = 1u;
    cfg.interval_ms = 1u;
    cfg.skip_preamble = 1u;
    cfg.pretune_delays = 1u;
    XIT_CHECK_INT(xit_scan_run(&dev, &cfg, rows, XIT_SCAN_TERR_CHANNEL_COUNT,
                               &count, &failed),
                  XIT_OK);
    XIT_CHECK_INT(count, XIT_SCAN_TERR_CHANNEL_COUNT);
    XIT_CHECK_INT(failed, 13u);
    XIT_CHECK_INT(rows[0].locked, XIT_SCAN_LOCK_ERROR);
    XIT_CHECK_INT(rows[0].error_step, XIT_SCAN_STEP_TUNE);
    XIT_CHECK_INT(rows[0].error_device_status, 0x15u);

    /* The fake recorded the exact refusal it answered with. */
    XIT_CHECK_INT(fake.fail_frame_len, sizeof(want_frame));
    XIT_CHECK_MEM(fake.fail_frame, want_frame, sizeof(want_frame));

    /* The triggering OUT frame is index 575 + 4 (steps 0..3 precede it), with
     * sequence 0x43 and the pre-tune step-4 payload. */
    frame = xit_fake_out_frame(&fake, 575u + 4u, &len);
    XIT_CHECK(frame != NULL);
    if (frame != NULL) {
        XIT_CHECK_INT(len, 11u); /* 4 header + 5 args + 2 checksum */
        XIT_CHECK_INT(frame[2], 0x2Bu);
        XIT_CHECK_INT(frame[3], 0x43u);
        XIT_CHECK_INT(frame[5], 0x03u);
        XIT_CHECK_INT(frame[6], 0xCCu);
        XIT_CHECK_INT(frame[7], 0x00u);
    }
    xit_device_fini(&dev);
}

static void scan_run_rejects_null(void)
{
    struct xit_scan_result rows[1];
    size_t count = 0u;

    XIT_CHECK_INT(xit_scan_run(NULL, NULL, rows, 1u, &count, NULL),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(xit_scan_run(NULL, NULL, NULL, 1u, &count, NULL),
                  XIT_ERR_ARG);
    XIT_CHECK_INT(xit_scan_run(NULL, NULL, rows, 1u, NULL, NULL),
                  XIT_ERR_ARG);
}

/* --- [FIX5] the BS/CS110 plans --------------------------------------------- */

static void satellite_plan_table(void)
{
    struct xit_scan_plan_entry entry;
    unsigned index;

    XIT_CHECK_INT(xit_scan_target_count(XIT_SCAN_TARGET_TERRESTRIAL), 40u);
    XIT_CHECK_INT(xit_scan_target_count(XIT_SCAN_TARGET_BS), 12u);
    XIT_CHECK_INT(xit_scan_target_count(XIT_SCAN_TARGET_CS), 12u);
    XIT_CHECK_INT(xit_scan_target_count(99u), 0u);

    for (index = 0u; index < XIT_SCAN_BS_COUNT; index++) {
        uint64_t want = 11727480000ull + (uint64_t)index * 38360000ull;

        XIT_CHECK_INT(xit_scan_target_entry(XIT_SCAN_TARGET_BS, index, &entry),
                      XIT_OK);
        XIT_CHECK_INT(entry.target, XIT_SCAN_TARGET_BS);
        XIT_CHECK_INT(entry.channel, 1u + 2u * index);
        XIT_CHECK_INT(entry.freq_hz, want);
        XIT_CHECK_INT(entry.wire_field,
                      (uint32_t)((want / 1000ull - 10678000ull) / 4ull));
        XIT_CHECK(entry.label != NULL);
        XIT_CHECK_INT(entry.freq_hz % 1000ull, 0u);
    }
    for (index = 0u; index < XIT_SCAN_CS_COUNT; index++) {
        uint64_t want = 12291000000ull + (uint64_t)index * 40000000ull;

        XIT_CHECK_INT(xit_scan_target_entry(XIT_SCAN_TARGET_CS, index, &entry),
                      XIT_OK);
        XIT_CHECK_INT(entry.target, XIT_SCAN_TARGET_CS);
        XIT_CHECK_INT(entry.channel, 2u + 2u * index);
        XIT_CHECK_INT(entry.freq_hz, want);
        XIT_CHECK_INT(entry.wire_field,
                      (uint32_t)((want / 1000ull - 10678000ull) / 4ull));
    }

    /* The brief's cross-check: BS-01 must be the first BS entry, at exactly the
     * repo's 11.72748 GHz example, with field 262370. */
    XIT_CHECK_INT(xit_scan_target_entry(XIT_SCAN_TARGET_BS, 0u, &entry), XIT_OK);
    XIT_CHECK_INT(entry.freq_hz, 11727480000ull);
    XIT_CHECK_INT(entry.wire_field, 262370u);
    XIT_CHECK_STR(entry.label, "BS-01");
    /* BS-15 is the other capture-proven BS transponder (field 329500). */
    XIT_CHECK_INT(xit_scan_target_entry(XIT_SCAN_TARGET_BS, 7u, &entry), XIT_OK);
    XIT_CHECK_INT(entry.freq_hz, 11996000000ull);
    XIT_CHECK_INT(entry.wire_field, 329500u);
    XIT_CHECK_STR(entry.label, "BS-15");
    /* The two capture-proven CS110 frequencies and the CS-257 transponder. */
    XIT_CHECK_INT(xit_scan_target_entry(XIT_SCAN_TARGET_CS, 0u, &entry), XIT_OK);
    XIT_CHECK_INT(entry.freq_hz, 12291000000ull);
    XIT_CHECK_INT(entry.wire_field, 403250u);
    XIT_CHECK_INT(xit_scan_target_entry(XIT_SCAN_TARGET_CS, 1u, &entry), XIT_OK);
    XIT_CHECK_INT(entry.freq_hz, 12331000000ull);
    XIT_CHECK_INT(entry.wire_field, 413250u);
    XIT_CHECK_INT(xit_scan_target_entry(XIT_SCAN_TARGET_CS, 11u, &entry),
                  XIT_OK);
    XIT_CHECK_INT(entry.freq_hz, 12731000000ull);
    XIT_CHECK_INT(entry.wire_field, 513250u);

    XIT_CHECK_INT(xit_scan_target_entry(XIT_SCAN_TARGET_BS, 12u, &entry),
                  XIT_ERR_RANGE);
    XIT_CHECK_INT(xit_scan_target_entry(99u, 0u, &entry), XIT_ERR_ARG);
    XIT_CHECK_INT(xit_scan_target_entry(XIT_SCAN_TARGET_BS, 0u, NULL),
                  XIT_ERR_ARG);
    XIT_CHECK_STR(xit_scan_target_name(XIT_SCAN_TARGET_TERRESTRIAL),
                  "terrestrial");
    XIT_CHECK_STR(xit_scan_target_name(XIT_SCAN_TARGET_BS), "bs");
    XIT_CHECK_STR(xit_scan_target_name(XIT_SCAN_TARGET_CS), "cs");
}

/* The satellite walk on the fake: one band select, 12 entries, the vendor's
 * 3-byte acquisition page on every entry, no terrestrial measurement block,
 * and the captured pre-tune pacing on every tune.
 * [FIX8] The fake serves the one-byte page to the tune's reads and the 3-byte
 * page to the acquisition's n=3 read (the wide payload), so the scripted
 * marker is widened here exactly as the product fixtures do. */
static void satellite_scan_fake(uint8_t marker, uint8_t want_locked)
{
    struct xit_fake fake;
    struct xit_device dev;
    struct xit_scan_config cfg;
    struct xit_scan_row rows[XIT_SCAN_BS_COUNT];
    uint8_t page[3];
    size_t count = 0u;
    unsigned failed = 0u;
    unsigned index;

    xit_fake_init(&fake);
    xit_fake_set_payload(&fake, &marker, 1u);
    page[0] = (marker == 0x03u) ? 0x35u : 0x31u;
    page[1] = 0x00u;
    page[2] = (marker == 0x03u) ? 0x7Cu : 0x03u;
    xit_fake_set_wide_payload(&fake, page, sizeof(page));
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);
    (void)memset(&cfg, 0, sizeof(cfg));
    cfg.settle_ms = 0u;
    cfg.skip_preamble = 1u;
    cfg.pretune_delays = 1u;
    XIT_CHECK_INT(xit_scan_target_begin(&dev, XIT_SCAN_TARGET_BS), XIT_OK);
    XIT_CHECK_INT(xit_scan_run_target(&dev, XIT_SCAN_TARGET_BS, &cfg, NULL,
                                      NULL, rows, XIT_SCAN_BS_COUNT, &count,
                                      &failed),
                  XIT_OK);
    XIT_CHECK_INT(count, XIT_SCAN_BS_COUNT);
    XIT_CHECK_INT(failed, 0u);
    for (index = 0u; index < count; index++) {
        XIT_CHECK_INT(rows[index].result.target, XIT_SCAN_TARGET_BS);
        XIT_CHECK_INT(rows[index].result.channel, 1u + 2u * index);
        XIT_CHECK_INT(rows[index].result.freq_hz,
                      11727480000ull + (uint64_t)index * 38360000ull);
        XIT_CHECK_INT(rows[index].result.locked, want_locked);
        XIT_CHECK_INT(rows[index].result.have_agc,
                      (want_locked != 0u) ? 1u : 0u);
        /* [FIX8] Every satellite row carries the raw 3-byte page; a locked row's
         * AGC is its byte 2 (the vendor's live level), not a measurement block. */
        XIT_CHECK_INT(rows[index].result.have_lock_page, 1u);
        XIT_CHECK_MEM(rows[index].result.lock_page, page, sizeof(page));
        if (want_locked != 0u) {
            XIT_CHECK_INT(rows[index].result.agc, page[2]);
        }
        if (index == 0u) {
            XIT_CHECK_STR(rows[index].label, "BS-01");
        } else if (index == 11u) {
            XIT_CHECK_STR(rows[index].label, "BS-23");
        }
        XIT_CHECK_INT(rows[index].service_count, 0u);
    }
    XIT_CHECK_INT(fake.open_calls, 1u);
    /* [FIX8] The satellite path never sends the terrestrial 0x03c0 measurement
     * block: its AGC is already in the acquisition page. */
    XIT_CHECK_INT(xit_fake_status_page_writes(&fake), 0u);
    /* The satellite pre-tune pacing profile is generated and non-empty. */
    XIT_CHECK(xit_fake_delay_total(&fake) > 0u);
    xit_device_fini(&dev);
}

static void satellite_scan_fake_locked(void)
{
    satellite_scan_fake(0x03u, XIT_SCAN_LOCK_LOCKED);
}

static void satellite_scan_fake_empty(void)
{
    satellite_scan_fake(0x10u, XIT_SCAN_LOCK_NO_SIGNAL);
}

/* [FIX5] The CCP-25 record-proven TSID table is the fallback when the capture
 * parsed no PAT/SDT: BS-01 and BS-15 are table entries, BS-17 is not. */
static int scan_empty_capture(void *ctx, unsigned target,
                              const struct xit_scan_plan_entry *entry,
                              struct xit_psi_result *out, uint32_t *elapsed_ms)
{
    (void)ctx;
    (void)target;
    (void)entry;
    (void)memset(out, 0, sizeof(*out));
    if (elapsed_ms != NULL) {
        *elapsed_ms = 0u;
    }
    return XIT_OK;
}

static void satellite_tsid_table_fallback(void)
{
    struct xit_fake fake;
    struct xit_device dev;
    struct xit_scan_config cfg;
    struct xit_scan_row rows[XIT_SCAN_BS_COUNT];
    size_t count = 0u;
    unsigned failed = 0u;
    uint8_t marker = 0x03u;
    static const uint8_t page[3] = {0x35u, 0x00u, 0x7Cu};

    xit_fake_init(&fake);
    xit_fake_set_payload(&fake, &marker, 1u);
    /* [FIX8] The satellite acquisition reads the vendor's 3-byte page. */
    xit_fake_set_wide_payload(&fake, page, sizeof(page));
    XIT_CHECK_INT(xit_device_init(&dev, xit_fake_transport(&fake), NULL),
                  XIT_OK);
    (void)memset(&cfg, 0, sizeof(cfg));
    cfg.skip_preamble = 1u;
    cfg.pretune_delays = 1u;
    XIT_CHECK_INT(xit_scan_target_begin(&dev, XIT_SCAN_TARGET_BS), XIT_OK);
    XIT_CHECK_INT(xit_scan_run_target(&dev, XIT_SCAN_TARGET_BS, &cfg,
                                      scan_empty_capture, NULL, rows,
                                      XIT_SCAN_BS_COUNT, &count, &failed),
                  XIT_OK);
    XIT_CHECK_INT(count, XIT_SCAN_BS_COUNT);
    XIT_CHECK_INT(rows[0].have_tsid, 1u);   /* BS-01 */
    XIT_CHECK_INT(rows[0].tsid, 0x4011u);
    XIT_CHECK_INT(rows[7].have_tsid, 1u);   /* BS-15 */
    XIT_CHECK_INT(rows[7].tsid, 0x40F1u);
    XIT_CHECK_INT(rows[8].have_tsid, 0u);   /* BS-17: not in the table */
    xit_device_fini(&dev);
}

/* The service-capture loop against the fake's PSI multiplex, through the real
 * stream path (0x17 -> 0x47 repair included). */
struct scan_capture_probe {
    struct xit_fake_stream *stream;
    uint32_t size;
};

static int scan_ring_sink(void *ctx, uint8_t *data, size_t len, uint32_t flags)
{
    (void)flags;
    (void)xit_ring_write((struct xit_stream_ring *)ctx, data, len);
    return XIT_SINK_OK;
}

static int scan_capture_pump(void *ctx, uint32_t slice_ms)
{
    struct scan_capture_probe *probe = (struct scan_capture_probe *)ctx;

    (void)slice_ms;
    return xit_fake_stream_pump(probe->stream, 1u, probe->size,
                                XIT_TS_SYNC_WIRE);
}

static void scan_capture_services(void)
{
    struct xit_fake_stream stream;
    struct xit_stream s;
    struct xit_stream_config cfg;
    struct xit_stream_ring ring;
    struct scan_capture_probe probe;
    struct xit_psi_result psi;
    uint8_t buffer[188u * 8u];
    uint8_t ring_mem[188u * 8u];
    uint32_t elapsed = 0u;

    xit_fake_stream_init(&stream, buffer, sizeof(buffer));
    xit_fake_stream_set_psi(&stream, 0x1234u, 2u);
    probe.stream = &stream;
    probe.size = sizeof(buffer);
    xit_ring_init(&ring, ring_mem, sizeof(ring_mem));
    (void)memset(&s, 0, sizeof(s));
    (void)memset(&cfg, 0, sizeof(cfg));
    cfg.urb_count = 1u;
    cfg.urb_size = sizeof(buffer);
    cfg.stop_timeout_ms = 100u;
    XIT_CHECK_INT(xit_stream_start(&s, NULL, xit_fake_stream_transport(&stream),
                                   &cfg, scan_ring_sink, &ring),
                  XIT_OK);
    XIT_CHECK_INT(xit_scan_capture_ring(&ring, scan_capture_pump, &probe, 3000u,
                                        &psi, &elapsed),
                  XIT_OK);
    XIT_CHECK_INT(xit_stream_stop(&s, 100u), XIT_OK);
    XIT_CHECK_INT(psi.have_pat, 1u);
    XIT_CHECK_INT(psi.have_pmt, 1u);
    XIT_CHECK_INT(psi.have_sdt, 1u);
    XIT_CHECK_INT(psi.tsid, 0x1234u);
    XIT_CHECK_INT(psi.service_count, 2u);
    XIT_CHECK_STR(psi.services[0].service_name, "XIT Fake 1");
    XIT_CHECK_STR(psi.services[1].now_title, "Fake Programme 2");
    /* [AUDIOPID] The runner's capture ring (the core scan path, no FFI) keeps
     * the PMT ES PIDs the server later maps: video+audio on the programme
     * with both, video only on the no-audio control. */
    XIT_CHECK_INT(psi.services[0].video_pid, 0x0101u);
    XIT_CHECK_INT(psi.services[0].audio_pid, 0x0102u);
    XIT_CHECK_INT(psi.services[1].video_pid, 0x0103u);
    XIT_CHECK_INT(psi.services[1].audio_pid, 0u);
    XIT_CHECK_INT(xit_scan_capture_ring(NULL, NULL, NULL, 0u, &psi, NULL),
                  XIT_ERR_ARG);
}

TEST_MAIN_BEGIN()
    RUN(channel_table_anchors);
    RUN(channel_table_formula);
    RUN(channel_table_range);
    RUN(scan_state_names);
    RUN(json_rows);
    RUN(json_service_name_is_utf8);
    RUN(human_table);
    RUN(scan_fake_locked);
    RUN(scan_fake_no_signal);
    RUN(scan_fake_pretune_pacing);
    RUN(scan_fake_tune_error_continues);
    RUN(scan_fake_status_block_error_continues);
    RUN(scan_fake_bench_frame_is_pretune_step4);
    RUN(scan_run_rejects_null);
    RUN(satellite_plan_table);
    RUN(satellite_scan_fake_locked);
    RUN(satellite_scan_fake_empty);
    RUN(satellite_tsid_table_fallback);
    RUN(scan_capture_services);
TEST_MAIN_END()
