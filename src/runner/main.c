/* main.c - xit_runner: the Step 1 command line, and the offline proof harness.
 *
 * Two modes:
 *   --dry-run  (default) scripted fake transport + synthetic TS. No hardware, no
 *              libusb, no privilege. Runs the same core calls as the real path:
 *              init replay -> [session open] -> tune -> lock poll -> stream +
 *              repair. The tune path performs the band-select preamble itself
 *              (xit_tune_*_params), except after a successful --session-open
 *              replay, which already contains it (BRIEF-CCP4/CCP-5).
 *   --real     opens VID:PID 06b8:106b through libusb (only when the backend was
 *              built) and drives exactly the same sequence. Nothing here sends an
 *              unknown command: every byte comes from the generated tables.
 *
 * Default is --dry-run on purpose: this machine has no tuner and the project rule
 * is that no command is sent to hardware without a human deciding to (BRIEF,
 * REVIEW-ARCH 5.7).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xit/xit_card.h"
#include "xit/xit_commands.h" /* [FIX1] the XDATA triple's frame constructors */
#include "xit/xit_config.h"
#include "xit/xit_device.h"
#include "xit/xit_frame.h"
#include "xit/xit_log.h"
#include "xit/xit_protocol.h"
#include "xit/xit_replay.h"
#include "xit/xit_stream.h"
#include "xit/xit_tune.h"
#include "xit/xit_tune_retune.h" /* [FIX1] the warm retune the new flag calls */
#include "xit/xit_tuneconv.h" /* BRIEF-CCP7: the tune-span conversation */
#include "xit/xit_pretune_delay.h" /* BRIEF-CCP8: pre-tune pacing policy */
#include "xit_fake.h"
#include "xit_generated.h" /* struct xit_startup_step for print_startup_delay_profile */
#include "log_stderr.h"
#include "posix_time.h"
#include "probe_reads.h" /* PROBE-READS: post-init reads + 0xF424 watch */
#include "probe_stream.h" /* PROBE4: raw TS observation after the watch */
#include "scan.h" /* FIX3: terrestrial channel scan (channels 13..52) */
#include "stream_ring.h"

#if defined(XIT_HAVE_LIBUSB)
#include "xit_libusb.h"
#endif

#define RUNNER_TS_BUFFER 16384u
#define RUNNER_RING 262144u
#define RUNNER_CHUNK 4096u
/* [FIX5] --scan-satellite all: a private scope value outside the core's
 * XIT_SCAN_TARGET_* (it selects both satellite plans, not a fourth plan). */
#define RUNNER_SCAN_SAT_ALL 0xFFu
/* [FIX5] The scan's service-capture cap, stopping early once PAT + PMT + SDT
 * are collected and at least one service is named ([FIX10]). [FIX7] The cap
 * is 5 s, not FIX5's ~3 s: the ch24 sample's SDT repeats every 39,838 packets,
 * which is 3.56 s at the ISDB-T mode-3 mux rate
 * (16.851476 Mbit/s), so a 3 s window missed the SDT for one phase in six.
 * The early exit keeps the common case unchanged. This is the deliberate
 * window change FIX7 calls out. */
#define RUNNER_SCAN_CAPTURE_MS 5000u

/* [CCP-5] How many one-byte XDATA writes the CCP-2 preamble consists of:
 * d8c5=01, d8c4=01, d8c3=00, d8b0=01, d8b1=01, d8af=00, d8af=01. The tune path
 * emits them (xit_band_select) only when the session-open replay has not already
 * performed them at their captured position. */
#define RUNNER_PREAMBLE_WRITES 7u
#define RUNNER_DIAG_FRAME_MAX 32u

/* [FIX1] The settle delay's absolute ceiling, and the three XDATA addresses of
 * the pre-stream heartbeat triple the vendor capture shows immediately before
 * its stream start (frames 01 02 00 00 d8e9 01, 01 02 00 00 d8e8 00,
 * 00 02 00 00 d8e6). */
#define XIT_RUNNER_POSTAMBLE_DELAY_MAX 60000u

/* [FIX2B] The post-tune lock acquisition: the vendor's five-frame poll unit
 * (xit_lock_poll_once) every ~10 ms for up to 3 s, stopping only on 0x03. The
 * vendor capture's three post-tune episodes are 51-63 consecutive copies of
 * that unit at ~10.6 ms start-to-start, and the byte climbs 0x00 -> 0x02 ->
 * 0x03 in ~0.82 s. FIX2's 100 ms status-block poll is gone: that composition is
 * the 62-frame measurement block the vendor sends only after the first TS data,
 * about once a second. The core helper xit_lock_acquire() owns the loop so the
 * runner and the FFI/server use the same composition. */
#define XIT_RUNNER_LOCK_INTERVAL_MS 10u
#define XIT_RUNNER_LOCK_WINDOW_MS 3000u

struct options {
    int dry_run;
    int verbose;
    int do_init;
    int init_only;
    int firmware_only;
    int session_open;
    int log_startup_responses;
    int startup_full_delays;
    int e1b_apdu;
    int e3_apdu_t1;
    int e2x_d1_bs;
    int startup_live_conv;
    int tune_conv;
    int tune_conv_bs;
    int tune_live;
    int tune_live_bs;
    int pretune_delays;
    int dump_frames;
    /* [MINITUNE] The quiet-tune experiment (brief: quiet-tune, diagnostics off).
     * Opt-in only: both bits zero on every pre-existing command line. */
    int quiet_tune;
    int control_tune;
    uint32_t quiet_wait_s;
    /* [PROBE-READS] The post-init state read + 0xF424 watch. Opt-in only; zero
     * on every pre-existing command line. [PROBE2] watch_ms/watch_addr extend
     * the watch; their defaults reproduce v1 (300 ms, 0xF424). */
    int probe_reads;
    uint32_t watch_ms;
    uint32_t watch_addr;
    /* [PROBE3] The watch schedule. Defaults reproduce v2 exactly: a status
     * sample every 250 ms, no insert, no silence. */
    uint32_t status_interval_ms;
    int insert_status;
    uint32_t insert_status_ms;
    int silent_after;
    uint32_t silent_after_ms;
    /* [PROBE4] The TS observation after the watch, and the endpoint double-read.
     * Both are opt-in and inert without --probe-reads. --stream-after-watch
     * wins over --endpoint-double-read: the FINAL path is skipped entirely. */
    int stream_after_watch;
    uint32_t stream_secs;
    int endpoint_double_read;
    /* [FIX1] The three RETUNE-ANALYSIS candidates. All are opt-in except the
     * settle, which FIX2B makes the vendor default.
     *   postamble_delay_ms  settle between the 18-byte tune write and the
     *                       postamble, in the core's cold and warm bodies;
     *                       FIX2B default XIT_TUNE_POSTAMBLE_SETTLE_MS (55 ms,
     *                       the vendor's 51.1-52.1 ms). --postamble-delay-ms 0
     *                       restores the pre-FIX1 zero-gap timing;
     *   retune_after_lock   one warm retune after the first post-tune 0x03;
     *   stream_triple       d8e9=01, d8e8=00, read d8e6 before a stream start. */
    uint32_t postamble_delay_ms;
    int postamble_delay_explicit; /* [FIX2B] --postamble-delay-ms was given */
    /* [FIX2C] 0 = auto (terrestrial on, satellite off), 1 = explicit on,
     * -1 = explicit off. --retune-after-lock / --no-retune-after-lock. */
    int retune_after_lock;
    int stream_triple;
    /* [FIX2C] The real stream is duration-bounded (--stream-secs) unless the
     * operator pinned a buffer count with --stream-buffers; the FIX2B default
     * of 4 buffers is what stopped the bench run at 49,632 bytes. */
    int stream_buffers_explicit;
    int stream_size_explicit;
    /* [TAKEOVER] Same-session handover mode: assume the vendor application has
     * already initialised the stick, so open the device and go straight to the
     * pre-tune reads (if --probe-reads) and our tune. Opt-in only; zero on
     * every pre-existing command line, so their behaviour is unchanged. */
    int takeover;
    /* [FIX3] The terrestrial channel scan. Opt-in only: zero on every
     * pre-existing command line. --scan-out is inert without it, like every
     * other mode-specific value in this parser.
     * [FIX5] --scan-satellite adds the BS/CS110 plans (scope bs|cs|all) and
     * --scan-all runs terrestrial, BS and CS sequentially in one session. */
    int scan_terrestrial;
    int scan_satellite;
    unsigned scan_sat_scope; /* XIT_SCAN_TARGET_BS / _CS / a private "all" */
    int scan_all;
    const char *scan_out_path;
    enum xit_band band;
    uint64_t freq_hz;
    uint32_t lock_tries;
    uint8_t lock_marker;
    uint32_t stream_buffers;
    uint32_t stream_buffer_size;
    const char *out_path;
};

static void usage(FILE *out)
{
    (void)fprintf(out,
        "xit_runner %s - XIT-SQR100 Step 1\n"
        "\n"
        "usage: xit_runner [options]\n"
        "\n"
        "  --dry-run              offline: scripted transport + synthetic TS (default)\n"
        "  --real                 talk to the device (needs the libusb backend)\n"
        "  --band isdbt|isdbs     band to select (default isdbt)\n"
        "  --freq-hz N            frequency in Hz (default 473142000 / 11996000000)\n"
        "  --no-init              skip the 408-step init replay\n"
        "  --init-only            run only the init replay\n"
        "  --firmware-only        run only the 186 firmware block writes\n"
        "  --session-open         replay the 167-event captured session-open phase\n"
        "                         (experimental, BRIEF-CCP4: after init, before the\n"
        "                         tune; captured card data, knowingly stale. When it\n"
        "                         completes, the tune skips its band-select preamble\n"
        "                         because this phase already performed it - CCP-5)\n"
        "  --log-startup-responses\n"
        "                         print every session-open step's response payload\n"
        "                         to stderr, one line per completed step (BRIEF-CCP6\n"
        "                         probe, format: startup step N cmd 0xHH resp <hex>).\n"
        "                         Accepted and with no effect without --session-open\n"
        "  --startup-full-delays\n"
        "                         replay the session-open phase with the capture's\n"
        "                         TRUE (uncapped) delays instead of the 250 ms-capped\n"
        "                         table: same 167 commands, only pacing differs; the\n"
        "                         values are honoured as written (BRIEF-CCP6 E1).\n"
        "                         Accepted and with no effect without --session-open\n"
        "  --e1b-apdu             replay the session-open phase with the published\n"
        "                         Initial Setting Conditions APDU plaintext\n"
        "                         90 30 00 00 00 substituted for the 5 data bytes of\n"
        "                         the FIRST card write-in (cmd 0x34) step; every other\n"
        "                         step, byte and delay is the captured replay\n"
        "                         (BRIEF-CCP6 E1b). The length prefix 0x05 stays and\n"
        "                         so does the step's argument length; the generated\n"
        "                         tables are not modified.\n"
        "                         Accepted and with no effect without --session-open\n"
        "  --e3-apdu-t1           replay the session-open phase with a standards T=1\n"
        "                         I-block carrying the published Initial Setting\n"
        "                         Conditions APDU substituted for the 9 data bytes\n"
        "                         of the FIRST 9-byte card write-in (cmd 0x34) step\n"
        "                         (BRIEF-CCP6 E3a). The block is\n"
        "                         00 00 05 90 30 00 00 00 a5; the 0x09 length\n"
        "                         prefix stays, as does the step's argument length,\n"
        "                         and the generated tables are not modified. The\n"
        "                         5-byte slot used by --e1b-apdu is untouched: the\n"
        "                         two flags are independent and may be combined.\n"
        "                         Accepted and with no effect without --session-open\n",
        XIT_VERSION_STRING);
    (void)fprintf(out,
        "  --e2x-d1-bs            replay the session-open phase with the bs\n"
        "                         capture's D1 payload substituted for the SIXTEEN\n"
        "                         data bytes of the FIRST 0x4900 card-data delivery\n"
        "                         (BRIEF-CCP6 E2X). The framing/header\n"
        "                         12 02 00 00 49 00 b0 10 is unchanged, as are the\n"
        "                         step's argument length, the running sequence, the\n"
        "                         second delivery (D2) and every other step, byte\n"
        "                         and delay; the generated tables are not modified.\n"
        "                         Independent of --e1b-apdu/--e3-apdu-t1, which are\n"
        "                         untouched.\n"
        "  --startup-live-conv  perform the session-open card conversation LIVE\n"
        "                         (BRIEF-CCP14): steps 108..156 are driven by the\n"
        "                         0x4956 fill counter per PCAP-ANALYSIS-R5-CONV\n"
        "                         section 5 (ATR round, 5-byte control round, two\n"
        "                         APDU rounds) instead of replayed verbatim. Inert\n"
        "                         without --session-open, requires --real, and\n"
        "                         refuses combination with --startup-full-delays,\n"
        "                         --e1b-apdu, --e3-apdu-t1 and --e2x-d1-bs.\n"
        "                         Accepted and with no effect without --session-open\n"
        "  --tune-conv            replay the card conversation the application\n"
        "                         performs INSIDE the tune span (BRIEF-CCP7): the\n"
        "                         captured terrestrial segment, inserted verbatim\n"
        "                         between pre-tune steps 79 and 80. Band-matched\n"
        "                         to --band isdbt and inert without --session-open;\n"
        "                         independent of --e1b-apdu/--e3-apdu-t1/--e2x-d1-bs;\n"
        "                         the generated tables are not modified.\n"
        "  --tune-conv-bs         the same for the bs capture's satellite\n"
        "                         conversation, band-matched to --band isdbs.\n"
        "  --tune-live            perform the tune-span card conversation LIVE\n"
        "                         (BRIEF-CCP13): poll the 0x4956 fill counter and\n"
        "                         stage each read at the offered size, per\n"
        "                         PCAP-ANALYSIS-R5-CONV, instead of replaying a\n"
        "                         captured segment. Band-matched to --band isdbt,\n"
        "                         inert without --session-open, requires --real.\n"
        "  --tune-live-bs         the same for the satellite band.\n"
        "  --pretune-delays       replay the pre-tune block with the captures'\n"
        "                         own per-step pacing (BRIEF-CCP8): each wait is\n"
        "                         taken from the band's generated table and\n"
        "                         applied before the step it precedes, inside the\n"
        "                         block. Terrestrial: 10 waits, 67 ms total;\n"
        "                         satellite: 8 waits, 64 ms. Band-matched\n"
        "                         automatically and inert without --session-open;\n"
        "                         independent of --tune-conv/--tune-conv-bs. The\n"
        "                         generated tables are not modified.\n");
    (void)fprintf(out,
        "  --quiet-tune           MINITUNE experiment: cold init, terrestrial tune,\n"
        "                         then N seconds with ZERO USB transfers of any kind,\n"
        "                         then exactly ONE lock-status read block. No stream,\n"
        "                         no diagnostics. Requires the full init and a\n"
        "                         terrestrial band; opt-in only.\n"
        "  --control-tune         MINITUNE control: identical to --quiet-tune except\n"
        "                         the runner's normal lock polling runs after the tune\n"
        "                         (same wall-clock window), so the two modes differ\n"
        "                         ONLY in post-tune device traffic.\n"
        "  --quiet-wait N         post-tune wait in seconds for both modes (default 6)\n"
        "  --probe-reads          PROBE-READS diagnostic (XIT-SQR100): after the\n"
        "                         cold init and the optional session open, read\n"
        "                         0x4979/0x49E8/0x4910/0xF424 (POST-INIT), bracket\n"
        "                         the 18-byte 0x03c0 tune write with 0xF424 reads\n"
        "                         (PRE-TUNE/POST-TUNE), poll 0xF424 after the write\n"
        "                         (F424-WATCH), then read 0x49E8/0x4910/0xF424 and\n"
        "                         the lock status block (FINAL). Every read is\n"
        "                         READ_MEM (cmd 0x00), the vendor trace's 0x49xx\n"
        "                         form. Terrestrial only, requires the full cold\n"
        "                         init (except under --takeover); no stream.\n"
        "  --takeover             TAKEOVER handover mode (XIT-SQR100): assume the\n"
        "                         vendor Windows application has ALREADY\n"
        "                         initialised the stick and released it without a\n"
        "                         power cycle. Open the device and go STRAIGHT to\n"
        "                         the probe pre-tune reads (if --probe-reads) and\n"
        "                         then our tune: no init replay, no firmware\n"
        "                         upload, no session-open sequence. With\n"
        "                         --probe-reads the four-read set is labelled\n"
        "                         POST-TAKEOVER and reads the vendor session's\n"
        "                         gate/state values. Rejected with every flag that\n"
        "                         requests init/session behaviour (--session-open,\n"
        "                         --init-only, --firmware-only,\n"
        "                         --log-startup-responses, --startup-full-delays,\n"
        "                         --e1b-apdu, --e3-apdu-t1, --e2x-d1-bs,\n"
        "                         --startup-live-conv, --tune-conv,\n"
        "                         --tune-conv-bs, --tune-live, --tune-live-bs,\n"
        "                         --pretune-delays, --quiet-tune,\n"
        "                         --control-tune). Works with --real or --dry-run;\n"
        "                         --no-init is accepted because takeover already\n"
        "                         performs no init.\n");
    (void)fprintf(out,
        "  --watch-secs N         PROBE2: duration of the post-tune watch in\n"
        "                         seconds, 0.3..30 (default 0.3). The watch also\n"
        "                         reads the five-byte status page every ~250 ms and\n"
        "                         logs lock/AGC/page as STATUS-WATCH. Inert without\n"
        "                         --probe-reads.\n"
        "  --watch-addr 0xXXXX    PROBE2: XDATA address the watch polls instead of\n"
        "                         0xF424 (default 0xF424), e.g. 0x1234 for the\n"
        "                         neutral-address control. PRE/POST-TUNE and FINAL\n"
        "                         stay on 0xF424. Inert without --probe-reads.\n"
        "  --status-interval-ms N PROBE3: STATUS-WATCH sampling interval during the\n"
        "                         watch, 0..10000 ms (default 250). 0 is the\n"
        "                         endpoint-only arm: no status samples at all\n"
        "                         during the watch; the FINAL status read still\n"
        "                         happens exactly once. Inert without --probe-reads.\n"
        "  --insert-status-at-ms N\n"
        "                         PROBE3: one extra status-page read (STATUS-INSERT)\n"
        "                         at the first 10 ms poll opportunity at or after\n"
        "                         +N ms, 0..watch duration. It replaces that slot's\n"
        "                         poll, so A/B differ only in that transaction's\n"
        "                         type. Default off. Inert without --probe-reads.\n"
        "  --silent-after-ms N    PROBE3: after +N ms (0..watch duration) issue no\n"
        "                         device command for the rest of the watch; log\n"
        "                         WATCH-SILENCE with the poll count. FINAL still\n"
        "                         runs. Default off. Inert without --probe-reads.\n"
        "  --stream-after-watch   PROBE4: after the watch, start the TS stream with\n"
        "                         NO intervening status block read and NO FINAL\n"
        "                         register reads; stream for --stream-secs seconds,\n"
        "                         then report total bytes, the 188-byte-grid 0x47 and\n"
        "                         0x17 fractions, the first 64 bytes and a verdict\n"
        "                         (STREAM-FLOWING/EMPTY/GARBAGE). The FINAL/readback\n"
        "                         path is skipped: this flag WINS over\n"
        "                         --endpoint-double-read. Inert without\n"
        "                         --probe-reads.\n"
        "  --stream-secs N        PROBE4: stream duration for --stream-after-watch,\n"
        "                         1..60 seconds (default 5). Inert without\n"
        "                         --stream-after-watch.\n"
        "  --endpoint-double-read PROBE4: in the normal FINAL path (only when\n"
        "                         --stream-after-watch is absent), read the status\n"
        "                         block twice, 100 ms apart, and print both as\n"
        "                         FINAL-STATUS-1 and FINAL-STATUS-2 plus\n"
        "                         FINAL-STATUS-AGREE. Default off. Inert without\n"
        "                         --probe-reads.\n"
        "  --scan-terrestrial     FIX3: scan terrestrial physical channels 13..52\n"
        "                         (f(ch) = 473142 + (ch-13)*6000 kHz) in ONE\n"
        "                         device session: init + session open once, then\n"
        "                         per channel the shared core cold tune (55 ms\n"
        "                         settle), the standard five-frame acquisition\n"
        "                         poll (stop on 0x03, ~1.2 s window) and exactly\n"
        "                         one status block for the AGC byte. No warm\n"
        "                         retune, no stream. Prints a table and writes\n"
        "                         JSON; exit 0 even when every channel is empty.\n"
        "                         --real for hardware; --dry-run runs the same\n"
        "                         sequence against the fake backend. Terrestrial\n"
        "                         only; requires the full cold init and implies\n"
        "                         --session-open.\n");
    (void)fprintf(out,
        "  --scan-satellite [bs|cs|all]\n"
        "                         FIX5: scan the Japanese BS/CS110 transponder\n"
        "                         plans in ONE device session (default all):\n"
        "                         BS-01..BS-23 odd, 38.36 MHz from 11.72748 GHz;\n"
        "                         CS-2..CS-24 even, 40 MHz from 12.291 GHz. Each\n"
        "                         entry: the normal satellite tune (55 ms settle,\n"
        "                         captured pre-tune pacing), the standard 3 s\n"
        "                         five-frame acquisition and one status block for\n"
        "                         the AGC. A locked entry then runs the stream for\n"
        "                         up to 5 s to collect PAT/PMT/SDT/EIT names.\n"
        "                         --real for hardware; --dry-run uses the fake\n"
        "                         backend and a generated PSI multiplex.\n"
        "  --scan-all             FIX5: run terrestrial, BS and CS sequentially in\n"
        "                         one device session, one combined JSON document.\n"
        "  --scan-out FILE        FIX3/FIX5: JSON output path for a scan (default\n"
        "                         ./scan-terrestrial.json; ./scan-satellite.json\n"
        "                         for --scan-satellite, ./scan-all.json for\n"
        "                         --scan-all). Inert without a scan flag.\n");
    (void)fprintf(out,
        "  --postamble-delay-ms N FIX1/FIX2B: wait N ms (0..60000, default 55)\n"
        "                         between the successful 18-byte 0x2b tune write\n"
        "                         and the postamble, in the terrestrial cold tune\n"
        "                         and the warm retune. The vendor capture waits\n"
        "                         51.1-52.1 ms there in all seven tune writes; the\n"
        "                         probe watch sits in the same gap. 0 restores the\n"
        "                         pre-FIX1 zero-gap timing. The satellite path has\n"
        "                         no such body and is unchanged.\n"
        "  --retune-after-lock    FIX1/FIX2C: after the first post-tune 0x03,\n"
        "                         send one warm terrestrial retune (pretune\n"
        "                         delays OFF) and re-acquire for 3 s. Default\n"
        "                         on for ISDB-T; satellite has no captured\n"
        "                         post-lock retune. Inert under --probe-reads.\n"
        "  --no-retune-after-lock disable the default warm retune.\n"
        "  --stream-triple        FIX1/FIX2C: accepted for the probe stream path;\n"
        "                         the normal stream start always sends the\n"
        "                         d8e9=0x01 / d8e8=0x00 / read d8e6 heartbeat\n"
        "                         from xit_stream_start().\n"
        "  --lock-tries N         lock poll attempts (default 300; the 3 s\n"
        "                         five-frame-poll acquisition window caps them)\n"
        "  --lock-marker B        dry-run lock byte the scripted device returns (default 3)\n"
        "  --stream-buffers N     explicit TS buffer count (default: the real path\n"
        "                         runs --stream-secs; dry-run pumps 4)\n"
        "  --stream-size N        bytes per real transfer (default 153408, the\n"
        "                         captured geometry; dry-run 16384)\n"
        "  --out FILE             write TS to FILE instead of stdout\n"
        "  --dump-frames          hex dump the first 8 command frames\n"
        "  --verbose              log every command\n"
        "  --help                 this text\n");
}

static int parse_u64(const char *text, uint64_t *out)
{
    char *end = NULL;
    unsigned long long value;

    if (text == NULL || *text == '\0') {
        return 0;
    }
    value = strtoull(text, &end, 0);
    if (end == NULL || *end != '\0') {
        return 0;
    }
    *out = (uint64_t)value;
    return 1;
}

/* [PROBE2] --watch-secs: seconds with one decimal, 0.3..30, stored as ms. The
 * bounds are checked on the rounded millisecond value so 0.3 is exactly 300. */
static int parse_watch_secs(const char *text, uint32_t *out_ms)
{
    char *end = NULL;
    double value;
    uint32_t ms;

    if (text == NULL || *text == '\0') {
        return 0;
    }
    value = strtod(text, &end);
    if (end == NULL || *end != '\0') {
        return 0;
    }
    /* Written as a positive test so NaN is rejected too. */
    if (!(value >= 0.3 && value <= 30.0)) {
        return 0;
    }
    ms = (uint32_t)(value * 1000.0 + 0.5);
    if (ms < 300u || ms > 30000u) {
        return 0;
    }
    *out_ms = ms;
    return 1;
}

/* [PROBE2] --watch-addr: a 16-bit XDATA address, hex, with or without 0x. */
static int parse_watch_addr(const char *text, uint32_t *out_addr)
{
    char *end = NULL;
    unsigned long value;
    const char *p = text;

    if (p == NULL || *p == '\0') {
        return 0;
    }
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
    }
    if (*p == '\0') {
        return 0;
    }
    value = strtoul(p, &end, 16);
    if (end == NULL || *end != '\0' || value > 0xFFFFul) {
        return 0;
    }
    *out_addr = (uint32_t)value;
    return 1;
}

/* [PROBE3] A non-negative decimal millisecond count. `max` is the flag's
 * absolute ceiling; the watch-relative bound is checked after parsing, because
 * --watch-secs may appear after this flag. Negative values, signs, hex and
 * trailing text are all refused. */
static int parse_ms_value(const char *text, uint32_t max, uint32_t *out_ms)
{
    char *end = NULL;
    unsigned long value;

    if (text == NULL || *text == '\0' || *text == '-') {
        return 0;
    }
    value = strtoul(text, &end, 10);
    if (end == NULL || *end != '\0' || value > (unsigned long)max) {
        return 0;
    }
    *out_ms = (uint32_t)value;
    return 1;
}

/* [TAKEOVER] Appends one conflicting flag to the comma-separated list printed
 * by the --takeover guard. `cap` is the whole buffer, `buf` always stays NUL
 * terminated. */
static void takeover_add_conflict(char *buf, size_t cap, const char *flag)
{
    size_t used = strlen(buf);

    if (used >= cap) {
        return;
    }
    (void)snprintf(buf + used, cap - used, "%s%s", (used != 0u) ? ", " : "",
                   flag);
}

static int parse_options(int argc, char **argv, struct options *o)
{
    int i;

    o->dry_run = 1;
    o->verbose = 0;
    o->do_init = 1;
    o->init_only = 0;
    o->firmware_only = 0;
    o->session_open = 0;
    o->log_startup_responses = 0;
    o->startup_full_delays = 0;
    o->e1b_apdu = 0;
    o->e3_apdu_t1 = 0;
    o->e2x_d1_bs = 0;
    o->startup_live_conv = 0;
    o->tune_conv = 0;
    o->tune_conv_bs = 0;
    o->tune_live = 0;
    o->tune_live_bs = 0;
    o->pretune_delays = 0;
    o->dump_frames = 0;
    o->quiet_tune = 0;
    o->control_tune = 0;
    o->quiet_wait_s = 6u;
    o->probe_reads = 0;
    o->watch_ms = 300u;
    o->watch_addr = 0x0000F424u;
    o->status_interval_ms = XIT_PROBE_STATUS_INTERVAL_MS;
    o->insert_status = 0;
    o->insert_status_ms = 0u;
    o->silent_after = 0;
    o->silent_after_ms = 0u;
    o->stream_after_watch = 0;
    o->stream_secs = XIT_PROBE_STREAM_SECS_DEFAULT;
    o->endpoint_double_read = 0;
    /* [FIX2B] The vendor's 51.1-52.1 ms settle between the 18-byte tune write
     * and the postamble is the default, because the probe watch that locks
     * sits in exactly that gap (PROBE-READS section 5: "the postamble is
     * delayed ... the watch sits before it"). 0 restores the pre-FIX1 timing. */
    o->postamble_delay_ms = XIT_TUNE_POSTAMBLE_SETTLE_MS;
    o->postamble_delay_explicit = 0;
    o->retune_after_lock = 0;
    o->stream_triple = 0;
    o->stream_buffers_explicit = 0;
    o->stream_size_explicit = 0;
    o->takeover = 0;
    /* [FIX3] The scan is opt-in. Its JSON path has the brief's default even
     * when the flag is absent, so the value is always printable and inert. */
    o->scan_terrestrial = 0;
    o->scan_satellite = 0;
    o->scan_sat_scope = RUNNER_SCAN_SAT_ALL;
    o->scan_all = 0;
    o->scan_out_path = NULL; /* chosen from the scan mode when absent */
    o->band = XIT_BAND_ISDBT;
    o->freq_hz = 473142000ull;
    /* [FIX2B] 300 polls at the vendor's ~10 ms cadence is the 3 s window the
     * vendor's 51-63 poll acquisition fits inside; --lock-tries remains the
     * hard cap and an explicit smaller value still shortens it. */
    o->lock_tries = 300u;
    o->lock_marker = 0x03u;
    o->stream_buffers = 4u;
    o->stream_buffer_size = RUNNER_TS_BUFFER;
    o->out_path = NULL;

    for (i = 1; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "--dry-run") == 0) {
            o->dry_run = 1;
        } else if (strcmp(arg, "--real") == 0) {
            o->dry_run = 0;
        } else if (strcmp(arg, "--band") == 0) {
            if (i + 1 >= argc) {
                return 0;
            }
            i++;
            if (strcmp(argv[i], "isdbt") == 0) {
                o->band = XIT_BAND_ISDBT;
                o->freq_hz = 473142000ull;
            } else if (strcmp(argv[i], "isdbs") == 0) {
                o->band = XIT_BAND_ISDBS;
                o->freq_hz = 11996000000ull;
            } else {
                return 0;
            }
        } else if (strcmp(arg, "--freq-hz") == 0) {
            if (i + 1 >= argc || !parse_u64(argv[i + 1], &o->freq_hz)) {
                return 0;
            }
            i++;
        } else if (strcmp(arg, "--no-init") == 0) {
            o->do_init = 0;
        } else if (strcmp(arg, "--init-only") == 0) {
            o->init_only = 1;
        } else if (strcmp(arg, "--firmware-only") == 0) {
            o->firmware_only = 1;
        } else if (strcmp(arg, "--session-open") == 0) {
            o->session_open = 1;
        } else if (strcmp(arg, "--log-startup-responses") == 0) {
            o->log_startup_responses = 1;
        } else if (strcmp(arg, "--startup-full-delays") == 0) {
            o->startup_full_delays = 1;
        } else if (strcmp(arg, "--e1b-apdu") == 0) {
            o->e1b_apdu = 1;
        } else if (strcmp(arg, "--e3-apdu-t1") == 0) {
            o->e3_apdu_t1 = 1;
        } else if (strcmp(arg, "--e2x-d1-bs") == 0) {
            o->e2x_d1_bs = 1;
        } else if (strcmp(arg, "--startup-live-conv") == 0) {
            o->startup_live_conv = 1;
        } else if (strcmp(arg, "--tune-conv") == 0) {
            o->tune_conv = 1;
        } else if (strcmp(arg, "--tune-conv-bs") == 0) {
            o->tune_conv_bs = 1;
        } else if (strcmp(arg, "--tune-live") == 0) {
            o->tune_live = 1;
        } else if (strcmp(arg, "--tune-live-bs") == 0) {
            o->tune_live_bs = 1;
        } else if (strcmp(arg, "--pretune-delays") == 0) {
            o->pretune_delays = 1;
        } else if (strcmp(arg, "--lock-tries") == 0) {
            uint64_t value = 0;

            if (i + 1 >= argc || !parse_u64(argv[i + 1], &value)) {
                return 0;
            }
            o->lock_tries = (uint32_t)value;
            i++;
        } else if (strcmp(arg, "--lock-marker") == 0) {
            uint64_t value = 0;

            if (i + 1 >= argc || !parse_u64(argv[i + 1], &value)) {
                return 0;
            }
            o->lock_marker = (uint8_t)value;
            i++;
        } else if (strcmp(arg, "--stream-buffers") == 0) {
            uint64_t value = 0;

            if (i + 1 >= argc || !parse_u64(argv[i + 1], &value)) {
                return 0;
            }
            o->stream_buffers = (uint32_t)value;
            o->stream_buffers_explicit = 1;
            i++;
        } else if (strcmp(arg, "--stream-size") == 0) {
            uint64_t value = 0;

            if (i + 1 >= argc || !parse_u64(argv[i + 1], &value)) {
                return 0;
            }
            if (value == 0u) {
                (void)fprintf(stderr, "usage error: --stream-size takes "
                                      "1..1048576\n");
                return 0;
            }
            o->stream_buffer_size = (uint32_t)value;
            o->stream_size_explicit = 1;
            i++;
        } else if (strcmp(arg, "--out") == 0) {
            if (i + 1 >= argc) {
                return 0;
            }
            o->out_path = argv[i + 1];
            i++;
        } else if (strcmp(arg, "--quiet-tune") == 0) {
            o->quiet_tune = 1;
        } else if (strcmp(arg, "--control-tune") == 0) {
            o->control_tune = 1;
        } else if (strcmp(arg, "--quiet-wait") == 0) {
            uint64_t value = 0;

            if (i + 1 >= argc || !parse_u64(argv[i + 1], &value) ||
                value > 3600u) {
                (void)fprintf(stderr, "usage error: --quiet-wait takes 0..3600 "
                                      "seconds\n");
                return 0;
            }
            o->quiet_wait_s = (uint32_t)value;
            i++;
        } else if (strcmp(arg, "--dump-frames") == 0) {
            o->dump_frames = 1;
        } else if (strcmp(arg, "--probe-reads") == 0) {
            o->probe_reads = 1;
        } else if (strcmp(arg, "--watch-secs") == 0) {
            if (i + 1 >= argc || !parse_watch_secs(argv[i + 1], &o->watch_ms)) {
                (void)fprintf(stderr, "usage error: --watch-secs takes "
                                      "0.3..30 seconds\n");
                return 0;
            }
            i++;
        } else if (strcmp(arg, "--watch-addr") == 0) {
            if (i + 1 >= argc ||
                !parse_watch_addr(argv[i + 1], &o->watch_addr)) {
                (void)fprintf(stderr, "usage error: --watch-addr takes a 16-bit "
                                      "XDATA address (0x0000..0xFFFF)\n");
                return 0;
            }
            i++;
        } else if (strcmp(arg, "--status-interval-ms") == 0) {
            if (i + 1 >= argc ||
                !parse_ms_value(argv[i + 1], XIT_PROBE_STATUS_INTERVAL_MS_MAX,
                                &o->status_interval_ms)) {
                (void)fprintf(stderr, "usage error: --status-interval-ms takes "
                                      "0..10000 milliseconds\n");
                return 0;
            }
            i++;
        } else if (strcmp(arg, "--insert-status-at-ms") == 0) {
            /* The watch-relative upper bound is checked after the whole command
             * line is parsed (--watch-secs may follow this flag). */
            if (i + 1 >= argc ||
                !parse_ms_value(argv[i + 1], XIT_PROBE_WATCH_MS_MAX,
                                &o->insert_status_ms)) {
                (void)fprintf(stderr, "usage error: --insert-status-at-ms takes "
                                      "0..watch-duration milliseconds\n");
                return 0;
            }
            o->insert_status = 1;
            i++;
        } else if (strcmp(arg, "--silent-after-ms") == 0) {
            if (i + 1 >= argc ||
                !parse_ms_value(argv[i + 1], XIT_PROBE_WATCH_MS_MAX,
                                &o->silent_after_ms)) {
                (void)fprintf(stderr, "usage error: --silent-after-ms takes "
                                      "0..watch-duration milliseconds\n");
                return 0;
            }
            o->silent_after = 1;
            i++;
        } else if (strcmp(arg, "--stream-after-watch") == 0) {
            o->stream_after_watch = 1;
        } else if (strcmp(arg, "--stream-secs") == 0) {
            uint64_t value = 0;

            if (i + 1 >= argc || !parse_u64(argv[i + 1], &value) ||
                value < (uint64_t)XIT_PROBE_STREAM_SECS_MIN ||
                value > (uint64_t)XIT_PROBE_STREAM_SECS_MAX) {
                (void)fprintf(stderr, "usage error: --stream-secs takes 1..60 "
                                      "seconds\n");
                return 0;
            }
            o->stream_secs = (uint32_t)value;
            i++;
        } else if (strcmp(arg, "--endpoint-double-read") == 0) {
            o->endpoint_double_read = 1;
        } else if (strcmp(arg, "--postamble-delay-ms") == 0) {
            if (i + 1 >= argc ||
                !parse_ms_value(argv[i + 1], XIT_RUNNER_POSTAMBLE_DELAY_MAX,
                                &o->postamble_delay_ms)) {
                (void)fprintf(stderr, "usage error: --postamble-delay-ms takes "
                                      "0..60000 milliseconds\n");
                return 0;
            }
            o->postamble_delay_explicit = 1;
            i++;
        } else if (strcmp(arg, "--retune-after-lock") == 0) {
            o->retune_after_lock = 1;
        } else if (strcmp(arg, "--no-retune-after-lock") == 0) {
            o->retune_after_lock = -1;
        } else if (strcmp(arg, "--stream-triple") == 0) {
            o->stream_triple = 1;
        } else if (strcmp(arg, "--takeover") == 0) {
            o->takeover = 1;
        } else if (strcmp(arg, "--scan-terrestrial") == 0) {
            o->scan_terrestrial = 1;
        } else if (strcmp(arg, "--scan-all") == 0) {
            o->scan_all = 1;
        } else if (strcmp(arg, "--scan-satellite") == 0) {
            o->scan_satellite = 1;
            o->scan_sat_scope = RUNNER_SCAN_SAT_ALL;
            if (i + 1 < argc && (strcmp(argv[i + 1], "bs") == 0 ||
                                 strcmp(argv[i + 1], "cs") == 0 ||
                                 strcmp(argv[i + 1], "all") == 0)) {
                i++;
                if (strcmp(argv[i], "bs") == 0) {
                    o->scan_sat_scope = XIT_SCAN_TARGET_BS;
                } else if (strcmp(argv[i], "cs") == 0) {
                    o->scan_sat_scope = XIT_SCAN_TARGET_CS;
                } else {
                    o->scan_sat_scope = RUNNER_SCAN_SAT_ALL;
                }
            }
        } else if (strncmp(arg, "--scan-satellite=", 17) == 0) {
            const char *scope = arg + 17;

            o->scan_satellite = 1;
            if (strcmp(scope, "bs") == 0) {
                o->scan_sat_scope = XIT_SCAN_TARGET_BS;
            } else if (strcmp(scope, "cs") == 0) {
                o->scan_sat_scope = XIT_SCAN_TARGET_CS;
            } else if (strcmp(scope, "all") == 0) {
                o->scan_sat_scope = RUNNER_SCAN_SAT_ALL;
            } else {
                (void)fprintf(stderr,
                              "usage error: --scan-satellite takes bs, cs or "
                              "all\n");
                return 0;
            }
        } else if (strcmp(arg, "--scan-out") == 0) {
            if (i + 1 >= argc) {
                return 0;
            }
            o->scan_out_path = argv[i + 1];
            i++;
        } else if (strcmp(arg, "--verbose") == 0) {
            o->verbose = 1;
        } else if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            usage(stdout);
            return -1;
        } else {
            (void)fprintf(stderr, "unknown option: %s\n", arg);
            return 0;
        }
    }

    /* [TAKEOVER] The handover mode is deliberately narrow: it may issue no
     * init replay, no firmware upload and no session-open frame, because the
     * device is assumed to be already initialised by the vendor application.
     * Every flag that would request that behaviour (or replay a captured
     * init/session/tune-span conversation) is therefore refused here, before
     * the device is opened and before a single frame, and the message names
     * the flags actually given. --no-init is not a conflict: it asks for the
     * same "no init replay" takeover already guarantees. */
    if (o->takeover != 0) {
        char conflicts[512];

        conflicts[0] = '\0';
        if (o->session_open != 0) {
            takeover_add_conflict(conflicts, sizeof(conflicts),
                                  "--session-open");
        }
        if (o->init_only != 0) {
            takeover_add_conflict(conflicts, sizeof(conflicts), "--init-only");
        }
        if (o->firmware_only != 0) {
            takeover_add_conflict(conflicts, sizeof(conflicts),
                                  "--firmware-only");
        }
        if (o->log_startup_responses != 0) {
            takeover_add_conflict(conflicts, sizeof(conflicts),
                                  "--log-startup-responses");
        }
        if (o->startup_full_delays != 0) {
            takeover_add_conflict(conflicts, sizeof(conflicts),
                                  "--startup-full-delays");
        }
        if (o->e1b_apdu != 0) {
            takeover_add_conflict(conflicts, sizeof(conflicts), "--e1b-apdu");
        }
        if (o->e3_apdu_t1 != 0) {
            takeover_add_conflict(conflicts, sizeof(conflicts),
                                  "--e3-apdu-t1");
        }
        if (o->e2x_d1_bs != 0) {
            takeover_add_conflict(conflicts, sizeof(conflicts), "--e2x-d1-bs");
        }
        if (o->startup_live_conv != 0) {
            takeover_add_conflict(conflicts, sizeof(conflicts),
                                  "--startup-live-conv");
        }
        if (o->tune_conv != 0) {
            takeover_add_conflict(conflicts, sizeof(conflicts), "--tune-conv");
        }
        if (o->tune_conv_bs != 0) {
            takeover_add_conflict(conflicts, sizeof(conflicts),
                                  "--tune-conv-bs");
        }
        if (o->tune_live != 0) {
            takeover_add_conflict(conflicts, sizeof(conflicts), "--tune-live");
        }
        if (o->tune_live_bs != 0) {
            takeover_add_conflict(conflicts, sizeof(conflicts),
                                  "--tune-live-bs");
        }
        if (o->pretune_delays != 0) {
            takeover_add_conflict(conflicts, sizeof(conflicts),
                                  "--pretune-delays");
        }
        if (o->quiet_tune != 0) {
            takeover_add_conflict(conflicts, sizeof(conflicts),
                                  "--quiet-tune");
        }
        if (o->control_tune != 0) {
            takeover_add_conflict(conflicts, sizeof(conflicts),
                                  "--control-tune");
        }
        if (conflicts[0] != '\0') {
            (void)fprintf(stderr,
                          "usage error: --takeover cannot be combined with %s "
                          "(these flags request init/session behaviour; "
                          "takeover issues no init replay, no firmware upload "
                          "and no session-open sequence)\n",
                          conflicts);
            return 0;
        }
    }

    /* BRIEF-CCP7 S3: the conversation flags are band-matched and mutually
     * exclusive. Both conditions are usage errors, refused here - before the
     * device is opened and before a single frame - rather than at tune time,
     * because a band-mismatched conversation is not a run that can be
     * interpreted (the two captures are different sessions on different bands).
     * The core refuses the same mismatch defensively, so the check cannot be
     * bypassed by another caller. */
    if (o->tune_conv != 0 && o->tune_conv_bs != 0) {
        (void)fprintf(stderr, "usage error: --tune-conv and --tune-conv-bs are "
                              "mutually exclusive\n");
        return 0;
    }
    if (o->tune_conv != 0 && o->band != XIT_BAND_ISDBT) {
        (void)fprintf(stderr, "usage error: --tune-conv is band-matched to "
                              "--band isdbt (got isdbs)\n");
        return 0;
    }
    if (o->tune_conv_bs != 0 && o->band != XIT_BAND_ISDBS) {
        (void)fprintf(stderr, "usage error: --tune-conv-bs is band-matched to "
                              "--band isdbs (got isdbt)\n");
        return 0;
    }
    /* BRIEF-CCP13: the live flags are the same conversation slot as the
     * verbatim ones - any two conversation flags together are a usage
     * error - and the live exchange needs the real card, so a dry run
     * (whose scripted transport has no counter to poll) refuses it. */
    if ((o->tune_live != 0 || o->tune_live_bs != 0) &&
        (o->tune_conv != 0 || o->tune_conv_bs != 0 ||
         (o->tune_live != 0 && o->tune_live_bs != 0))) {
        (void)fprintf(stderr, "usage error: only one of --tune-conv, "
                              "--tune-conv-bs, --tune-live, --tune-live-bs "
                              "may be given\n");
        return 0;
    }
    if (o->tune_live != 0 && o->band != XIT_BAND_ISDBT) {
        (void)fprintf(stderr, "usage error: --tune-live is band-matched to "
                              "--band isdbt (got isdbs)\n");
        return 0;
    }
    if (o->tune_live_bs != 0 && o->band != XIT_BAND_ISDBS) {
        (void)fprintf(stderr, "usage error: --tune-live-bs is band-matched "
                              "to --band isdbs (got isdbt)\n");
        return 0;
    }
    if ((o->tune_live != 0 || o->tune_live_bs != 0) && o->dry_run != 0) {
        (void)fprintf(stderr, "usage error: --tune-live/--tune-live-bs "
                              "require --real (the live conversation polls "
                              "the real card)\n");
        return 0;
    }
    /* BRIEF-CCP14: the session-open live conversation replaces the very
     * segment the CCP-6 experiment policies act on, so it refuses those
     * combinations, and like --tune-live it needs the real card. */
    if (o->startup_live_conv != 0 &&
        (o->startup_full_delays != 0 || o->e1b_apdu != 0 ||
         o->e3_apdu_t1 != 0 || o->e2x_d1_bs != 0)) {
        (void)fprintf(stderr, "usage error: --startup-live-conv cannot be "
                              "combined with --startup-full-delays, "
                              "--e1b-apdu, --e3-apdu-t1 or --e2x-d1-bs\n");
        return 0;
    }
    if (o->startup_live_conv != 0 && o->dry_run != 0) {
        (void)fprintf(stderr, "usage error: --startup-live-conv requires "
                              "--real (the live conversation polls the "
                              "real card)\n");
        return 0;
    }
    /* [MINITUNE] The quiet experiment is deliberately narrow: one terrestrial
     * tune after the established full initialisation, then a silent window and
     * exactly one status read. Refusing every combination that would add
     * pre-tune traffic or change the band keeps "the two modes differ only in
     * post-tune traffic" true by construction. */
    if (o->quiet_tune != 0 && o->control_tune != 0) {
        (void)fprintf(stderr, "usage error: --quiet-tune and --control-tune are "
                              "mutually exclusive\n");
        return 0;
    }
    if (o->quiet_tune != 0 || o->control_tune != 0) {
        if (o->do_init == 0 || o->init_only != 0 || o->firmware_only != 0) {
            (void)fprintf(stderr, "usage error: --quiet-tune/--control-tune "
                                  "require the full cold init (no --no-init, "
                                  "--init-only or --firmware-only)\n");
            return 0;
        }
        if (o->band != XIT_BAND_ISDBT) {
            (void)fprintf(stderr, "usage error: --quiet-tune/--control-tune "
                                  "are terrestrial-only (--band isdbt)\n");
            return 0;
        }
    }
    /* [PROBE-READS] The probe is narrow for the same reasons: its POST-INIT
     * reads only mean something after the full cold init, its 18-byte 0x03c0
     * bracket is the terrestrial tune write, and mixing it with the quiet
     * experiment would make the post-tune traffic uninterpretable.
     * [TAKEOVER] Under --takeover there is deliberately no cold init (and
     * --no-init is consistent with that), so the init requirement does not
     * apply; the reads then observe the vendor session and are labelled
     * POST-TAKEOVER. The band and quiet guards still apply. */
    if (o->probe_reads != 0) {
        if (o->takeover == 0 &&
            (o->do_init == 0 || o->init_only != 0 || o->firmware_only != 0)) {
            (void)fprintf(stderr, "usage error: --probe-reads requires the full "
                                  "cold init (no --no-init, --init-only or "
                                  "--firmware-only)\n");
            return 0;
        }
        if (o->band != XIT_BAND_ISDBT) {
            (void)fprintf(stderr, "usage error: --probe-reads is terrestrial-only "
                                  "(--band isdbt)\n");
            return 0;
        }
        if (o->quiet_tune != 0 || o->control_tune != 0) {
            (void)fprintf(stderr, "usage error: --probe-reads cannot be combined "
                                  "with --quiet-tune or --control-tune\n");
            return 0;
        }
    }
    /* [PROBE3] The watch-relative bounds are checked here, after the whole
     * command line is parsed, so the flag order on the command line does not
     * matter. Both are usage errors before the device is opened. */
    if (o->insert_status != 0 && o->insert_status_ms > o->watch_ms) {
        (void)fprintf(stderr, "usage error: --insert-status-at-ms %u is outside "
                              "0..%u ms (the --watch-secs duration)\n",
                      (unsigned)o->insert_status_ms, (unsigned)o->watch_ms);
        return 0;
    }
    if (o->silent_after != 0 && o->silent_after_ms > o->watch_ms) {
        (void)fprintf(stderr, "usage error: --silent-after-ms %u is outside "
                              "0..%u ms (the --watch-secs duration)\n",
                      (unsigned)o->silent_after_ms, (unsigned)o->watch_ms);
        return 0;
    }
    if (o->insert_status != 0 && o->silent_after != 0 &&
        o->insert_status_ms >= o->silent_after_ms) {
        (void)fprintf(stderr, "usage error: --insert-status-at-ms must be "
                              "earlier than --silent-after-ms (the insert would "
                              "be suppressed by the silence)\n");
        return 0;
    }
    /* [FIX1] --retune-after-lock replays the CCP-20 WARM TERRESTRIAL
     * composition; there is no equivalent warm body for ISDB-S in this build,
     * and sending the terrestrial one on the satellite band would be inventing
     * a sequence. Refuse the combination before the device is opened. The
     * postamble delay and the stream triple are band-agnostic (the delay is
     * applied by the terrestrial bodies and is simply inert on ISDB-S). */
    if (o->retune_after_lock == 1 && o->band != XIT_BAND_ISDBT) {
        (void)fprintf(stderr, "usage error: --retune-after-lock is "
                              "terrestrial-only (--band isdbt)\n");
        return 0;
    }
    /* [FIX3] The scan is one narrow composition: full cold init + one session
     * open, then 40 tunes and reads. Flags that would replace or add to that
     * sequence are refused before the device is opened, so a scan log can
     * never be mistaken for an experiment run. --session-open is implied
     * because the brief's sequence is init + session ONCE; the tune then skips
     * the band-select preamble the replay already performed. */
    {
        int scan_modes = o->scan_terrestrial + o->scan_satellite + o->scan_all;
        const char *mode_name = (o->scan_terrestrial != 0)
                                    ? "--scan-terrestrial"
                                    : (o->scan_satellite != 0) ? "--scan-satellite"
                                                               : "--scan-all";

        if (scan_modes > 1) {
            (void)fprintf(stderr, "usage error: choose one of --scan-terrestrial, "
                                  "--scan-satellite and --scan-all\n");
            return 0;
        }
        if (scan_modes != 0) {
            if (o->scan_terrestrial != 0 && o->band != XIT_BAND_ISDBT) {
                (void)fprintf(stderr, "usage error: --scan-terrestrial is "
                                      "terrestrial-only (--band isdbt)\n");
                return 0;
            }
            if (o->takeover != 0 || o->do_init == 0 || o->init_only != 0 ||
                o->firmware_only != 0) {
                (void)fprintf(stderr, "usage error: %s requires the full cold "
                                      "init (no --no-init, --init-only, "
                                      "--firmware-only or --takeover)\n",
                              mode_name);
                return 0;
            }
            if (o->probe_reads != 0 || o->quiet_tune != 0 ||
                o->control_tune != 0 || o->tune_conv != 0 ||
                o->tune_conv_bs != 0 || o->tune_live != 0 ||
                o->tune_live_bs != 0 || o->pretune_delays != 0 ||
                o->retune_after_lock == 1 || o->stream_after_watch != 0) {
                (void)fprintf(stderr, "usage error: %s cannot be combined with "
                                      "--probe-reads, --quiet-tune, "
                                      "--control-tune, a tune-conversation flag, "
                                      "--pretune-delays, --retune-after-lock or "
                                      "--stream-after-watch\n",
                              mode_name);
                return 0;
            }
            o->session_open = 1;
            if (o->scan_out_path == NULL) {
                if (o->scan_all != 0) {
                    o->scan_out_path = "./scan-all.json";
                } else if (o->scan_satellite != 0) {
                    o->scan_out_path = "./scan-satellite.json";
                } else {
                    o->scan_out_path = "./scan-terrestrial.json";
                }
            }
        }
    }
    return 1;
}

/* --- shared helpers -------------------------------------------------------- */

static struct xit_stream_ring g_ring;
static uint8_t g_ring_mem[RUNNER_RING];
static size_t g_dropped;

static int ring_sink(void *ctx, uint8_t *data, size_t len, uint32_t flags)
{
    struct xit_stream_ring *ring = (struct xit_stream_ring *)ctx;
    size_t written = xit_ring_write(ring, data, len);

    if (written != len) {
        g_dropped += len - written;
    }
    (void)flags;
    return XIT_SINK_OK;
}

static int drain_ring(FILE *out)
{
    uint8_t chunk[RUNNER_CHUNK];
    size_t n;

    while ((n = xit_ring_read(&g_ring, chunk, sizeof(chunk))) > 0u) {
        if (out != NULL && fwrite(chunk, 1, n, out) != n) {
            (void)fprintf(stderr, "write error\n");
            return 0;
        }
    }
    return 1;
}

static const char *band_name(enum xit_band band)
{
    return (band == XIT_BAND_ISDBS) ? "ISDB-S (BS/CS)" : "ISDB-T (terrestrial)";
}

static const char *lock_name(enum xit_lock_state state)
{
    switch (state) {
    case XIT_LOCKSTATE_ACQUIRING:
        return "acquiring (0x00)";
    case XIT_LOCKSTATE_SYNC:
        return "sync (0x02)";
    case XIT_LOCKSTATE_LOCKED:
        return "locked (0x03)";
    case XIT_LOCKSTATE_NO_SIGNAL:
        return "no signal (0x10)";
    default:
        return "unknown";
    }
}

/* BRIEF-CCP4: index of the session-open step a failed replay stopped at.
 * xit_device_cmd() counts only completed exchanges, so the commands that
 * succeeded inside the replay are exactly the steps before the failing one:
 * every earlier step completed, the failing one did not, and a retried step
 * still counts once. `before` is dev->commands captured just before the call. */
static size_t failed_step_index(const struct xit_device *dev, uint32_t before)
{
    return (size_t)(dev->commands - before);
}

/* [CCP-5] One line of refusal diagnostics: the raw response frame the command
 * engine retained when the device answered with a non-zero status. A transport
 * failure has no frame, so nothing is printed in that case. The status byte is
 * dev->last_status, set by the same exchange that retained the frame. */
static void print_last_response(const struct xit_device *dev)
{
    const uint8_t *frame;
    size_t len = 0u;
    size_t shown;
    size_t i;

    frame = xit_device_last_response(dev, &len);
    if (frame == NULL || len == 0u) {
        return;
    }
    shown = (len < (size_t)RUNNER_DIAG_FRAME_MAX) ? len
                                                 : (size_t)RUNNER_DIAG_FRAME_MAX;
    (void)fprintf(stderr, "last response: status 0x%02x (frame:",
                  (unsigned)dev->last_status);
    for (i = 0u; i < shown; i++) {
        (void)fprintf(stderr, " %02x", (unsigned)frame[i]);
    }
    (void)fprintf(stderr, ")\n");
}

/* BRIEF-CCP6: the probe's stderr line, one per completed session-open step:
 *
 *   startup step <idx> cmd 0x<HH> resp <hex payload, empty for none>
 *
 * The core hands over the borrowed response payload (bytes after the status byte,
 * before the checksum) and has no stdio; formatting belongs here, exactly like
 * the `last response:` line above. <idx> is decimal, <HH> is the command byte as
 * two uppercase hex digits, the payload is lowercase hex without separators, and
 * a response without a payload leaves nothing after `resp `. */
static void print_startup_response(void *ctx, size_t step_index, uint8_t cmd,
                                   const uint8_t *payload, size_t payload_len)
{
    size_t i;

    (void)ctx;
    (void)fprintf(stderr, "startup step %zu cmd 0x%02X resp ", step_index,
                  (unsigned)cmd);
    for (i = 0u; i < payload_len; i++) {
        (void)fprintf(stderr, "%02x", (unsigned)payload[i]);
    }
    (void)fputc('\n', stderr);
}

/* BRIEF-CCP6 E1: one summary line, printed only when `--startup-full-delays` is
 * actually in effect (flag given *and* --session-open given, because only that
 * replay reads the policy bit). A hardware log then states which profile ran and
 * what it programmed; a run without the flag keeps its pre-CCP6 output byte for
 * byte. The total is summed over the full-delay table itself, so it cannot drift
 * from the generated data. */
static void print_startup_delay_profile(void)
{
    const struct xit_startup_step *steps;
    size_t count = 0u;
    size_t i;
    unsigned long total = 0ul;

    steps = xit_startup_fulldelay_steps(&count);
    if (steps == NULL) {
        return;
    }
    for (i = 0u; i < count; i++) {
        total += (unsigned long)steps[i].delay_ms;
    }
    (void)printf("startup delays    full-delay profile, %lu steps, %lu ms "
                 "programmed\n", (unsigned long)count, total);
}

/* BRIEF-CCP6 E1b: one summary line, printed only when `--e1b-apdu` is actually in
 * effect (flag given *and* --session-open given, because only that replay reads
 * the policy bit). The hardware log then states which payload ran, and a run
 * without the flag keeps its pre-CCP6 output byte for byte.
 *
 * The core substitutes at the FIRST cmd 0x34 step in artifact order, and finds
 * that index in the table itself; the runner does not duplicate the search, so
 * the line names the rule rather than a fixed index. That keeps the two from ever
 * disagreeing: the wire frame is the proof (tests compare it byte for byte). */
static void print_startup_apdu_substitution(void)
{
    (void)printf("startup apdu      first 0x34 card write-in carries "
                 "90 30 00 00 00 (BRIEF-CCP6 E1b)\n");
}

/* BRIEF-CCP6 E3a: one summary line, printed only when `--e3-apdu-t1` is actually
 * in effect (flag given *and* --session-open given, because only that replay
 * reads the policy bit). Like the E1b line it names the rule rather than a fixed
 * index: the core locates the first 9-byte cmd 0x34 write-in in the table, so the
 * two can never disagree, and the wire frame is pinned by test_startup. The
 * printed bytes are the whole argument block (the 0x09 length prefix plus the
 * nine-byte T=1 block), which is what the frame carries. */
static void print_startup_t1_substitution(void)
{
    (void)printf("startup apdu t1   first 9-byte 0x34 card write-in carries "
                 "09 00 00 05 90 30 00 00 00 a5 (BRIEF-CCP6 E3a)\n");
}

/* BRIEF-CCP6 E2X: one summary line, printed only when `--e2x-d1-bs` is actually
 * in effect (flag given *and* --session-open given, because only that replay
 * reads the policy bit). The hardware log then states which D1 the run staged, so
 * a captured /tmp/e2x.log cannot be mistaken for the baseline or for another
 * experiment, and a run without the flag keeps its pre-CCP6 output byte for byte.
 *
 * Like the E1b/E3a lines it names the rule rather than a fixed step index: the
 * core locates the first 0x4900 delivery in the table itself and the runner does
 * not duplicate that search, so the two can never disagree. The frame bytes are
 * pinned by test_startup, where the recorded frames can be read. The 16 bytes
 * printed are the transplanted payload only - the header is not part of it. */
#if defined(XIT_HAVE_LIBUSB)
/* [CCP-20 gate] Only run_real() calls this, and run_real() exists only in a
 * libusb build. Without the guard a fake-only build fails -Werror
 * (unused-function) at HEAD; no behaviour changes in either configuration. */
static void print_startup_live_conv(void)
{
    (void)printf("startup conv      session-open conversation performed live "
                 "(BRIEF-CCP14)\n");
}
#endif

static void print_startup_d1_substitution(void)
{
    (void)printf("startup d1 bs     first 0x4900 delivery carries the bs session's "
                 "D1 b89424a3565363eba2c7c06a83a28aa8 (BRIEF-CCP6 E2X)\n");
}

/* True for the seven CCP-2 preamble frames: a one-byte XDATA write to one of
 * d8c5, d8c4, d8c3, d8b0, d8b1, d8af. Used by the dry run to report how many
 * preamble writes the tune actually emitted, rather than only what was
 * requested. */
static int is_band_select_write(const uint8_t *frame, size_t len)
{
    uint32_t addr;

    /* 4 header + n + space + addr32 + 1 data byte + 2 checksum. */
    if (frame == NULL || len < 13u) {
        return 0;
    }
    if (frame[XIT_OUT_OFF_CMD] != XIT_CMD_WRITE_MEM) {
        return 0;
    }
    if (frame[XIT_OUT_OFF_ARGS] != 1u ||
        frame[XIT_OUT_OFF_ARGS + 1u] != XIT_MEM_SPACE) {
        return 0;
    }
    addr = ((uint32_t)frame[XIT_OUT_OFF_ARGS + 2u] << 24) |
           ((uint32_t)frame[XIT_OUT_OFF_ARGS + 3u] << 16) |
           ((uint32_t)frame[XIT_OUT_OFF_ARGS + 4u] << 8) |
           (uint32_t)frame[XIT_OUT_OFF_ARGS + 5u];
    return addr == 0x0000D8C5u || addr == 0x0000D8C4u || addr == 0x0000D8C3u ||
           addr == 0x0000D8B0u || addr == 0x0000D8B1u || addr == 0x0000D8AFu;
}

/* Counts preamble writes in the frames the fake recorded from `base` on. */
static size_t count_band_select_writes(const struct xit_fake *fake, size_t base)
{
    size_t count = xit_fake_out_count(fake);
    size_t hits = 0u;
    size_t i;

    for (i = base; i < count; i++) {
        size_t len = 0u;
        const uint8_t *frame = xit_fake_out_frame(fake, i, &len);

        if (is_band_select_write(frame, len) != 0) {
            hits++;
        }
    }
    return hits;
}

/* [CCP-5] Builds the tune parameters for this run. The preamble is skipped only
 * when the caller has already replayed the captured startup phase successfully
 * in this process: that phase contains d8c5/d8c4 and the band select at their
 * captured positions (CCP-4 steps 115-121), and the vendor application never
 * repeats them before the pre-tune block (CCP5-ANALYSIS section 2.1). */
static void tune_params_for(const struct options *o, int skip_preamble,
                            struct xit_tune_params *params)
{
    params->freq_hz = o->freq_hz;
    params->skip_preamble = (uint8_t)((skip_preamble != 0) ? 1u : 0u);
}

/* BRIEF-CCP7 S3: the conversation policy for this run.
 *
 * The flag is INERT without --session-open, like every earlier experiment flag
 * (--e1b-apdu, --e3-apdu-t1, --e2x-d1-bs): the session-open phase is what arms
 * the tune-span experiment, so a run without it resolves to
 * XIT_TUNE_CONV_OFF and takes the pre-CCP-7 path byte for byte. Resolving here
 * rather than inside the tune keeps that property structural: the tune never
 * sees a flag it is not supposed to act on. */
static enum xit_tune_conv tune_conv_for(const struct options *o)
{
    if (o->session_open == 0) {
        return XIT_TUNE_CONV_OFF;
    }
    if (o->tune_conv != 0) {
        return XIT_TUNE_CONV_TERR;
    }
    if (o->tune_conv_bs != 0) {
        return XIT_TUNE_CONV_BS;
    }
    if (o->tune_live != 0) {
        return XIT_TUNE_CONV_LIVE_TERR;
    }
    if (o->tune_live_bs != 0) {
        return XIT_TUNE_CONV_LIVE_BS;
    }
    return XIT_TUNE_CONV_OFF;
}

/* BRIEF-CCP8 S3: the pre-tune pacing policy for this run.
 *
 * Resolved exactly like tune_conv_for(): --pretune-delays is INERT without
 * --session-open, because the session-open replay is what arms the experiment,
 * so a run without it resolves to XIT_PRETUNE_DELAYS_OFF and is byte- and
 * timing-identical to today. The band needs no resolver: the core selects the
 * terrestrial or satellite table from o->band itself (band-matched
 * automatically), and the flag is independent of --tune-conv/--tune-conv-bs. */
static enum xit_pretune_delays pretune_delays_for(const struct options *o)
{
    if (o->session_open == 0) {
        return XIT_PRETUNE_DELAYS_OFF;
    }
    if (o->pretune_delays != 0) {
        return XIT_PRETUNE_DELAYS_ON;
    }
    return XIT_PRETUNE_DELAYS_OFF;
}

/* BRIEF-CCP8: one summary line, printed only when the policy is actually in
 * effect (flag given *and* --session-open given). The step count, the wait count
 * and the total are summed over the generated table itself, so the line cannot
 * drift from the amounts the run waits; a run without the flag keeps its
 * pre-CCP8 output byte for byte. */
static void print_pretune_delay_profile(enum xit_band band)
{
    const uint16_t *profile;
    size_t count = 0u;
    size_t waits = 0u;
    size_t i;
    unsigned long total = 0ul;

    profile = xit_pretune_delay_table(band, &count);
    if (profile == NULL) {
        return;
    }
    for (i = 0u; i < count; i++) {
        if (profile[i] != 0u) {
            waits++;
            total += (unsigned long)profile[i];
        }
    }
    (void)printf("pretune delays     %s, %lu ms total across %zu waits "
                 "(BRIEF-CCP8)\n",
                 (band == XIT_BAND_ISDBS) ? "satellite" : "terrestrial", total,
                 waits);
}

/* BRIEF-CCP8: the tune call the runner makes. OFF is the existing entry point
 * as-is, so a run without the flag cannot change behaviour; ON is the CCP-8
 * entry point that adds the band's generated waits. */
static int tune_run(struct xit_device *dev, enum xit_band band,
                    const struct xit_tune_params *params,
                    enum xit_tune_conv conv, enum xit_pretune_delays delays)
{
    if (delays == XIT_PRETUNE_DELAYS_OFF) {
        return xit_tune_params_conv(dev, band, params, conv);
    }
    return xit_tune_params_conv_delays(dev, band, params, conv, delays);
}

/* [FIX1/FIX2B] Store the settle delay and say so before the tune. The FIX2B
 * default is 55 ms, so a normal run prints the line; --postamble-delay-ms 0
 * stores zero, prints the explicit "0 ms" line and restores the pre-FIX1
 * zero-gap timing. The frame sequence is the same either way. */
static void runner_set_postamble_delay(struct xit_device *dev,
                                       const struct options *o)
{
    (void)xit_tune_set_postamble_delay_ms(dev, o->postamble_delay_ms);
    if (o->postamble_delay_ms != 0u) {
        (void)printf("postamble delay   %u ms%s between the 18-byte tune write "
                     "and the postamble\n",
                     (unsigned)o->postamble_delay_ms,
                     (o->postamble_delay_explicit != 0) ? ""
                                                        : " (default; vendor "
                                                          "51-52 ms)");
    } else if (o->postamble_delay_explicit != 0) {
        (void)printf("postamble delay   0 ms (explicit; pre-FIX1 zero-gap "
                     "timing) between the 18-byte tune write and the "
                     "postamble\n");
    }
}

/* [FIX1] One 0x01 WRITE_MEM of a single XDATA byte, built by the core's own
 * frame constructor and sent verbatim through the command engine, so the wire
 * frame is exactly the capture's (01 02 00 00 d8e9 01). */
/* [FIX1] The vendor's pre-stream heartbeat triple, sent as three raw command
 * frames immediately before a stream start: d8e9 <- 01, d8e8 <- 00, read d8e6.
 * The read value is logged. A failure is returned to the caller, which reports
 * it and does not start the stream: the experiment's last step did not happen,
 * so a byte count from it would not describe the requested sequence. */
static int runner_stream_triple(struct xit_device *dev)
{
    uint8_t value = 0u;
    int rc;

    /* [FIX2C] The frames live in the shared core now (xit_stream_start sends
     * them on every stream start); this wrapper is kept for the probe path,
     * which starts a raw transport instead of going through xit_stream_start,
     * and for the three log lines the FIX1 gates assert. */
    rc = xit_stream_heartbeat(dev, &value);
    if (rc != XIT_OK) {
        (void)fprintf(stderr, "stream triple failed: %s\n",
                      xit_status_name(rc));
        return rc;
    }
    (void)printf("stream triple     0xD8E9 <- 0x01\n");
    (void)printf("stream triple     0xD8E8 <- 0x00\n");
    (void)printf("stream triple     0xD8E6 -> 0x%02X\n", (unsigned)value);
    return XIT_OK;
}

/* [FIX2C] Report the heartbeat xit_stream_start sent, if it did. */
static void print_stream_heartbeat(const struct xit_stream *s)
{
    if (s != NULL && s->heartbeat_sent != 0u) {
        (void)printf("stream triple     0xD8E9 <- 0x01\n");
        (void)printf("stream triple     0xD8E8 <- 0x00\n");
        (void)printf("stream triple     0xD8E6 -> 0x%02X\n",
                     (unsigned)s->heartbeat_byte);
    }
}

/* [FIX1] One warm terrestrial retune after the first post-tune 0x03, with the
 * pretune pacing policy OFF exactly as the brief specifies. Logs the trigger and
 * the completion; a failure is returned so the caller can stop rather than
 * stream from a half-applied composition. */
static int runner_retune_after_lock(struct xit_device *dev,
                                    const struct options *o, uint32_t polls)
{
    int rc;

    (void)printf("retune-after-lock  lock 0x03 after %u poll(s), sending one "
                 "warm retune (pretune delays OFF)\n",
                 (unsigned)polls);
    rc = xit_tune_terrestrial_retune(dev, o->freq_hz, XIT_PRETUNE_DELAYS_OFF);
    if (rc != XIT_OK) {
        (void)fprintf(stderr, "retune-after-lock failed: %s\n",
                      xit_status_name(rc));
        print_last_response(dev);
        return rc;
    }
    (void)printf("retune-after-lock  warm retune complete, resuming the lock "
                 "poll\n");
    return XIT_OK;
}

/* [FIX2B] The post-tune lock acquisition both normal paths use. It is the
 * shared core helper, so the runner and the FFI/server execute the same
 * composition: the vendor's five-frame poll unit (`xit_lock_poll_once`) at the
 * vendor's ~10 ms cadence for up to 3 s, stopping only on 0x03.
 *
 * FIX2's status-block-per-poll is deliberately gone: xit_lock_status_block is
 * the 62-frame measurement block the vendor sends only after the first TS data
 * and then about once a second (RETUNE-ANALYSIS sections 1.2 and 6.2), not the
 * acquisition unit. `--lock-tries` remains the hard cap and `--lock-tries 0`
 * is still refused by the parser.
 *
 * A `--retune-after-lock` warm retune starts a fresh window, because it is a
 * new tune; its polls are added to the reported count. Returns the first device
 * error; the successful polls already stored in `polls` and `out` stand. */
static int runner_lock_acquire(struct xit_device *dev, const struct options *o,
                               uint32_t *polls, enum xit_lock_state *out,
                               uint8_t sat_page[XIT_SAT_PAGE_LEN],
                               int *have_sat_page)
{
    struct xit_lock_acquire_config cfg;
    struct xit_lock_status status;
    uint32_t first = 0u;
    int retuned = 0;
    int rc;

    cfg.window_ms = XIT_RUNNER_LOCK_WINDOW_MS;
    cfg.interval_ms = XIT_RUNNER_LOCK_INTERVAL_MS;
    cfg.max_polls = o->lock_tries;
    *polls = 0u;
    *out = XIT_LOCKSTATE_UNKNOWN;
    *have_sat_page = 0;

    rc = xit_lock_acquire(dev, &cfg, &status, &first);
    *polls = first;
    *out = status.lock_state;
    if (status.have_sat_page != 0u) {
        (void)memcpy(sat_page, status.sat_page, XIT_SAT_PAGE_LEN);
        *have_sat_page = 1;
    }
    if (rc != XIT_OK) {
        return rc;
    }
    if (*out == XIT_LOCKSTATE_LOCKED && retuned == 0 &&
        (o->retune_after_lock == 1 ||
         (o->retune_after_lock == 0 && o->band == XIT_BAND_ISDBT))) {
        uint32_t second = 0u;

        retuned = 1;
        rc = runner_retune_after_lock(dev, o, *polls);
        if (rc != XIT_OK) {
            /* [FIX1] A failed warm retune must not leave the caller streaming
             * from a half-applied composition. Report the state as unknown, so
             * the real path takes its existing "stream skipped (no lock)"
             * abort instead of trusting the pre-retune 0x03. */
            *out = XIT_LOCKSTATE_UNKNOWN;
            return rc;
        }
        /* [FIX2C] The re-acquisition window is the first acquisition's
         * window (~3 s), not the caller's --lock-tries cap: the warm retune
         * restarts the AGC climb, and the bench's 100-poll (1 s) window only
         * reached 0x02. max_polls == 0 makes the core use window/interval+1. */
        cfg.window_ms = XIT_RUNNER_LOCK_WINDOW_MS;
        cfg.interval_ms = XIT_RUNNER_LOCK_INTERVAL_MS;
        cfg.max_polls = 0u;
        rc = xit_lock_acquire(dev, &cfg, &status, &second);
        *polls += second;
        *out = status.lock_state;
        if (status.have_sat_page != 0u) {
            (void)memcpy(sat_page, status.sat_page, XIT_SAT_PAGE_LEN);
            *have_sat_page = 1;
        } else {
            *have_sat_page = 0;
        }
        if (rc != XIT_OK) {
            return rc;
        }
    }
    return XIT_OK;
}

/* [FIX3] The scan itself, shared by the dry and real paths. The device has
 * already been opened, initialised and session-opened exactly once; this
 * function only tunes and reads. The table is printed on stdout and the same
 * rows are written to --scan-out. A scan that finds nothing is still a
 * completed scan: only a device/init failure or an unwritable output returns
 * non-zero. */
/* BRIEF-CCP7: one summary line, printed only when a conversation is actually in
 * effect (flag given *and* --session-open given). The count and the insert index
 * are read back from the generated table, so the line cannot drift from the
 * frames the run emits; a run without the flag keeps its pre-CCP7 output byte
 * for byte. */
static void print_tune_conversation(enum xit_tune_conv conv)
{
    const struct xit_tuneconv_step *steps;
    size_t count = 0u;

    steps = xit_tuneconv_steps(conv, &count);
    if (steps == NULL) {
        if (conv == XIT_TUNE_CONV_LIVE_TERR ||
            conv == XIT_TUNE_CONV_LIVE_BS) {
            (void)printf("tune conversation  %s, live counter-driven, "
                         "inserted after pre-tune step %zu (BRIEF-CCP13)\n",
                         (conv == XIT_TUNE_CONV_LIVE_BS) ? "satellite"
                                                          : "terrestrial",
                         xit_tuneconv_insert_index(conv));
        }
        return;
    }
    (void)printf("tune conversation  %s, %zu frames, inserted after pre-tune "
                 "step %zu (BRIEF-CCP7)\n",
                 (conv == XIT_TUNE_CONV_BS) ? "satellite" : "terrestrial", count,
                 xit_tuneconv_insert_index(conv));
}

/* BRIEF-CCP7: the conversation's own response lines, one per completed frame:
 *
 *   tune conv step <idx> cmd 0x<HH> resp <hex payload, empty for none>
 *
 * Same layout as the CCP-6 `startup step` line so the two logs read alike, with
 * their own prefix so a hardware log's metric (a) - the inserted conversation's
 * card read-outs against the capture's - is unambiguous. Installed only when
 * --log-startup-responses is given, exactly like the startup sink. */
static void print_tune_conv_response(void *ctx, size_t step_index, uint8_t cmd,
                                     const uint8_t *payload, size_t payload_len)
{
    size_t i;

    (void)ctx;
    (void)fprintf(stderr, "tune conv step %zu cmd 0x%02X resp ", step_index,
                  (unsigned)cmd);
    for (i = 0u; i < payload_len; i++) {
        (void)fprintf(stderr, "%02x", (unsigned)payload[i]);
    }
    (void)fputc('\n', stderr);
}

static void dump_frames(const struct xit_fake *fake)
{
    size_t count = xit_fake_out_count(fake);
    size_t limit = (count < 8u) ? count : 8u;
    size_t i;

    (void)printf("first command frames (hex):\n");
    for (i = 0u; i < limit; i++) {
        const uint8_t *frame;
        size_t len = 0u;
        size_t j;

        frame = xit_fake_out_frame(fake, i, &len);
        if (frame == NULL) {
            continue;
        }
        (void)printf("  [%2zu] ", i);
        for (j = 0u; j < len; j++) {
            (void)printf("%02x ", frame[j]);
        }
        (void)printf("\n");
    }
}

/* --- dry run --------------------------------------------------------------- */

static struct xit_fake g_fake;
static struct xit_fake_stream g_fake_stream;
static struct xit_stream g_stream;
static uint8_t g_ts_buffer[RUNNER_TS_BUFFER];

/* [FIX5] The scan's service capture: the runner owns the transport, the scan
 * module owns the plan walk. One context is built per run (dry or real). */
struct runner_scan_capture_ctx {
    struct xit_device *dev;
    int dry;
    uint32_t buffer_len;
#if defined(XIT_HAVE_LIBUSB)
    struct xit_libusb *usb;
#endif
};

static uint8_t g_scan_ts_buffer[XIT_STREAM_NOMINAL_URB];

static int runner_scan_pump(void *ctx, uint32_t slice_ms)
{
    struct runner_scan_capture_ctx *capture =
        (struct runner_scan_capture_ctx *)ctx;

    if (capture->dry != 0) {
        return xit_fake_stream_pump(&g_fake_stream, 1u,
                                    (size_t)capture->buffer_len,
                                    XIT_TS_SYNC_WIRE);
    }
#if defined(XIT_HAVE_LIBUSB)
    return xit_libusb_pump(capture->usb, slice_ms);
#else
    (void)slice_ms;
    return XIT_ERR_UNSUPPORTED;
#endif
}

/* Starts the stream on the just-tuned frequency, collects PSI for up to the
 * brief's 3 s cap, and stops the stream again. A failure is non-fatal for the
 * scan: the row keeps an empty service list. */
static int runner_scan_capture(void *ctx, unsigned target,
                               const struct xit_scan_plan_entry *entry,
                               struct xit_psi_result *out,
                               uint32_t *elapsed_ms)
{
    struct runner_scan_capture_ctx *capture =
        (struct runner_scan_capture_ctx *)ctx;
    struct xit_stream_config cfg;
    const struct xit_stream_transport *transport;
    int rc;
    int stop_rc;

    (void)target;
    (void)entry;
    xit_ring_init(&g_ring, g_ring_mem, sizeof(g_ring_mem));
    xit_fake_stream_init(&g_fake_stream, g_scan_ts_buffer,
                         sizeof(g_scan_ts_buffer));
    if (capture->dry != 0) {
        /* The offline fixture: a valid two-service PSI multiplex, so a dry-run
         * scan demonstrates the same names/services JSON the real run fills
         * from the device. Never reached on --real. */
        xit_fake_stream_set_psi(&g_fake_stream, 0x1234u, 2u);
    }
    (void)memset(&cfg, 0, sizeof(cfg));
    cfg.urb_count = (capture->dry != 0) ? 4u : 6u;
    cfg.urb_size = capture->buffer_len;
    cfg.stop_timeout_ms = (capture->dry != 0) ? 500u : 2000u;
#if defined(XIT_HAVE_LIBUSB)
    transport = (capture->dry != 0)
                    ? xit_fake_stream_transport(&g_fake_stream)
                    : xit_libusb_stream_transport(capture->usb);
#else
    transport = xit_fake_stream_transport(&g_fake_stream);
#endif
    rc = xit_stream_start(&g_stream, capture->dev, transport, &cfg, ring_sink,
                          &g_ring);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = xit_scan_capture_ring(&g_ring, runner_scan_pump, capture,
                               RUNNER_SCAN_CAPTURE_MS, out, elapsed_ms);
    stop_rc = xit_stream_stop(&g_stream, cfg.stop_timeout_ms);
    if (rc == XIT_OK) {
        rc = stop_rc;
    }
    return rc;
}

/* [FIX8] The dry-run fake's 0x03c8 payload. A terrestrial poll reads one byte
 * (--lock-marker, as before); a satellite acquisition reads the vendor's
 * three-byte page, so the scripted marker is widened into that page: 0x03
 * becomes the live signature 35 00 7c, anything else the acquiring page
 * 31 00 03. This is fixture shaping only; no product frame changes. */
static void fake_lock_payload(uint8_t marker, int satellite)
{
    xit_fake_set_payload(&g_fake, &marker, 1u);
    if (satellite != 0) {
        uint8_t page[XIT_SAT_PAGE_LEN];

        page[0] = (marker == 0x03u) ? XIT_SAT_PAGE_STATUS_LIVE
                                    : XIT_SAT_PAGE_STATUS_ACQUIRING;
        page[1] = 0x00u;
        page[2] = (marker == 0x03u) ? XIT_SAT_PAGE_LIVE_LEVEL : 0x03u;
        xit_fake_set_wide_payload(&g_fake, page, sizeof(page));
    } else {
        xit_fake_set_wide_payload(&g_fake, NULL, 0u);
    }
}

struct runner_scan_plan {
    unsigned targets[XIT_SCAN_TARGET_COUNT];
    size_t count;
};

static void runner_scan_targets(const struct options *o,
                                struct runner_scan_plan *plan)
{
    plan->count = 0u;
    if (o->scan_all != 0) {
        plan->targets[plan->count++] = XIT_SCAN_TARGET_TERRESTRIAL;
        plan->targets[plan->count++] = XIT_SCAN_TARGET_BS;
        plan->targets[plan->count++] = XIT_SCAN_TARGET_CS;
    } else if (o->scan_terrestrial != 0) {
        plan->targets[plan->count++] = XIT_SCAN_TARGET_TERRESTRIAL;
    } else if (o->scan_satellite != 0) {
        if (o->scan_sat_scope == RUNNER_SCAN_SAT_ALL) {
            plan->targets[plan->count++] = XIT_SCAN_TARGET_BS;
            plan->targets[plan->count++] = XIT_SCAN_TARGET_CS;
        } else {
            plan->targets[plan->count++] = o->scan_sat_scope;
        }
    }
}

/* [FIX3/FIX5] The scan itself, shared by the dry and real paths. The device has
 * already been opened, initialised and session-opened exactly once; this
 * function only selects the band per target, tunes and reads. The table is
 * printed on stdout and the combined per-target document is written to
 * --scan-out. A scan that finds nothing is still a completed scan: only a
 * device/init failure or an unwritable output returns non-zero. */
static int runner_scan(struct xit_device *dev, const struct options *o,
                       void *capture_ctx)
{
    struct runner_scan_plan plan;
    struct xit_scan_config cfg;
    static struct xit_scan_row rows[XIT_SCAN_TERR_CHANNEL_COUNT +
                                    XIT_SCAN_BS_COUNT + XIT_SCAN_CS_COUNT];
    FILE *json;
    size_t t;
    int rc;
    int first = 1;

    runner_scan_targets(o, &plan);
    if (plan.count == 0u) {
        (void)fprintf(stderr, "no scan target selected\n");
        return 1;
    }

    json = fopen(o->scan_out_path, "w");
    if (json == NULL) {
        (void)fprintf(stderr, "cannot open scan output %s\n",
                      o->scan_out_path);
        return 1;
    }
    (void)fputs("{\"targets\":{\n", json);

    for (t = 0u; t < plan.count; t++) {
        unsigned target = plan.targets[t];
        unsigned total = xit_scan_target_count(target);
        size_t count = 0u;
        unsigned failed = 0u;

        if (target == XIT_SCAN_TARGET_TERRESTRIAL) {
            (void)printf("scan              terrestrial channels %u..%u (%u "
                         "channels), ONE device session\n",
                         XIT_SCAN_TERR_FIRST_CHANNEL,
                         XIT_SCAN_TERR_LAST_CHANNEL, total);
            (void)printf("scan formula      %u kHz + (ch-%u) * %u kHz\n",
                         XIT_SCAN_TERR_BASE_KHZ,
                         XIT_SCAN_TERR_FIRST_CHANNEL, XIT_SCAN_TERR_STEP_KHZ);
            (void)printf("scan per channel  tune (captured pre-tune pacing) + "
                         "%u ms settle, 5-frame poll, %u ms window, one status "
                         "block only after a lock; no warm retune, no stream "
                         "except the %u ms service capture\n",
                         (unsigned)o->postamble_delay_ms,
                         (unsigned)XIT_SCAN_ACQUIRE_WINDOW_MS,
                         (unsigned)RUNNER_SCAN_CAPTURE_MS);
        } else {
            (void)printf("scan              %s plan: %u transponder(s), ONE "
                         "device session\n",
                         xit_scan_target_name(target), total);
            (void)printf("scan plan         %s: %u kHz + n * %u kHz "
                         "(n = 0..%u)\n",
                         xit_scan_target_name(target),
                         (target == XIT_SCAN_TARGET_BS)
                             ? XIT_SCAN_BS_BASE_KHZ
                             : XIT_SCAN_CS_BASE_KHZ,
                         (target == XIT_SCAN_TARGET_BS)
                             ? XIT_SCAN_BS_STEP_KHZ
                             : XIT_SCAN_CS_STEP_KHZ,
                         total - 1u);
            (void)printf("scan per entry    satellite tune (captured "
                         "pre-tune pacing, vendor wait placement), 3-byte "
                         "page poll, %u ms window, agc = page byte 2 after a "
                         "lock; no warm retune, no stream except the %u ms "
                         "service capture\n",
                         (unsigned)XIT_SCAN_SAT_ACQUIRE_WINDOW_MS,
                         (unsigned)RUNNER_SCAN_CAPTURE_MS);
        }

        cfg.window_ms = 0u; /* the target's default window */
        cfg.interval_ms = XIT_SCAN_ACQUIRE_INTERVAL_MS;
        cfg.settle_ms = o->postamble_delay_ms;
        /* The session-open replay already performed the terrestrial band
         * select; xit_scan_target_begin() selects ISDB-S once for a satellite
         * target. */
        cfg.skip_preamble = 1u;
        /* [FIX3B] Replay the captured pre-tune pacing: the working
         * composition, not an experiment flag. */
        cfg.pretune_delays = 1u;
        cfg.progress = stdout;

        /* [FIX8] The dry fake answers the band's acquisition width: one byte
         * for terrestrial, the vendor's three-byte page for satellite. */
        if (o->dry_run != 0) {
            fake_lock_payload(o->lock_marker,
                              (target != XIT_SCAN_TARGET_TERRESTRIAL) ? 1 : 0);
        }
        rc = xit_scan_target_begin(dev, target);
        if (rc != XIT_OK) {
            (void)fprintf(stderr, "scan band select failed for %s: %s\n",
                          xit_scan_target_name(target), xit_status_name(rc));
            print_last_response(dev);
            (void)fclose(json);
            return 1;
        }
        rc = xit_scan_run_target(dev, target, &cfg, runner_scan_capture,
                                 capture_ctx, rows,
                                 sizeof(rows) / sizeof(rows[0]), &count,
                                 &failed);
        if (rc != XIT_OK) {
            (void)fprintf(stderr, "scan failed at %s entry %u: %s\n",
                          xit_scan_target_name(target), failed,
                          xit_status_name(rc));
            print_last_response(dev);
            (void)fclose(json);
            return 1;
        }
        (void)printf("\n");
        xit_scan_print_rows_table(stdout, target, rows, count);
        xit_scan_print_rows_summary(stdout, target, rows, count);
        if (first == 0) {
            (void)fputs(",\n", json);
        }
        first = 0;
        rc = xit_scan_write_target_json(json, target, rows, count);
        if (rc != XIT_OK) {
            (void)fprintf(stderr, "scan output write failed: %s\n",
                          xit_status_name(rc));
            (void)fclose(json);
            return 1;
        }
    }
    (void)fputs("\n}}\n", json);
    if (fclose(json) != 0) {
        (void)fprintf(stderr, "scan output write failed\n");
        return 1;
    }
    (void)printf("scan output       %s\n", o->scan_out_path);
    (void)printf("result            PASS (%s scan complete)\n",
                 (o->scan_all != 0)
                     ? "all-target"
                     : ((o->scan_satellite != 0) ? "satellite"
                                                 : "terrestrial"));
    return 0;
}
/* --- MINITUNE: the quiet post-tune experiment ------------------------------ */

/* Everything observed across the post-tune window. The command/sequence deltas
 * are the runtime proof of the quiet property: xit_device_cmd() and
 * xit_device_exec_raw() are the only two functions that build and send a USB
 * command frame, and BOTH advance dev->next_seq before any transfer; only a
 * successful exchange increments dev->commands. A zero delta on both therefore
 * means no frame was even built for this device, let alone transferred. */
struct quiet_observation {
    uint32_t waited_ms;
    uint32_t commands_before;
    uint32_t commands_after;
    uint8_t seq_before;
    uint8_t seq_after;
    size_t fake_frames_during_wait; /* dry run only: recorded OUT frames */
    uint32_t polls;                 /* control only */
    enum xit_lock_state poll_state; /* control only */
    int poll_error;                 /* control only */
    struct xit_lock_status status;
};

/* [MINITUNE] The quiet wait. Deliberately takes only a duration: there is no
 * device, transport or fake in scope, so this function has no way to perform a
 * USB transfer. That is the structural half of the guarantee; the runtime half
 * is the dev->commands/next_seq delta checked by the caller. */
static void quiet_wait_only(uint32_t ms)
{
    if (ms != 0u) {
        xit_posix_sleep_ms(ms);
    }
}

/* [MINITUNE] Runs the post-tune half of both modes and returns the status of the
 * single status-block read. Quiet: sleep the whole window, transfer nothing.
 * Control: the runner's existing lock-poll loop (same primitive, same 10 ms
 * cadence, same --lock-tries cap and terminal states), then sleep out the rest
 * of the window so BOTH modes perform their one status read at the same elapsed
 * time. The only intended difference is the polling traffic. */
static int run_post_tune_experiment(struct xit_device *dev,
                                    const struct options *o,
                                    struct quiet_observation *obs)
{
    uint32_t window_ms = o->quiet_wait_s * 1000u;
    uint32_t start;
    uint32_t elapsed;
    size_t fake_before = xit_fake_out_count(&g_fake);
    int rc = XIT_OK;

    (void)memset(obs, 0, sizeof(*obs));
    obs->seq_before = dev->next_seq;
    obs->commands_before = dev->commands;
    start = xit_posix_now_ms();

    if (o->control_tune != 0) {
        uint32_t locks = 0u;

        obs->poll_state = XIT_LOCKSTATE_UNKNOWN;
        while (locks < o->lock_tries) {
            elapsed = (uint32_t)(xit_posix_now_ms() - start);
            if (elapsed >= window_ms) {
                break;
            }
            locks++;
            rc = xit_lock_poll_once(dev, &obs->poll_state);
            if (rc != XIT_OK) {
                obs->poll_error = rc;
                break;
            }
            if (obs->poll_state == XIT_LOCKSTATE_LOCKED ||
                obs->poll_state == XIT_LOCKSTATE_NO_SIGNAL) {
                break;
            }
            xit_posix_sleep_ms(10u);
        }
        obs->polls = locks;
        elapsed = (uint32_t)(xit_posix_now_ms() - start);
        if (elapsed < window_ms) {
            quiet_wait_only(window_ms - elapsed);
        }
    } else {
        quiet_wait_only(window_ms);
    }

    obs->waited_ms = (uint32_t)(xit_posix_now_ms() - start);
    obs->commands_after = dev->commands;
    obs->seq_after = dev->next_seq;
    obs->fake_frames_during_wait = xit_fake_out_count(&g_fake) - fake_before;

    /* Requirement 4: EXACTLY ONE established lock-status read sequence, after the
     * wait, in both modes. This is the only traffic the observation itself
     * adds, and it is identical in quiet and control. */
    return xit_lock_status_block(dev, &obs->status);
}

static const char *quiet_wait_note(const struct options *o)
{
    return (o->control_tune != 0) ? "CONTROL (normal lock polling during the wait)"
                                  : "QUIET (zero USB transfers during the wait)";
}

static void print_quiet_status(const struct xit_lock_status *st)
{
    (void)printf("lock byte         0x%02X  %s\n", (unsigned)st->lock_byte,
                 lock_name(st->lock_state));
    (void)printf("agc byte          0x%02X  (status page byte %u)\n",
                 (unsigned)st->status_page[XIT_STATUS_PAGE_AGC_INDEX],
                 (unsigned)XIT_STATUS_PAGE_AGC_INDEX);
    (void)printf("status page       %02x %02x %02x %02x %02x\n",
                 (unsigned)st->status_page[0], (unsigned)st->status_page[1],
                 (unsigned)st->status_page[2], (unsigned)st->status_page[3],
                 (unsigned)st->status_page[4]);
}

/* --- PROBE-READS ----------------------------------------------------------- */

/* Prints the run context before the POST-INIT reads, so the log reads in
 * chronological order: header, POST-INIT, the tune's PRE/POST/watch lines (the
 * hooks print those from inside the tune), then FINAL. `dry` prints the two
 * leading lines the dry path normally prints at the end; the real path has
 * already printed its own xit_runner/mode lines.
 * [TAKEOVER] The same block, with TAKEOVER in the mode line, the
 * already-initialised warning, the skipped init/session lines and a
 * POST-TAKEOVER label on the four reads. */
static void print_probe_context(const struct options *o, size_t init_frames,
                                size_t session_frames, int skip_preamble,
                                int dry)
{
    uint32_t khz = 0u;
    uint32_t field = 0u;

    if (dry != 0) {
        (void)printf("xit_runner %s\n", XIT_VERSION_STRING);
        (void)printf("mode              DRY RUN (scripted transport, no "
                     "hardware)%s\n",
                     (o->takeover != 0) ? ", TAKEOVER" : "");
    }
    if (o->takeover != 0) {
        (void)printf("takeover          WARNING: device assumed ALREADY "
                     "INITIALISED by the vendor application; no init replay, "
                     "no firmware upload, no session open\n");
    }
    if (o->watch_addr == XIT_PROBE_ADDR_F424) {
        (void)printf("probe             %sPROBE-READS, READ_MEM 0x00 reads, %u ms "
                     "0xF424 watch, ",
                     (o->takeover != 0) ? "TAKEOVER " : "",
                     (unsigned)o->watch_ms);
    } else {
        (void)printf("probe             %sPROBE-READS, READ_MEM 0x00 reads, %u ms "
                     "watch of 0x%04X (neutral-address control), ",
                     (o->takeover != 0) ? "TAKEOVER " : "",
                     (unsigned)o->watch_ms, (unsigned)o->watch_addr);
    }
    if (o->status_interval_ms == 0u) {
        (void)printf("status page off (endpoint-only)\n");
    } else {
        (void)printf("status page every %u ms\n",
                     (unsigned)o->status_interval_ms);
    }
    /* [PROBE3] Only the non-default schedule adds lines here, so the default
     * context block stays byte-identical to PROBE2. */
    if (o->insert_status != 0) {
        (void)printf("probe insert      STATUS-INSERT at +%u ms (first 10 ms "
                     "poll slot at or after; replaces that poll)\n",
                     (unsigned)o->insert_status_ms);
    }
    if (o->silent_after != 0) {
        (void)printf("probe silence     WATCH-SILENCE at +%u ms, no device "
                     "commands for the rest of the watch\n",
                     (unsigned)o->silent_after_ms);
    }
    /* [PROBE4] Only the new flags add these lines, so every pre-PROBE4 command
     * line keeps its exact context block. */
    if (o->stream_after_watch != 0) {
        (void)printf("probe stream      STREAM-AFTER-WATCH %u s; no status block "
                     "read and no FINAL register reads after the watch\n",
                     (unsigned)o->stream_secs);
        if (o->endpoint_double_read != 0) {
            (void)printf("probe double      --endpoint-double-read ignored "
                         "(--stream-after-watch wins: FINAL is skipped)\n");
        }
    } else if (o->endpoint_double_read != 0) {
        (void)printf("probe double      FINAL status block read twice, %u ms "
                     "apart (FINAL-STATUS-1/2)\n",
                     (unsigned)XIT_PROBE_DOUBLE_READ_GAP_MS);
    }
    /* The real path already printed its init/session lines before this call;
     * the dry path prints them here, once, because its summary comes later.
     * [TAKEOVER] Both lines state what did NOT run, so the transcript cannot be
     * mistaken for a cold-init run. */
    if (dry != 0) {
        if (o->takeover != 0) {
            (void)printf("init replay       skipped (TAKEOVER: no init replay, "
                         "no firmware upload)\n");
            (void)printf("session open      skipped (TAKEOVER: no session-open "
                         "sequence)\n");
        } else {
            (void)printf("init replay       %zu commands, 0 errors\n",
                         init_frames);
            if (o->session_open != 0) {
                if (o->startup_live_conv != 0) {
                    (void)printf("session open      live conversation, "
                                 "0 errors\n");
                } else {
                    (void)printf("session open      %zu commands, 0 errors\n",
                                 session_frames);
                }
            }
        }
    }
    (void)printf("tune preamble     %s, %u band-select writes\n",
                 (skip_preamble != 0) ? "skipped" : "emitted",
                 (skip_preamble != 0) ? 0u : (unsigned)RUNNER_PREAMBLE_WRITES);
    (void)printf("band              %s\n", band_name(o->band));
    if (o->band == XIT_BAND_ISDBS) {
        (void)xit_tune_field_satellite(o->freq_hz, &field);
        (void)printf("tune              %llu Hz -> satellite field %u\n",
                     (unsigned long long)o->freq_hz, (unsigned)field);
    } else {
        (void)xit_tune_field_terrestrial(o->freq_hz, &khz);
        (void)printf("tune              %llu Hz -> %u kHz\n",
                     (unsigned long long)o->freq_hz, (unsigned)khz);
    }
}

/* "0xNN" when the value was read, "??" otherwise. */
static const char *probe_byte(char *buf, size_t cap, int have, uint8_t value)
{
    if (have == 0) {
        return "??";
    }
    (void)snprintf(buf, cap, "0x%02X", (unsigned)value);
    return buf;
}

/* FINAL block: the three FINAL reads' compact summary, then the established
 * lock-status block, then the run verdict inputs. */
static void print_probe_final(const struct xit_device *dev,
                              const struct xit_probe_reads *p,
                              const struct xit_lock_status *st, int rc)
{
    char a[8];
    char b[8];
    char c[8];
    char d[8];
    char e[8];
    char f[8];

    (void)printf("probe summary     %s 0x4979=%s 0x49E8=%s 0x4910=%s "
                 "0xF424=%s\n",
                 (p->takeover != 0) ? "POST-TAKEOVER" : "POST-INIT",
                 probe_byte(a, sizeof(a), p->have_post_init, p->post_init_chipid),
                 probe_byte(b, sizeof(b), p->have_post_init,
                            p->post_init_demodid),
                 probe_byte(c, sizeof(c), p->have_post_init, p->post_init_gate),
                 probe_byte(d, sizeof(d), p->have_post_init, p->post_init_f424));
    (void)printf("probe summary     PRE/POST-TUNE 0xF424=%s/%s, FINAL "
                 "0x49E8=%s 0x4910=%s 0xF424=%s\n",
                 probe_byte(e, sizeof(e), p->have_pre_tune, p->pre_tune_f424),
                 probe_byte(f, sizeof(f), p->have_post_tune, p->post_tune_f424),
                 probe_byte(a, sizeof(a), p->have_final, p->final_demodid),
                 probe_byte(b, sizeof(b), p->have_final, p->final_gate),
                 probe_byte(c, sizeof(c), p->have_final, p->final_f424));
    (void)printf("probe summary     %u read(s), first error %s\n",
                 (unsigned)p->reads,
                 (p->error != XIT_OK)
                     ? xit_status_name(p->error)
                     : ((rc == XIT_OK) ? "none" : xit_status_name(rc)));
    /* [PROBE3] Only the non-default schedule adds this line: the endpoint-only
     * arm must show zero mid-watch status samples and exactly the one FINAL
     * status block. */
    if (xit_probe_schedule_nondefault(p) != 0) {
        (void)printf("probe schedule    %u status sample(s) during watch, "
                     "%u insert(s), %u status block(s) total (FINAL included), "
                     "silence %s\n",
                     (unsigned)p->status_samples, (unsigned)p->inserts,
                     (unsigned)p->status_blocks,
                     (p->silence_started != 0) ? "started" : "not started");
    }
    if (rc == XIT_OK) {
        /* [PROBE4] The double read printed FINAL-STATUS-1/2 and the agreement
         * line from inside xit_probe_final; do not print a third status block. */
        if (p->endpoint_double_read == 0) {
            print_quiet_status(st);
        }
    } else {
        (void)fprintf(stderr, "probe FINAL failed: %s\n", xit_status_name(rc));
        print_last_response(dev);
    }
}

/* [PROBE4] The dry-run stream pump: one synthetic transfer per call, paced at
 * the watch's 10 ms slot so the requested --stream-secs is a real duration and
 * the transcript's t= fields mean something. The fake stream keeps the 188-byte
 * grid continuous across calls and marks every grid position 0x17, the wire
 * marker this stick emits. */
struct dry_probe_pump {
    struct xit_fake_stream *stream;
    size_t urb_size;
};

static int dry_probe_pump(void *ctx, uint32_t timeout_ms)
{
    struct dry_probe_pump *dp = (struct dry_probe_pump *)ctx;
    int pumped;

    (void)timeout_ms;
    if (dp == NULL || dp->stream == NULL) {
        return XIT_ERR_ARG;
    }
    pumped = xit_fake_stream_pump(dp->stream, 1u, dp->urb_size,
                                  XIT_TS_SYNC_WIRE);
    if (pumped < 0) {
        return pumped;
    }
    xit_posix_sleep_ms(XIT_PROBE_POLL_INTERVAL_MS);
    return XIT_OK;
}

#if defined(XIT_HAVE_LIBUSB)
static int real_probe_pump(void *ctx, uint32_t timeout_ms)
{
    return xit_libusb_pump((struct xit_libusb *)ctx, timeout_ms);
}
#endif

/* [PROBE4] The probe summary for a stream-after-watch run: the same POST-INIT /
 * PRE/POST-TUNE lines as the FINAL path, with FINAL explicitly skipped. */
static void print_probe_stream_summary(const struct xit_probe_reads *p)
{
    char a[8];
    char b[8];
    char c[8];
    char d[8];
    char e[8];
    char f[8];

    (void)printf("probe summary     %s 0x4979=%s 0x49E8=%s 0x4910=%s "
                 "0xF424=%s\n",
                 (p->takeover != 0) ? "POST-TAKEOVER" : "POST-INIT",
                 probe_byte(a, sizeof(a), p->have_post_init, p->post_init_chipid),
                 probe_byte(b, sizeof(b), p->have_post_init,
                            p->post_init_demodid),
                 probe_byte(c, sizeof(c), p->have_post_init, p->post_init_gate),
                 probe_byte(d, sizeof(d), p->have_post_init, p->post_init_f424));
    (void)printf("probe summary     PRE/POST-TUNE 0xF424=%s/%s, FINAL skipped "
                 "(stream-after-watch)\n",
                 probe_byte(e, sizeof(e), p->have_pre_tune, p->pre_tune_f424),
                 probe_byte(f, sizeof(f), p->have_post_tune, p->post_tune_f424));
    (void)printf("probe summary     %u read(s), first error %s\n",
                 (unsigned)p->reads,
                 (p->error != XIT_OK) ? xit_status_name(p->error) : "none");
    if (xit_probe_schedule_nondefault(p) != 0) {
        (void)printf("probe schedule    %u status sample(s) during watch, "
                     "%u insert(s), %u status block(s) total (FINAL skipped), "
                     "silence %s\n",
                     (unsigned)p->status_samples, (unsigned)p->inserts,
                     (unsigned)p->status_blocks,
                     (p->silence_started != 0) ? "started" : "not started");
    }
}

/* Prints the experiment lines shared by the dry and real paths; the snapshots
 * are the ones run_post_tune_experiment() took immediately before the wait.
 * Returns 1 when the mode's property held (quiet: zero command-engine activity;
 * control: not applicable), 0 otherwise. */
static int print_quiet_observation(const struct options *o,
                                   const struct quiet_observation *obs, int dry)
{
    uint32_t delta = obs->commands_after - obs->commands_before;
    uint8_t seq_delta = (uint8_t)(obs->seq_after - obs->seq_before);
    int quiet_ok = (delta == 0u && seq_delta == 0u &&
                    (dry == 0 || obs->fake_frames_during_wait == 0u));

    (void)printf("post-tune mode    %s\n", quiet_wait_note(o));
    (void)printf("quiet wait        %u.%03u s elapsed, %u device command(s), "
                 "sequence %u -> %u\n",
                 obs->waited_ms / 1000u, obs->waited_ms % 1000u,
                 (unsigned)delta, (unsigned)obs->seq_before,
                 (unsigned)obs->seq_after);
    if (o->control_tune != 0) {
        (void)printf("control poll      %u poll(s), last state %s%s\n",
                     (unsigned)obs->polls, lock_name(obs->poll_state),
                     (obs->poll_error != XIT_OK) ? ", poll failed" : "");
    }
    if (dry != 0) {
        (void)printf("fake frames       %zu recorded during the wait\n",
                     obs->fake_frames_during_wait);
    }
    if (o->control_tune == 0) {
        (void)printf("quiet property    %s (%u device commands, sequence delta "
                     "%u%s)\n",
                     (quiet_ok != 0) ? "PASS" : "FAIL", (unsigned)delta,
                     (unsigned)seq_delta,
                     (dry != 0) ? ", 0 fake frames" : "");
    }
    /* The property line is printed only in quiet mode; the control run is
     * expected to poll, so it never fails this check. */
    return (o->control_tune != 0) ? 1 : quiet_ok;
}

/* [TAKEOVER] The dry-run schedule proof, asserted on the fake transport's own
 * recorded OUT frames rather than on the intent of the code path. It walks the
 * frames recorded before the tune starts and requires every one of them to be
 * a probe READ_MEM to one of the four probe addresses:
 *
 *   - total pre-tune frames == the expected probe reads (4 with --probe-reads,
 *     0 without), so an init replay (408 frames), a session open (167) or a
 *     firmware upload (186 x 0x29) cannot hide in the count;
 *   - zero 0x29 block-write frames, so no firmware upload ran;
 *   - zero frames that are not a probe read, so no session-open command ran.
 *
 * Returns 1 when the schedule is exactly the takeover schedule, 0 otherwise.
 * The caller aborts the run on 0: a takeover transcript that cannot prove the
 * frame schedule must not be read as one. */
static int takeover_schedule_proof(const struct xit_fake *f,
                                   size_t pre_tune_frames,
                                   size_t expected_reads)
{
    size_t uploads = 0u;
    size_t foreign = 0u;
    size_t reads = 0u;
    size_t i;
    int ok;

    for (i = 0u; i < pre_tune_frames; i++) {
        size_t len = 0u;
        const uint8_t *frame = xit_fake_out_frame(f, i, &len);
        uint32_t addr;

        if (frame == NULL || len < 10u) {
            foreign++;
            continue;
        }
        if (frame[XIT_OUT_OFF_CMD] == (uint8_t)XIT_CMD_BLOCK_WR) {
            uploads++;
            continue;
        }
        if (frame[XIT_OUT_OFF_CMD] != (uint8_t)XIT_CMD_READ_MEM) {
            foreign++;
            continue;
        }
        addr = ((uint32_t)frame[6] << 24) | ((uint32_t)frame[7] << 16) |
               ((uint32_t)frame[8] << 8) | (uint32_t)frame[9];
        if (addr == XIT_PROBE_ADDR_CHIPID || addr == XIT_PROBE_ADDR_DEMODID ||
            addr == XIT_PROBE_ADDR_GATE || addr == XIT_PROBE_ADDR_F424) {
            reads++;
        } else {
            foreign++;
        }
    }
    ok = (pre_tune_frames == expected_reads && reads == expected_reads &&
          uploads == 0u && foreign == 0u)
             ? 1
             : 0;
    (void)printf("takeover proof    pre-tune frames %zu (expected %zu probe "
                 "reads), non-probe frames %zu, firmware upload (0x29) frames "
                 "%zu: %s\n",
                 pre_tune_frames, expected_reads, foreign, uploads,
                 (ok != 0) ? "PASS" : "FAIL");
    return ok;
}

static int run_dry(const struct options *o)
{
    struct xit_device dev;
    struct xit_replay_policy policy;
    uint32_t locks = 0u;
    enum xit_lock_state state = XIT_LOCKSTATE_UNKNOWN;
    uint8_t sat_page[XIT_SAT_PAGE_LEN];
    int have_sat_page = 0;
    FILE *out = stdout;
    int rc = XIT_OK;
    uint32_t khz = 0u;
    uint32_t field = 0u;
    size_t init_frames = 0u;
    size_t session_frames = 0u;
    size_t preamble_writes = 0u;
    int skip_preamble = 0;
    uint64_t stream_bytes = 0u;
    uint64_t stream_fixed = 0u;
    uint64_t stream_bad = 0u;
    uint32_t stream_buffers = 0u;
    struct xit_probe_reads probe;
    struct xit_tune_probe probe_hooks;

    (void)memset(&probe, 0, sizeof(probe));
    (void)memset(&probe_hooks, 0, sizeof(probe_hooks));

    xit_ring_init(&g_ring, g_ring_mem, sizeof(g_ring_mem));
    g_dropped = 0u;
    xit_fake_init(&g_fake);
    xit_fake_set_auto(&g_fake, 1);
    fake_lock_payload(o->lock_marker, (o->band == XIT_BAND_ISDBS) ? 1 : 0);

    rc = xit_device_init(&dev, xit_fake_transport(&g_fake), NULL);
    if (rc != XIT_OK) {
        (void)fprintf(stderr, "device init failed: %s\n", xit_status_name(rc));
        return 1;
    }

    if (o->firmware_only) {
        rc = xit_replay_firmware(&dev);
        if (rc != XIT_OK) {
            (void)fprintf(stderr, "firmware replay failed: %s\n",
                          xit_status_name(rc));
            print_last_response(&dev);
            xit_device_fini(&dev);
            return 1;
        }
        xit_device_fini(&dev);
        (void)printf("firmware replay   186 block writes, 0 errors\n");
        (void)printf("result            PASS (offline firmware replay)\n");
        return 0;
    }

    policy.exact_seq = 1;
    policy.stop_on_error = 1;
    policy.use_delays = 0; /* a dry run does not sleep; the table is tested */
    /* BRIEF-CCP6: the session-open replay reports its responses only when the
     * probe flag is given; the init replay ignores the field. */
    policy.log_responses =
        (uint8_t)((o->log_startup_responses != 0) ? 1u : 0u);
    /* BRIEF-CCP6 E1: the session-open replay selects its delay profile from this
     * flag; the init replay ignores both bits. */
    policy.startup_full_delays =
        (uint8_t)((o->startup_full_delays != 0) ? 1u : 0u);
    /* BRIEF-CCP6 E1b: the session-open replay substitutes the published APDU for
     * the first card write-in's payload; the init replay ignores the bit, and the
     * dry run sends exactly the bytes the real run would. */
    policy.e1b_apdu = (uint8_t)((o->e1b_apdu != 0) ? 1u : 0u);
    /* BRIEF-CCP6 E3a: the T=1 substitution at the first 9-byte card write-in;
     * independent of e1b_apdu, and again the init replay ignores it. */
    policy.e3_apdu_t1 = (uint8_t)((o->e3_apdu_t1 != 0) ? 1u : 0u);
    /* BRIEF-CCP6 E2X: the D1 transplant at the first 0x4900 delivery; independent
     * of the two substitutions above, and again the init replay ignores it. The
     * dry run sends exactly the bytes the real run would. */
    policy.e2x_d1_bs = (uint8_t)((o->e2x_d1_bs != 0) ? 1u : 0u);
    /* BRIEF-CCP14: the session-open conversation runs live; the init replay
     * ignores the bit. (In run_dry this is always 0: parse refuses the flag
     * without --real.) */
    policy.live_conv = (uint8_t)((o->startup_live_conv != 0) ? 1u : 0u);
    /* [TAKEOVER] The device is assumed already initialised by the vendor
     * application, so no init replay and no firmware upload may run here: the
     * first OUT frame of this run is the first probe read (if any). The
     * schedule proof below the probe reads asserts exactly that. */
    if (o->do_init && o->takeover == 0) {
        rc = xit_replay_init(&dev, &policy);
        if (rc != XIT_OK) {
            (void)fprintf(stderr, "init replay failed: %s\n", xit_status_name(rc));
            print_last_response(&dev);
            xit_device_fini(&dev);
            return 1;
        }
        init_frames = xit_fake_out_count(&g_fake);
    }
    if (o->init_only) {
        xit_device_fini(&dev);
        (void)printf("init replay       %zu commands, 0 errors\n", init_frames);
        (void)printf("result            PASS (offline init replay)\n");
        return 0;
    }

    /* --session-open is rejected by parse_options when --takeover is given, so
     * this branch is unreachable in takeover mode; the condition is defensive. */
    if (o->session_open && o->takeover == 0) {
        /* BRIEF-CCP4: replay the captured startup phase against the fake backend
         * exactly as the real path would; a failure stops before the tune. */
        uint32_t before = dev.commands;

        rc = xit_replay_startup(&dev, &policy);
        if (rc != XIT_OK) {
            (void)fprintf(stderr, "session open failed at step %zu: %s\n",
                          failed_step_index(&dev, before), xit_status_name(rc));
            print_last_response(&dev);
            xit_device_fini(&dev);
            return 1;
        }
        session_frames = xit_fake_out_count(&g_fake) - init_frames;
        /* [CCP-5] The phase just replayed the CCP-2 preamble at its captured
         * position (steps 115-121); the tune must not repeat it. Set only on a
         * completed replay with zero refusals, in this process, in this run. */
        skip_preamble = 1;
    }

    /* [FIX3] The scan replaces the single tune + lock + stream tail: the
     * init replay and the one session open above are all the setup it needs.
     * It ends here, so no normal tune, no retune and no stream run. */
    if (o->scan_terrestrial != 0 || o->scan_satellite != 0 ||
        o->scan_all != 0) {
        struct runner_scan_capture_ctx capture;

        (void)memset(&capture, 0, sizeof(capture));
        capture.dev = &dev;
        capture.dry = 1;
        capture.buffer_len = RUNNER_TS_BUFFER;
        (void)printf("xit_runner %s\n", XIT_VERSION_STRING);
        (void)printf("mode              DRY RUN (scripted transport, no "
                     "hardware), SCAN\n");
        (void)printf("init replay       %zu commands, 0 errors\n", init_frames);
        (void)printf("session open      %zu commands, 0 errors\n",
                     session_frames);
        rc = runner_scan(&dev, o, &capture);
        xit_device_fini(&dev);
        return rc;
    }

    if (o->probe_reads != 0) {
        /* [PROBE-READS] POST-INIT runs after the init replay and the optional
         * session open, before the tune. The hook pair is installed here so the
         * PRE/POST reads bracket the 18-byte write inside the tune body. */
        xit_probe_reads_init(&probe, &dev, stdout,
                             xit_probe_poll_cap(o->watch_ms));
        (void)xit_probe_reads_set_watch(&probe, o->watch_ms, o->watch_addr);
        (void)xit_probe_reads_set_takeover(&probe, o->takeover);
        (void)xit_probe_reads_set_schedule(&probe, o->status_interval_ms,
                                           o->insert_status,
                                           o->insert_status_ms, o->silent_after,
                                           o->silent_after_ms);
        /* [PROBE4] The double read is the FINAL path's variant; with the stream
         * flag set the FINAL path never runs, so it is not enabled (stream wins
         * by construction, not by a later branch). */
        if (o->endpoint_double_read != 0 && o->stream_after_watch == 0) {
            (void)xit_probe_reads_set_double_read(&probe, 1);
        }
        probe_hooks.before_tune_write = xit_probe_before_tune_write;
        probe_hooks.after_tune_write = xit_probe_after_tune_write;
        probe_hooks.ctx = &probe;
        (void)xit_device_set_tune_probe(&dev, &probe_hooks);
        print_probe_context(o, init_frames, session_frames, skip_preamble, 1);
        if (o->retune_after_lock != 0) {
            (void)printf("retune-after-lock  ignored under --probe-reads (the "
                         "probe path has no normal lock poll)\n");
        }
        (void)xit_probe_post_init(&probe);
    } else if (o->takeover != 0) {
        /* No probe mode, so there is no context block; still print the run
         * header and what this mode assumes BEFORE the first frame. */
        (void)printf("xit_runner %s\n", XIT_VERSION_STRING);
        (void)printf("mode              DRY RUN (scripted transport, no "
                     "hardware), TAKEOVER\n");
        (void)printf("takeover          WARNING: device assumed ALREADY "
                     "INITIALISED by the vendor application; no init replay, "
                     "no firmware upload, no session open\n");
        (void)printf("takeover          first device command is our tune "
                     "(%u band-select write(s) plus the tune body)\n",
                     (unsigned)RUNNER_PREAMBLE_WRITES);
    }

    {
        struct xit_tune_params params;
        enum xit_tune_conv conv = tune_conv_for(o);
        enum xit_pretune_delays delays = pretune_delays_for(o);
        size_t before_tune = xit_fake_out_count(&g_fake);

        /* [TAKEOVER] Prove the schedule on the recorded frames before the tune
         * starts: with --probe-reads exactly the four POST-TAKEOVER reads, with
         * no --probe-reads zero frames. Anything else (an init replay, a
         * firmware upload, a session-open frame) fails the run. */
        if (o->takeover != 0 &&
            takeover_schedule_proof(&g_fake, before_tune,
                                    (o->probe_reads != 0) ? 4u : 0u) == 0) {
            (void)fprintf(stderr, "takeover schedule proof failed: the pre-tune "
                                  "frames are not exactly the expected probe "
                                  "reads\n");
            xit_device_fini(&dev);
            return 1;
        }

        /* [FIX1] Install the optional settle before the tune; zero prints
         * nothing and leaves the body's delay call unexecuted. */
        runner_set_postamble_delay(&dev, o);
        tune_params_for(o, skip_preamble, &params);
        /* BRIEF-CCP7: with conv == XIT_TUNE_CONV_OFF this is the pre-CCP-7
         * dispatch - the same two parameter-struct functions, the same band
         * ternary - so the no-flag stream is unchanged by construction, and the
         * dry run sends exactly the bytes the real run would.
         * BRIEF-CCP8: with delays == OFF the same existing entry point is called
         * as-is; only --pretune-delays adds the generated waits. */
        rc = tune_run(&dev, o->band, &params, conv, delays);
        /* Observed, not assumed: how many preamble writes this tune emitted. */
        preamble_writes = count_band_select_writes(&g_fake, before_tune);
    }
    if (rc != XIT_OK) {
        (void)fprintf(stderr, "tune failed: %s\n", xit_status_name(rc));
        print_last_response(&dev);
        xit_device_fini(&dev);
        return 1;
    }
    /* The tune just accepted the frequency, so the formula is guaranteed to
     * succeed; the summary needs the same value the wire carried. */
    if (o->band == XIT_BAND_ISDBS) {
        (void)xit_tune_field_satellite(o->freq_hz, &field);
    } else {
        (void)xit_tune_field_terrestrial(o->freq_hz, &khz);
    }

    /* [PROBE-READS] FINAL, then stop: no normal poll loop and no stream, exactly
     * like the quiet experiment. The PRE/POST/watch lines were printed from
     * inside the tune by the installed hooks. */
    if (o->probe_reads != 0) {
        if (o->stream_after_watch != 0) {
            /* [PROBE4] The stream observation: no FINAL reads, no status block.
             * The transport is started directly with the raw sink, so the
             * 0x17/0x47 distinction survives (xit_stream would repair it). */
            struct xit_probe_stream ps;
            struct dry_probe_pump dp;
            uint32_t urb_size = (o->stream_buffer_size != 0u)
                                    ? o->stream_buffer_size
                                    : RUNNER_TS_BUFFER;
            uint32_t cmds_at_watch_end;
            int src;
            int ok;

            if (urb_size > (uint32_t)sizeof(g_ts_buffer)) {
                urb_size = (uint32_t)sizeof(g_ts_buffer);
            }
            /* Captured here, before the summary print and before any stream
             * call: the printed delta then covers the whole gap from the last
             * watch activity to the stream start. */
            cmds_at_watch_end = dev.commands;
            /* [FIX1] The heartbeat-style triple, when requested, is the last
             * command traffic before the stream start. It is issued after the
             * watch-end capture, so the PROBE4 delta line counts its three
             * frames; with the flag off the delta is unchanged (0). */
            if (o->stream_triple != 0 && runner_stream_triple(&dev) != XIT_OK) {
                xit_device_fini(&dev);
                return 1;
            }
            xit_probe_stream_init(&ps, stdout);
            xit_fake_stream_init(&g_fake_stream, g_ts_buffer,
                                 sizeof(g_ts_buffer));
            dp.stream = &g_fake_stream;
            dp.urb_size = (size_t)urb_size;
            print_probe_stream_summary(&probe);
            src = xit_probe_stream_after_watch(
                &ps, &dev, xit_fake_stream_transport(&g_fake_stream),
                o->stream_secs, urb_size, probe.t_anchor_us,
                probe.t_watch_end_us, cmds_at_watch_end, dry_probe_pump, &dp);
            ok = (src == XIT_OK && probe.error == XIT_OK) ? 1 : 0;
            xit_device_fini(&dev);
            (void)printf("result            %s (probe reads, "
                         "stream-after-watch)\n",
                         (ok != 0) ? "PASS" : "FAIL");
            return (ok != 0) ? 0 : 1;
        }
        {
            struct xit_lock_status st;
            int frc;
            int ok;

            (void)memset(&st, 0, sizeof(st));
            frc = xit_probe_final(&probe, &st);
            print_probe_final(&dev, &probe, &st, frc);
            ok = (frc == XIT_OK && probe.error == XIT_OK) ? 1 : 0;
            xit_device_fini(&dev);
            (void)printf("stream            skipped (probe run ends at FINAL)\n");
            (void)printf("result            %s (probe reads)\n",
                         (ok != 0) ? "PASS" : "FAIL");
            return (ok != 0) ? 0 : 1;
        }
    }

    /* [MINITUNE] Both experiment modes end here: no normal poll loop, no stream.
     * Everything before this point is the pre-existing cold path, unchanged. */
    if (o->quiet_tune != 0 || o->control_tune != 0) {
        struct quiet_observation obs;
        int prop_ok;
        int exp_rc;

        (void)printf("xit_runner %s\n", XIT_VERSION_STRING);
        (void)printf("mode              DRY RUN (scripted transport, no hardware), "
                     "MINITUNE %s\n",
                     (o->control_tune != 0) ? "control" : "quiet");
        (void)printf("init replay       %zu commands, 0 errors\n", init_frames);
        if (o->session_open) {
            (void)printf("session open      %zu commands, 0 errors\n",
                         session_frames);
            if (o->startup_full_delays != 0) {
                print_startup_delay_profile();
            }
            if (o->e1b_apdu != 0) {
                print_startup_apdu_substitution();
            }
            if (o->e3_apdu_t1 != 0) {
                print_startup_t1_substitution();
            }
            if (o->e2x_d1_bs != 0) {
                print_startup_d1_substitution();
            }
            if (tune_conv_for(o) != XIT_TUNE_CONV_OFF) {
                print_tune_conversation(tune_conv_for(o));
            }
            if (pretune_delays_for(o) != XIT_PRETUNE_DELAYS_OFF) {
                print_pretune_delay_profile(o->band);
            }
        }
        (void)printf("tune preamble     %s, %zu band-select write%s\n",
                     (skip_preamble != 0) ? "skipped" : "emitted",
                     preamble_writes, (preamble_writes == 1u) ? "" : "s");
        (void)printf("band              %s\n", band_name(o->band));
        (void)printf("tune              %llu Hz -> %u kHz\n",
                     (unsigned long long)o->freq_hz, khz);

        exp_rc = run_post_tune_experiment(&dev, o, &obs);
        prop_ok = print_quiet_observation(o, &obs, 1);
        if (exp_rc == XIT_OK) {
            print_quiet_status(&obs.status);
        } else {
            (void)fprintf(stderr, "status block read failed: %s\n",
                          xit_status_name(exp_rc));
            print_last_response(&dev);
        }
        xit_device_fini(&dev);
        (void)printf("stream            skipped (%s experiment ends at the "
                     "status read)\n", (o->control_tune != 0) ? "control" : "quiet");
        (void)printf("result            %s (offline %s tune)\n",
                     (exp_rc == XIT_OK && prop_ok != 0) ? "PASS" : "FAIL",
                     (o->control_tune != 0) ? "control" : "quiet");
        return (exp_rc == XIT_OK && prop_ok != 0) ? 0 : 1;
    }

    /* [FIX2B] The post-tune acquisition: the vendor's five-frame poll at
     * ~10 ms, 3 s window, stop on 0x03. --retune-after-lock still fires once
     * inside the helper, on the first 0x03, and starts a fresh window. */
    rc = runner_lock_acquire(&dev, o, &locks, &state, sat_page,
                             &have_sat_page);
    if (rc != XIT_OK) {
        (void)fprintf(stderr, "lock poll failed: %s\n", xit_status_name(rc));
        xit_device_fini(&dev);
        return 1;
    }

    if (o->out_path != NULL) {
        out = fopen(o->out_path, "wb");
        if (out == NULL) {
            (void)fprintf(stderr, "cannot open %s\n", o->out_path);
            xit_device_fini(&dev);
            return 1;
        }
    }

    xit_fake_stream_init(&g_fake_stream, g_ts_buffer, sizeof(g_ts_buffer));
    {
        struct xit_stream_config cfg;

        cfg.urb_count = 4u;
        cfg.urb_size = (uint32_t)sizeof(g_ts_buffer);
        cfg.stop_timeout_ms = 500u;
        if (o->stream_buffer_size > 0u &&
            o->stream_buffer_size <= sizeof(g_ts_buffer)) {
            cfg.urb_size = o->stream_buffer_size;
        }
        rc = xit_stream_start(&g_stream, &dev,
                              xit_fake_stream_transport(&g_fake_stream), &cfg,
                              ring_sink, &g_ring);
        if (rc != XIT_OK) {
            (void)fprintf(stderr, "stream start failed: %s\n",
                          xit_status_name(rc));
            if (out != stdout) {
                (void)fclose(out);
            }
            xit_device_fini(&dev);
            return 1;
        }
        /* [FIX2C] xit_stream_start sent the vendor heartbeat; report it here
         * so the FIX1 gate lines and the run log stay unchanged. */
        print_stream_heartbeat(&g_stream);

        {
            int pumped = xit_fake_stream_pump(&g_fake_stream, o->stream_buffers,
                                              cfg.urb_size, XIT_TS_SYNC_WIRE);

            if (pumped < 0) {
                (void)fprintf(stderr, "stream pump failed: %s\n",
                              xit_status_name(pumped));
                rc = pumped;
            } else {
                stream_buffers = (uint32_t)pumped;
            }
        }
        if (!drain_ring(out)) {
            rc = XIT_ERR_IO;
        }
        {
            int stop_rc = xit_stream_stop(&g_stream, 500u);

            if (stop_rc != XIT_OK && rc == XIT_OK) {
                rc = stop_rc;
            }
        }
        /* Capture the statistics before destroy() clears the object. */
        stream_bytes = g_stream.bytes;
        stream_fixed = g_stream.fixed;
        stream_bad = g_stream.bad_markers;
        xit_stream_destroy(&g_stream);
    }

    if (out != stdout) {
        (void)fclose(out);
    }

    /* The takeover header was printed before the tune; do not repeat it. */
    if (o->takeover == 0) {
        (void)printf("xit_runner %s\n", XIT_VERSION_STRING);
        (void)printf("mode              DRY RUN (scripted transport, no "
                     "hardware)\n");
        (void)printf("init replay       %zu commands, 0 errors\n", init_frames);
    } else {
        (void)printf("init replay       skipped (TAKEOVER: no init replay, "
                     "no firmware upload)\n");
        (void)printf("session open      skipped (TAKEOVER: no session-open "
                     "sequence)\n");
    }
    if (o->session_open) {
        (void)printf("session open      %zu commands, 0 errors\n", session_frames);
        /* BRIEF-CCP6 E1: say which pacing profile ran, only when it was asked for
         * (a run without the flag keeps today's output byte for byte). */
        if (o->startup_full_delays != 0) {
            print_startup_delay_profile();
        }
        /* BRIEF-CCP6 E1b: state the substituted payload, only when asked for. */
        if (o->e1b_apdu != 0) {
            print_startup_apdu_substitution();
        }
        /* BRIEF-CCP6 E3a: state the T=1 block, only when asked for. */
        if (o->e3_apdu_t1 != 0) {
            print_startup_t1_substitution();
        }
        /* BRIEF-CCP6 E2X: state the transplanted D1, only when asked for. */
        if (o->e2x_d1_bs != 0) {
            print_startup_d1_substitution();
        }
        /* BRIEF-CCP7: state the inserted conversation, only when asked for. */
        if (tune_conv_for(o) != XIT_TUNE_CONV_OFF) {
            print_tune_conversation(tune_conv_for(o));
        }
        /* BRIEF-CCP8: state the pre-tune pacing profile, only when in effect. */
        if (pretune_delays_for(o) != XIT_PRETUNE_DELAYS_OFF) {
            print_pretune_delay_profile(o->band);
        }
    }
    (void)printf("tune preamble     %s, %zu band-select write%s\n",
                 (skip_preamble != 0) ? "skipped" : "emitted", preamble_writes,
                 (preamble_writes == 1u) ? "" : "s");
    (void)printf("band              %s\n", band_name(o->band));
    if (o->band == XIT_BAND_ISDBS) {
        (void)printf("tune              %llu Hz -> satellite field %u\n",
                     (unsigned long long)o->freq_hz, field);
    } else {
        (void)printf("tune              %llu Hz -> %u kHz\n",
                     (unsigned long long)o->freq_hz, khz);
    }
    (void)printf("lock              %s after %u poll(s)\n", lock_name(state),
                 locks);
    if (have_sat_page != 0) {
        (void)printf("lock page         %02X %02X %02X\n",
                     (unsigned)sat_page[0], (unsigned)sat_page[1],
                     (unsigned)sat_page[2]);
    }
    (void)printf("stream            %u x %u bytes in, %llu bytes forwarded, "
                 "%llu bytes repaired, %llu bad markers, %zu dropped\n",
                 stream_buffers, o->stream_buffer_size,
                 (unsigned long long)stream_bytes,
                 (unsigned long long)stream_fixed,
                 (unsigned long long)stream_bad, g_dropped);
    (void)printf("ts output         %s\n",
                 o->out_path != NULL ? o->out_path : "stdout");

    if (o->dump_frames) {
        dump_frames(&g_fake);
    }

    xit_device_fini(&dev);
    if (rc != XIT_OK) {
        (void)fprintf(stderr, "dry run finished with error: %s\n",
                      xit_status_name(rc));
        return 1;
    }
    (void)printf("result            PASS (offline chain complete)\n");
    return 0;
}

/* --- real path ------------------------------------------------------------- */

static int run_real(const struct options *o)
{
#if defined(XIT_HAVE_LIBUSB)
    struct xit_libusb backend;
    struct xit_device dev;
    struct xit_replay_policy policy;
    struct xit_stream_config cfg;
    enum xit_lock_state state = XIT_LOCKSTATE_UNKNOWN;
    uint8_t sat_page[XIT_SAT_PAGE_LEN];
    int have_sat_page = 0;
    uint32_t locks = 0u;
    uint32_t buffers = 0u;
    int skip_preamble = 0;
    FILE *out = stdout;
    int rc;
    struct xit_probe_reads probe;
    struct xit_tune_probe probe_hooks;

    (void)memset(&probe, 0, sizeof(probe));
    (void)memset(&probe_hooks, 0, sizeof(probe_hooks));

    (void)printf("xit_runner %s\n", XIT_VERSION_STRING);
    (void)printf("mode              REAL USB (VID:PID %04x:%04x, EP 0x02/0x81/0x84)%s\n",
                 XIT_USB_VID, XIT_USB_PID,
                 (o->takeover != 0) ? ", TAKEOVER" : "");
    if (o->takeover != 0) {
        /* Printed before the device is opened: the operator must see what the
         * mode assumes before any frame reaches the stick. */
        (void)printf("takeover          WARNING: device assumed ALREADY "
                     "INITIALISED by the vendor application; no init replay, "
                     "no firmware upload, no session open\n");
    }

    rc = xit_libusb_init(&backend);
    if (rc != XIT_OK) {
        (void)fprintf(stderr, "libusb init failed: %s\n", xit_status_name(rc));
        return 1;
    }
    rc = xit_device_init(&dev, xit_libusb_cmd_transport(&backend), NULL);
    if (rc != XIT_OK) {
        (void)fprintf(stderr, "open failed: %s (%s)\n", xit_status_name(rc),
                      xit_libusb_error(&backend));
        xit_libusb_shutdown(&backend);
        return 1;
    }

    policy.exact_seq = 1;
    policy.stop_on_error = 1;
    policy.use_delays = 1;
    /* BRIEF-CCP6: same probe flag on the hardware path; the init replay ignores
     * the field, only the session-open replay reads it. */
    policy.log_responses =
        (uint8_t)((o->log_startup_responses != 0) ? 1u : 0u);
    /* BRIEF-CCP6 E1: same pacing selection on the hardware path. With use_delays
     * set, the chosen table's values are the ones actually slept, uncapped. */
    policy.startup_full_delays =
        (uint8_t)((o->startup_full_delays != 0) ? 1u : 0u);
    /* BRIEF-CCP6 E1b: same payload substitution on the hardware path. */
    policy.e1b_apdu = (uint8_t)((o->e1b_apdu != 0) ? 1u : 0u);
    /* BRIEF-CCP6 E3a: same T=1 substitution on the hardware path. */
    policy.e3_apdu_t1 = (uint8_t)((o->e3_apdu_t1 != 0) ? 1u : 0u);
    /* BRIEF-CCP6 E2X: same D1 transplant on the hardware path. */
    policy.e2x_d1_bs = (uint8_t)((o->e2x_d1_bs != 0) ? 1u : 0u);
    /* BRIEF-CCP14: the session-open conversation runs live; the init replay
     * ignores the bit. (In run_dry this is always 0: parse refuses the flag
     * without --real.) */
    policy.live_conv = (uint8_t)((o->startup_live_conv != 0) ? 1u : 0u);
    /* [TAKEOVER] No init replay and no firmware upload: the vendor application
     * already performed them and the device is assumed still initialised. The
     * first OUT frame of this run is therefore the first probe read (if any). */
    if (o->do_init && o->takeover == 0) {
        rc = xit_replay_init(&dev, &policy);
        if (rc != XIT_OK) {
            (void)fprintf(stderr, "init replay failed: %s\n",
                          xit_status_name(rc));
            print_last_response(&dev);
            xit_device_fini(&dev);
            xit_libusb_shutdown(&backend);
            return 1;
        }
        (void)printf("init replay       408 commands, 0 errors\n");
    } else if (o->takeover != 0) {
        (void)printf("init replay       skipped (TAKEOVER: no init replay, "
                     "no firmware upload)\n");
        (void)printf("session open      skipped (TAKEOVER: no session-open "
                     "sequence)\n");
    }

    /* --session-open is rejected by parse_options when --takeover is given, so
     * this branch is unreachable in takeover mode; the condition is defensive. */
    if (o->session_open && o->takeover == 0) {
        /* BRIEF-CCP4: firmware+init replay -> session open -> tune -> lock poll
         * -> stream. A failure aborts here, before the tune, so a wedged device
         * is never tuned. [CCP-5] After a completed replay the tune skips the
         * preamble the replay just performed. */
        uint32_t before = dev.commands;

        rc = xit_replay_startup(&dev, &policy);
        if (rc != XIT_OK) {
            (void)fprintf(stderr, "session open failed at step %zu: %s\n",
                          failed_step_index(&dev, before), xit_status_name(rc));
            print_last_response(&dev);
            xit_device_fini(&dev);
            xit_libusb_shutdown(&backend);
            return 1;
        }
        if (o->startup_live_conv != 0) {
            /* BRIEF-CCP14: the conversation segment's frame count is live
             * (counter polls vary), so the fixed 167-command line would be
             * a false claim; the notice below names what ran instead. */
            (void)printf("session open      live conversation, 0 errors\n");
            print_startup_live_conv();
        } else {
            (void)printf("session open      167 commands, 0 errors\n");
        }
        /* BRIEF-CCP6 E1: which pacing profile this run programmed. */
        if (o->startup_full_delays != 0) {
            print_startup_delay_profile();
        }
        /* BRIEF-CCP6 E1b: which payload this run's first card write-in carried. */
        if (o->e1b_apdu != 0) {
            print_startup_apdu_substitution();
        }
        /* BRIEF-CCP6 E3a: which T=1 block this run's 9-byte write-in carried. */
        if (o->e3_apdu_t1 != 0) {
            print_startup_t1_substitution();
        }
        /* BRIEF-CCP6 E2X: which D1 this run's first 0x4900 delivery carried. */
        if (o->e2x_d1_bs != 0) {
            print_startup_d1_substitution();
        }
        /* [CCP-5] The replay just performed the CCP-2 preamble at its captured
         * position (steps 115-121); the tune must not repeat it. Set only when
         * the replay completed with zero refusals in this run. */
        skip_preamble = 1;
    }

    /* [FIX3] The scan replaces the single tune + lock + stream tail: the init
     * replay and the one session open above are all the setup it needs. It
     * ends here, so no normal tune, no retune and no stream run. */
    if (o->scan_terrestrial != 0 || o->scan_satellite != 0 ||
        o->scan_all != 0) {
        struct runner_scan_capture_ctx capture;

        (void)memset(&capture, 0, sizeof(capture));
        capture.dev = &dev;
        capture.dry = 0;
        capture.buffer_len = XIT_STREAM_NOMINAL_URB;
        capture.usb = &backend;
        rc = runner_scan(&dev, o, &capture);
        xit_device_fini(&dev);
        xit_libusb_shutdown(&backend);
        return rc;
    }

    if (o->probe_reads != 0) {
        /* [PROBE-READS] POST-INIT after the init replay and the optional session
         * open, before the tune; the hooks then bracket the 18-byte write. */
        xit_probe_reads_init(&probe, &dev, stdout,
                             xit_probe_poll_cap(o->watch_ms));
        (void)xit_probe_reads_set_watch(&probe, o->watch_ms, o->watch_addr);
        (void)xit_probe_reads_set_takeover(&probe, o->takeover);
        (void)xit_probe_reads_set_schedule(&probe, o->status_interval_ms,
                                           o->insert_status,
                                           o->insert_status_ms, o->silent_after,
                                           o->silent_after_ms);
        /* [PROBE4] The double read is the FINAL path's variant; with the stream
         * flag set the FINAL path never runs, so it is not enabled (stream wins
         * by construction, not by a later branch). */
        if (o->endpoint_double_read != 0 && o->stream_after_watch == 0) {
            (void)xit_probe_reads_set_double_read(&probe, 1);
        }
        probe_hooks.before_tune_write = xit_probe_before_tune_write;
        probe_hooks.after_tune_write = xit_probe_after_tune_write;
        probe_hooks.ctx = &probe;
        (void)xit_device_set_tune_probe(&dev, &probe_hooks);
        print_probe_context(o, (size_t)408u, (size_t)167u, skip_preamble, 0);
        if (o->retune_after_lock != 0) {
            (void)printf("retune-after-lock  ignored under --probe-reads (the "
                         "probe path has no normal lock poll)\n");
        }
        (void)xit_probe_post_init(&probe);
    }

    {
        struct xit_tune_params params;
        enum xit_tune_conv conv = tune_conv_for(o);
        enum xit_pretune_delays delays = pretune_delays_for(o);

        if (o->takeover != 0) {
            /* The libusb path has no frame recorder, so the dry run's exact
             * count cannot be reproduced here. State the limitation and the
             * construction instead of claiming a proof this backend cannot
             * produce; the code path has no init/session call at all. */
            (void)printf("takeover proof    not observable on the real backend "
                         "(no frame recorder); schedule fixed by construction: "
                         "%u pre-tune probe read(s), 0 init/session frame(s)\n",
                         (o->probe_reads != 0) ? 4u : 0u);
        }
        tune_params_for(o, skip_preamble, &params);
        /* This path cannot observe the frames, so the count is what the chosen
         * parameter value implies: 7 with the preamble, 0 without it. The probe
         * context already printed the same line before POST-INIT. */
        if (o->probe_reads == 0) {
            (void)printf("tune preamble     %s, %u band-select writes\n",
                         (skip_preamble != 0) ? "skipped" : "emitted",
                         (skip_preamble != 0) ? 0u
                                              : (unsigned)RUNNER_PREAMBLE_WRITES);
        }
        /* BRIEF-CCP7: state the inserted conversation before it runs, so the
         * log names the experiment even if the transport fails inside it. */
        if (conv != XIT_TUNE_CONV_OFF) {
            print_tune_conversation(conv);
        }
        /* BRIEF-CCP8: state the pacing profile before the tune, for the same
         * reason: a hardware log must say which experiment it is even if the
         * first post-session-open 0x2b is refused. */
        if (delays != XIT_PRETUNE_DELAYS_OFF) {
            print_pretune_delay_profile(o->band);
        }
        /* [FIX1] Install the optional settle before the tune; zero prints
         * nothing and leaves the body's delay call unexecuted. */
        runner_set_postamble_delay(&dev, o);
        rc = tune_run(&dev, o->band, &params, conv, delays);
    }
    if (rc != XIT_OK) {
        (void)fprintf(stderr, "tune failed: %s\n", xit_status_name(rc));
        print_last_response(&dev);
        xit_device_fini(&dev);
        xit_libusb_shutdown(&backend);
        return 1;
    }

    /* [PROBE-READS] FINAL, then stop: no normal poll loop and no stream. */
    if (o->probe_reads != 0) {
        if (o->stream_after_watch != 0) {
            /* [PROBE4] The stream observation on the real backend: the same raw
             * sink and the same "no command frame in between" accounting. No
             * FINAL reads and no status block are issued. */
            struct xit_probe_stream ps;
            uint32_t urb_size = (o->stream_buffer_size != 0u)
                                    ? o->stream_buffer_size
                                    : (uint32_t)RUNNER_TS_BUFFER;
            uint32_t cmds_at_watch_end;
            int src;
            int ok;

            /* Same capture as the dry path: the delta covers the whole gap. */
            cmds_at_watch_end = dev.commands;
            /* [FIX1] Same placement as the dry path: the optional triple is
             * issued after the watch-end capture, so the PROBE4 line counts its
             * three frames when the flag is on and stays 0 when it is off. */
            if (o->stream_triple != 0 && runner_stream_triple(&dev) != XIT_OK) {
                xit_device_fini(&dev);
                xit_libusb_shutdown(&backend);
                return 1;
            }
            xit_probe_stream_init(&ps, stdout);
            print_probe_stream_summary(&probe);
            src = xit_probe_stream_after_watch(
                &ps, &dev, xit_libusb_stream_transport(&backend),
                o->stream_secs, urb_size, probe.t_anchor_us,
                probe.t_watch_end_us, cmds_at_watch_end, real_probe_pump,
                &backend);
            ok = (src == XIT_OK && probe.error == XIT_OK) ? 1 : 0;
            xit_device_fini(&dev);
            xit_libusb_shutdown(&backend);
            (void)printf("result            %s (probe reads, "
                         "stream-after-watch)\n",
                         (ok != 0) ? "PASS" : "FAIL");
            return (ok != 0) ? 0 : 1;
        }
        {
            struct xit_lock_status st;
            int frc;
            int ok;

            (void)memset(&st, 0, sizeof(st));
            frc = xit_probe_final(&probe, &st);
            print_probe_final(&dev, &probe, &st, frc);
            ok = (frc == XIT_OK && probe.error == XIT_OK) ? 1 : 0;
            xit_device_fini(&dev);
            xit_libusb_shutdown(&backend);
            (void)printf("stream            skipped (probe run ends at FINAL)\n");
            (void)printf("result            %s (probe reads)\n",
                         (ok != 0) ? "PASS" : "FAIL");
            return (ok != 0) ? 0 : 1;
        }
    }

    /* [MINITUNE] The quiet/control experiment ends at the single status read:
     * no normal poll loop and no stream follow it. Everything above is the
     * pre-existing cold path, unchanged. */
    if (o->quiet_tune != 0 || o->control_tune != 0) {
        struct quiet_observation obs;
        uint32_t khz = 0u;
        int prop_ok;
        int exp_rc;

        (void)xit_tune_field_terrestrial(o->freq_hz, &khz);
        (void)printf("band              %s\n", band_name(o->band));
        (void)printf("tune              %llu Hz -> %u kHz\n",
                     (unsigned long long)o->freq_hz, khz);
        (void)printf("post-tune         dev.commands %u, sequence %u before the "
                     "wait\n", (unsigned)dev.commands, (unsigned)dev.next_seq);
        exp_rc = run_post_tune_experiment(&dev, o, &obs);
        prop_ok = print_quiet_observation(o, &obs, 0);
        if (exp_rc == XIT_OK) {
            print_quiet_status(&obs.status);
        } else {
            (void)fprintf(stderr, "status block read failed: %s\n",
                          xit_status_name(exp_rc));
            print_last_response(&dev);
        }
        (void)printf("stream            skipped (%s experiment ends at the "
                     "status read)\n", (o->control_tune != 0) ? "control" : "quiet");
        (void)printf("result            %s (real %s tune)\n",
                     (exp_rc == XIT_OK && prop_ok != 0) ? "PASS" : "FAIL",
                     (o->control_tune != 0) ? "control" : "quiet");
        xit_device_fini(&dev);
        xit_libusb_shutdown(&backend);
        return (exp_rc == XIT_OK && prop_ok != 0) ? 0 : 1;
    }

    /* [FIX2B] Same acquisition as the dry path: the vendor's five-frame poll
     * at ~10 ms, 3 s window, stop on 0x03. On a device error the old real path
     * broke out and let the lock line report the last state; keep that, because
     * the following "stream skipped (no lock)" is the bench's negative verdict,
     * not a second failure. */
    rc = runner_lock_acquire(&dev, o, &locks, &state, sat_page,
                             &have_sat_page);
    (void)printf("lock              %s after %u poll(s)\n", lock_name(state),
                 locks);
    if (have_sat_page != 0) {
        (void)printf("lock page         %02X %02X %02X\n",
                     (unsigned)sat_page[0], (unsigned)sat_page[1],
                     (unsigned)sat_page[2]);
    }

    if (state != XIT_LOCKSTATE_LOCKED) {
        /* [P3] Without lock there is no TS: the stream phase would pump
         * EP 0x84 forever (each pump times out, no buffer ever completes).
         * A no-signal verdict - or tries exhausted while still acquiring -
         * is a completed run with a negative answer, so report it and exit
         * instead of blocking until killed. */
        (void)printf("stream            skipped (no lock)\n");
        xit_device_fini(&dev);
        xit_libusb_shutdown(&backend);
        return 1;
    }

    if (o->out_path != NULL) {
        out = fopen(o->out_path, "wb");
        if (out == NULL) {
            (void)fprintf(stderr, "cannot open %s\n", o->out_path);
            xit_device_fini(&dev);
            xit_libusb_shutdown(&backend);
            return 1;
        }
    }

    xit_ring_init(&g_ring, g_ring_mem, sizeof(g_ring_mem));
    /* [FIX2C] The captured stream start submits six 153,408-byte EP 0x84 URBs
     * (RETUNE-ANALYSIS 1.2 phases 8/17/23, 5.7). The FIX2B 4 x 16,384 chain is
     * the bench's 49,632-byte stop: four completions of 12,408 bytes and then
     * the pump loop exits. --stream-size keeps the experimenter's override. */
    cfg.urb_count = 6u;
    cfg.urb_size = (o->stream_size_explicit != 0)
                       ? o->stream_buffer_size
                       : XIT_STREAM_NOMINAL_URB;
    cfg.stop_timeout_ms = 2000u;
    rc = xit_stream_start(&g_stream, &dev,
                          xit_libusb_stream_transport(&backend), &cfg, ring_sink,
                          &g_ring);
    if (rc != XIT_OK) {
        (void)fprintf(stderr, "stream start failed: %s (%s)\n",
                      xit_status_name(rc), xit_libusb_error(&backend));
        if (out != stdout) {
            (void)fclose(out);
        }
        xit_device_fini(&dev);
        xit_libusb_shutdown(&backend);
        return 1;
    }
    print_stream_heartbeat(&g_stream);

    {
        /* [FIX2C] Duration-bounded unless --stream-buffers pinned a count. The
         * old default (4 buffers) is what made a 5 s bench window report four
         * transfers and then "nothing": the runner itself stopped pumping. */
        uint64_t stream_t0 = xit_posix_now_ms();
        uint64_t stream_ms = (uint64_t)o->stream_secs * 1000ull;

        for (;;) {
            uint32_t before = backend.completed;

            if (o->stream_buffers_explicit != 0) {
                if (buffers >= o->stream_buffers) {
                    break;
                }
            } else if (xit_posix_now_ms() - stream_t0 >= stream_ms) {
                break;
            }
            rc = xit_libusb_pump(&backend, 100u);
            if (rc != XIT_OK) {
                break;
            }
            if (backend.completed != before) {
                buffers += backend.completed - before;
            }
            if (!drain_ring(out)) {
                rc = XIT_ERR_IO;
                break;
            }
        }
    }

    (void)xit_stream_stop(&g_stream, 2000u);
    (void)drain_ring(out);
    {
        uint64_t stream_bytes = g_stream.bytes;
        uint64_t stream_fixed = g_stream.fixed;
        uint32_t transfers = backend.completed;

        xit_stream_destroy(&g_stream);
        if (out != stdout) {
            (void)fclose(out);
        }
        (void)printf("stream            %u transfers, %llu bytes, %llu bytes "
                     "repaired, %zu dropped\n", transfers,
                     (unsigned long long)stream_bytes,
                     (unsigned long long)stream_fixed, g_dropped);
        (void)printf("ts output         %s\n",
                     o->out_path != NULL ? o->out_path : "stdout");
    }

    xit_device_fini(&dev);
    xit_libusb_shutdown(&backend);
    if (rc != XIT_OK) {
        (void)fprintf(stderr, "stream finished with error: %s\n",
                      xit_status_name(rc));
        return 1;
    }
    return 0;
#else
    (void)o;
    (void)fprintf(stderr,
                  "--real needs the Linux libusb backend, which was not built:\n"
                  "  libusb-1.0 development files were not found at configure time.\n"
                  "  Install libusb-1.0-0-dev and reconfigure. The offline path is:\n"
                  "  xit_runner --dry-run\n");
    return 2;
#endif
}

int main(int argc, char **argv)
{
    struct options options;
    int parsed = parse_options(argc, argv, &options);

    if (parsed < 0) {
        return 0;
    }
    if (parsed == 0) {
        usage(stderr);
        return 2;
    }

    xit_log_stderr_install(options.verbose);
    /* BRIEF-CCP6: install the probe's response sink only when the flag asked for
     * it, so a run without --log-startup-responses behaves exactly as before.
     * BRIEF-CCP7: the same switch covers the tune-span conversation, whose lines
     * carry their own prefix; without the flag neither sink reports anything. */
    if (options.log_startup_responses != 0) {
        xit_replay_set_response_log(print_startup_response, NULL);
        xit_tuneconv_set_response_log(print_tune_conv_response, NULL);
    }
    (void)memset(&g_stream, 0, sizeof(g_stream));

    return options.dry_run ? run_dry(&options) : run_real(&options);
}
