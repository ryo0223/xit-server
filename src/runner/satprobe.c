/* satprobe.c - SATPROBE2: the corrected satellite status-poll bench tool, built
 * as the sibling executable `xit_runner-satprobe`.
 *
 * Why this exists (SATDIFF-REPORT.md 0, 3.3, 5.2): the vendor's BS acquisition
 * poll is a 3-byte read of 0x03c8 (`0x2a` args `03 03 c8`) returning
 * `31 00 xx` / `35 00 xx`, with byte 2 ramping 0x03 -> 0x7c. Our normal lock
 * poll is a 1-byte read of the same address, so it cannot see that page.
 *
 * SATPROBE (round 1) armed the satellite window ONCE and then issued bare
 * 3-byte reads. The first bench sample was `10 00 03` (byte 2 = 0x03, the
 * ramp's start) and every later sample was garbage: after the first read the
 * window drains like a FIFO. The vendor repeats the four selector/doorbell
 * frames before EVERY 3-byte read (SATDIFF 3.3). SATPROBE2 therefore sends the
 * FULL five-frame cycle per poll:
 *
 *   0x2b 03c8 <- 00 a0   (window selector, satellite)
 *   0x01 f424 <- 01
 *   0x2b 03c8 <- 10
 *   0x01 f424 <- 00
 *   0x2a 03c8  n=3       (3-byte read)
 *
 * It reproduces our normal satellite cold path (init replay, session open,
 * band select as replayed, pre-tune pacing, the 17-row script + postamble),
 * then runs that cycle at the requested cadence. The interleaved 1-byte read is
 * gone; one classic 1-byte poll is taken once, after the poll window, clearly
 * separated in the log. If byte 2 reaches >= 0x70 during the window (the vendor
 * arms its stream at 0x7c), phase 2 starts the core's normal stream and counts
 * delivered bytes for 3 s. Otherwise the tool exits after the poll log.
 *
 * It sends no frame the existing paths do not send: the tune is the core's
 * satellite composition, the cycle is xit_lock_poll_cycle_n() (the same arm as
 * the five-frame poll, plus the captured n=3 read), and phase 2 is
 * xit_stream_start(). It never retunes and never writes a file: the log is the
 * deliverable.
 *
 * Usage:
 *   xit_runner-satprobe --real --band isdb-s --freq-hz <Hz>
 *       [--waits-vendor] [--poll-ms 10] [--poll-timeout-ms 3000]
 *       [--pretune-delays] [--tune-conv-bs]
 *
 * Exit status is 0 for every run outcome (a flat page and a dead device are
 * both results); 2 is reserved for a usage error before the device is opened.
 * No hardware is touched by a --help or a usage error.
 */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xit/xit_config.h"
#include "xit/xit_device.h"
#include "xit/xit_pretune_delay.h"
#include "xit/xit_replay.h"
#include "xit/xit_stream.h"
#include "xit/xit_tune.h"
#include "xit/xit_tuneconv.h"
#include "posix_time.h"

#if defined(XIT_HAVE_LIBUSB)
#include "xit_libusb.h"
#endif

/* Phase 2 mirrors the vendor arming its stream after byte 2 reaches 0x7c: the
 * core's normal stream start (heartbeat + six 153,408-byte EP 0x84 URBs) and a
 * 3 s delivery window. */
#define SATPROBE_STREAM_MS 3000u
#define SATPROBE_STREAM_URBS 6u
#define SATPROBE_STREAM_STOP_MS 2000u
#define SATPROBE_THRESHOLD 0x70u

struct satprobe_options {
    int real;
    int waits_vendor;
    int pretune_delays;
    int tune_conv_bs;
    uint64_t freq_hz;
    uint32_t poll_ms;
    uint32_t timeout_ms;
};

static void usage(FILE *out)
{
    (void)fprintf(
        out,
        "usage: xit_runner-satprobe --real --band isdb-s --freq-hz <Hz>\n"
        "           [--waits-vendor] [--poll-ms 10] [--poll-timeout-ms 3000]\n"
        "           [--pretune-delays] [--tune-conv-bs]\n"
        "\n"
        "  --real                 talk to VID:PID %04x:%04x through libusb\n"
        "  --band isdb-s          satellite band (isdbs is accepted too)\n"
        "  --freq-hz N            frequency in Hz (e.g. 11996000000)\n"
        "  --waits-vendor         use the vendor satellite script waits:\n"
        "                         11 ms after the frequency burst, 51 ms before\n"
        "                         the 03cc 08 00 close, no 55 ms after the close\n"
        "  --poll-ms N            cadence between 3-byte poll cycles (default 10)\n"
        "  --poll-timeout-ms N    total polling window (default 3000)\n"
        "  --pretune-delays       enable the CCP-8 pre-tune pacing profile\n"
        "  --tune-conv-bs         insert the 35-frame BS tune-time conversation\n"
        "\n"
        "Every poll sends the full five-frame cycle (00 a0, f424=1, 10, f424=0,\n"
        "3-byte read) and logs elapsed_ms plus the three bytes. One classic\n"
        "1-byte read is taken after the poll window, clearly separated. If byte 2\n"
        "reaches >= 0x70 the tool starts the normal stream for 3 s and logs the\n"
        "byte total; otherwise it exits after the poll log. Exit status is 0.\n",
        (unsigned)XIT_USB_VID, (unsigned)XIT_USB_PID);
}

static int parse_u64(const char *text, uint64_t *out)
{
    char *end = NULL;
    unsigned long long value;

    if (text == NULL || text[0] == '\0' || out == NULL) {
        return 0;
    }
    if (text[0] == '-') {
        return 0;
    }
    value = strtoull(text, &end, 0);
    if (end == NULL || *end != '\0') {
        return 0;
    }
    *out = (uint64_t)value;
    return 1;
}

static int parse_options(int argc, char **argv, struct satprobe_options *o)
{
    int i;

    o->real = 0;
    o->waits_vendor = 0;
    o->pretune_delays = 0;
    o->tune_conv_bs = 0;
    o->freq_hz = 0u;
    o->poll_ms = 10u;
    o->timeout_ms = 3000u;

    for (i = 1; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            usage(stdout);
            return -1;
        } else if (strcmp(arg, "--real") == 0) {
            o->real = 1;
        } else if (strcmp(arg, "--band") == 0) {
            if (i + 1 >= argc) {
                return 0;
            }
            i++;
            if (strcmp(argv[i], "isdb-s") != 0 &&
                strcmp(argv[i], "isdbs") != 0) {
                (void)fprintf(stderr,
                              "usage error: satprobe is satellite-only "
                              "(--band isdb-s)\n");
                return 0;
            }
        } else if (strcmp(arg, "--freq-hz") == 0) {
            if (i + 1 >= argc || !parse_u64(argv[i + 1], &o->freq_hz)) {
                return 0;
            }
            i++;
        } else if (strcmp(arg, "--waits-vendor") == 0) {
            o->waits_vendor = 1;
        } else if (strcmp(arg, "--pretune-delays") == 0) {
            o->pretune_delays = 1;
        } else if (strcmp(arg, "--tune-conv-bs") == 0) {
            o->tune_conv_bs = 1;
        } else if (strcmp(arg, "--poll-ms") == 0) {
            uint64_t value = 0u;

            if (i + 1 >= argc || !parse_u64(argv[i + 1], &value) ||
                value > 10000u) {
                (void)fprintf(stderr,
                              "usage error: --poll-ms takes 0..10000\n");
                return 0;
            }
            o->poll_ms = (uint32_t)value;
            i++;
        } else if (strcmp(arg, "--poll-timeout-ms") == 0) {
            uint64_t value = 0u;

            if (i + 1 >= argc || !parse_u64(argv[i + 1], &value) ||
                value == 0u || value > 600000u) {
                (void)fprintf(stderr,
                              "usage error: --poll-timeout-ms takes "
                              "1..600000\n");
                return 0;
            }
            o->timeout_ms = (uint32_t)value;
            i++;
        } else {
            (void)fprintf(stderr, "usage error: unknown argument %s\n", arg);
            return 0;
        }
    }

    if (o->real == 0) {
        (void)fprintf(stderr, "usage error: --real is required (this bench "
                              "tool has no offline mode)\n");
        return 0;
    }
    if (o->freq_hz == 0u) {
        (void)fprintf(stderr, "usage error: --freq-hz is required\n");
        return 0;
    }
    return 1;
}

#if defined(XIT_HAVE_LIBUSB)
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

/* One 3-byte poll line. A failed cycle is logged in place and the loop keeps
 * going, so one bad exchange does not discard the rest of the window. */
static void log_poll3(uint32_t elapsed_ms, const uint8_t *three, int have,
                      int rc)
{
    (void)printf("%8" PRIu32 " ms  3-byte ", elapsed_ms);
    if (have != 0) {
        (void)printf("%02X %02X %02X", (unsigned)three[0],
                     (unsigned)three[1], (unsigned)three[2]);
    } else {
        (void)printf("<%s>", xit_status_name(rc));
    }
    (void)printf("\n");
    (void)fflush(stdout);
}

/* Phase 2 sink: it only counts. The core has already repaired the complete
 * packets in place, and it never forwards a trailing fragment. */
struct satprobe_stream_count {
    uint32_t buffers;
    uint64_t bytes;
};

static int stream_count_sink(void *ctx, uint8_t *data, size_t len,
                             uint32_t flags)
{
    struct satprobe_stream_count *count =
        (struct satprobe_stream_count *)ctx;

    (void)data;
    (void)flags;
    if (count != NULL) {
        count->buffers++;
        count->bytes += (uint64_t)len;
    }
    return XIT_SINK_OK;
}

/* Phase 2: the core's normal stream start (xit_stream_start sends the vendor
 * heartbeat itself), six captured-size URBs, 3 s of delivery, then stop. The
 * byte total is the log's data; a failed start or a pump error is reported and
 * the tool still exits 0. */
static void run_stream_phase(struct xit_device *dev,
                             struct xit_libusb *backend, uint32_t threshold_ms)
{
    struct xit_stream stream;
    struct xit_stream_config cfg;
    struct satprobe_stream_count count;
    uint64_t t0;
    uint64_t elapsed;
    uint32_t transfers = 0u;
    int rc;

    (void)memset(&stream, 0, sizeof(stream));
    (void)memset(&cfg, 0, sizeof(cfg));
    (void)memset(&count, 0, sizeof(count));
    cfg.urb_count = SATPROBE_STREAM_URBS;
    cfg.urb_size = XIT_STREAM_NOMINAL_URB;
    cfg.stop_timeout_ms = SATPROBE_STREAM_STOP_MS;

    (void)printf("phase2            byte2 >= 0x%02X at %" PRIu32
                 " ms; starting the core stream "
                 "(heartbeat, %u x %u EP 0x84 URBs), %u ms\n",
                 (unsigned)SATPROBE_THRESHOLD, threshold_ms,
                 (unsigned)SATPROBE_STREAM_URBS,
                 (unsigned)XIT_STREAM_NOMINAL_URB,
                 (unsigned)SATPROBE_STREAM_MS);
    (void)fflush(stdout);

    rc = xit_stream_start(&stream, dev, xit_libusb_stream_transport(backend),
                          &cfg, stream_count_sink, &count);
    if (rc != XIT_OK) {
        (void)printf("phase2            stream start failed: %s (%s)\n",
                     xit_status_name(rc), xit_libusb_error(backend));
        (void)fflush(stdout);
        return;
    }
    if (stream.heartbeat_sent != 0u) {
        (void)printf("phase2 heartbeat  d8e9 <- 01 ; d8e8 <- 00 ; d8e6 = %02X\n",
                     (unsigned)stream.heartbeat_byte);
        (void)fflush(stdout);
    }

    t0 = (uint64_t)xit_posix_now_ms();
    for (;;) {
        uint32_t before = backend->completed;

        if ((uint64_t)xit_posix_now_ms() - t0 >=
            (uint64_t)SATPROBE_STREAM_MS) {
            break;
        }
        rc = xit_libusb_pump(backend, 100u);
        if (rc != XIT_OK) {
            (void)printf("phase2            pump stopped: %s (%s)\n",
                         xit_status_name(rc), xit_libusb_error(backend));
            break;
        }
        if (backend->completed != before) {
            transfers += backend->completed - before;
        }
    }

    elapsed = (uint64_t)xit_posix_now_ms() - t0;
    rc = xit_stream_stop(&stream, SATPROBE_STREAM_STOP_MS);
    if (rc != XIT_OK) {
        (void)printf("phase2            stream stop: %s (%s)\n",
                     xit_status_name(rc), xit_libusb_error(backend));
    }
    (void)printf("phase2 summary    %" PRIu64 " ms, %" PRIu32
                 " transfers, %" PRIu32 " buffers, %llu delivered bytes, "
                 "%llu TS bytes, %llu repaired, %llu bad markers\n",
                 elapsed, transfers, count.buffers,
                 (unsigned long long)count.bytes,
                 (unsigned long long)stream.bytes,
                 (unsigned long long)stream.fixed,
                 (unsigned long long)stream.bad_markers);
    (void)fflush(stdout);
    xit_stream_destroy(&stream);
}

/* The one 1-byte read, taken after the poll window and clearly separated. It is
 * the documented five-frame poll (arm + n=1 read), so it re-arms the window
 * instead of consuming whatever a bare read would find. */
static void post_loop_one_byte(struct xit_device *dev)
{
    uint8_t one = 0u;
    int rc;

    (void)printf("post-loop         one classic 1-byte poll (full five-frame "
                 "cycle), separated from the 3-byte window\n");
    rc = xit_lock_poll_cycle_n(dev, &one, 1u);
    if (rc == XIT_OK) {
        (void)printf("post-loop 1-byte  0x03c8 = %02X (%s)\n", (unsigned)one,
                     lock_name(xit_lock_state_from_byte(one)));
    } else {
        (void)printf("post-loop 1-byte  <%s>\n", xit_status_name(rc));
    }
    (void)fflush(stdout);
}
#endif

static int run_satprobe(const struct satprobe_options *o)
{
#if defined(XIT_HAVE_LIBUSB)
    struct xit_libusb backend;
    struct xit_device dev;
    struct xit_replay_policy policy;
    struct xit_tune_params params;
    uint8_t three[3];
    uint8_t last_three[3] = {0u, 0u, 0u};
    int have_last = 0;
    int have_first = 0;
    uint32_t first_ms = 0u;
    uint32_t t0;
    uint32_t elapsed = 0u;
    uint32_t polls = 0u;
    int rc;

    (void)printf("xit_runner-satprobe %s (SATPROBE2)\n", XIT_VERSION_STRING);
    (void)printf("mode              REAL USB (VID:PID %04x:%04x, EP "
                 "0x02/0x81/0x84)\n",
                 (unsigned)XIT_USB_VID, (unsigned)XIT_USB_PID);
    (void)printf("band              isdb-s\n");
    (void)printf("frequency         %" PRIu64 " Hz\n", o->freq_hz);
    (void)printf("tune waits        %s\n",
                 (o->waits_vendor != 0)
                     ? "vendor (11 ms after burst, 51 ms before close, no "
                       "post-close settle)"
                     : "ours (no script waits, 55 ms post-close settle)");
    (void)printf("poll              full five-frame cycle per iteration "
                 "(00 a0 ; f424 <- 01 ; 10 ; f424 <- 00 ; 0x2a n=3), every "
                 "%" PRIu32 " ms, window %" PRIu32 " ms\n",
                 o->poll_ms, o->timeout_ms);
    (void)printf("phase2            if byte2 >= 0x%02X: core stream start + "
                 "%u ms delivery count\n",
                 (unsigned)SATPROBE_THRESHOLD, (unsigned)SATPROBE_STREAM_MS);
    (void)fflush(stdout);

    rc = xit_libusb_init(&backend);
    if (rc != XIT_OK) {
        (void)fprintf(stderr, "libusb init failed: %s\n", xit_status_name(rc));
        return 0;
    }
    rc = xit_device_init(&dev, xit_libusb_cmd_transport(&backend), NULL);
    if (rc != XIT_OK) {
        (void)fprintf(stderr, "open failed: %s (%s)\n", xit_status_name(rc),
                      xit_libusb_error(&backend));
        xit_libusb_shutdown(&backend);
        return 0;
    }

    (void)memset(&policy, 0, sizeof(policy));
    policy.exact_seq = 1;
    policy.stop_on_error = 1;
    policy.use_delays = 1;

    rc = xit_replay_init(&dev, &policy);
    if (rc != XIT_OK) {
        (void)fprintf(stderr, "init replay failed: %s\n", xit_status_name(rc));
        xit_device_fini(&dev);
        xit_libusb_shutdown(&backend);
        return 0;
    }
    (void)printf("init replay       408 commands, 0 errors\n");

    rc = xit_replay_startup(&dev, &policy);
    if (rc != XIT_OK) {
        (void)fprintf(stderr, "session open failed: %s\n", xit_status_name(rc));
        xit_device_fini(&dev);
        xit_libusb_shutdown(&backend);
        return 0;
    }
    (void)printf("session open      167 commands, 0 errors\n");
    (void)printf("tune preamble     skipped, 0 band-select writes (the "
                 "session-open replay performed them)\n");

    /* The exact composition the normal runner uses, with the SATPROBE timing
     * switch and, if asked, the CCP-7/CCP-8 experiments. */
    (void)xit_tune_set_sat_vendor_waits(&dev, o->waits_vendor);
    (void)xit_tune_set_postamble_delay_ms(
        &dev, (o->waits_vendor != 0) ? 0u : XIT_TUNE_POSTAMBLE_SETTLE_MS);
    params.freq_hz = o->freq_hz;
    params.skip_preamble = 1u;
    if (o->tune_conv_bs != 0) {
        (void)printf("tune conversation 35-frame BS conversation inserted\n");
    }
    if (o->pretune_delays != 0) {
        (void)printf("pretune delays    satellite profile enabled\n");
    }
    rc = xit_tune_params_conv_delays(
        &dev, XIT_BAND_ISDBS, &params,
        (o->tune_conv_bs != 0) ? XIT_TUNE_CONV_BS : XIT_TUNE_CONV_OFF,
        (o->pretune_delays != 0) ? XIT_PRETUNE_DELAYS_ON
                                 : XIT_PRETUNE_DELAYS_OFF);
    if (rc != XIT_OK) {
        (void)fprintf(stderr, "tune failed: %s\n", xit_status_name(rc));
        xit_device_fini(&dev);
        xit_libusb_shutdown(&backend);
        return 0;
    }
    (void)printf("tune              complete, postamble sent\n");

    /* SATPROBE2: every iteration sends the full five-frame cycle. The arm's
     * satellite selector comes from the tune's last_tune_band, so it is 00 a0. */
    (void)printf("polling           elapsed_ms, 3-byte read (full cycle each "
                 "iteration)\n");
    t0 = xit_posix_now_ms();
    for (;;) {
        int rc3;
        int have3;

        elapsed = (uint32_t)(xit_posix_now_ms() - t0);
        if (elapsed >= o->timeout_ms) {
            break;
        }
        rc3 = xit_lock_poll_cycle_n(&dev, three, 3u);
        have3 = (rc3 == XIT_OK) ? 1 : 0;
        if (have3 != 0) {
            (void)memcpy(last_three, three, sizeof(last_three));
            have_last = 1;
            if (three[2] >= SATPROBE_THRESHOLD && have_first == 0) {
                have_first = 1;
                first_ms = elapsed;
            }
        }
        log_poll3(elapsed, three, have3, rc3);
        polls++;

        if (have_first != 0) {
            (void)printf("window            byte2 reached threshold at "
                         "%" PRIu32 " ms; ending the 3-byte poll window\n",
                         first_ms);
            (void)fflush(stdout);
            break;
        }

        if (o->poll_ms != 0u) {
            uint32_t now = (uint32_t)(xit_posix_now_ms() - t0);

            if (now >= o->timeout_ms) {
                break;
            }
            if (o->poll_ms < o->timeout_ms - now) {
                xit_posix_sleep_ms(o->poll_ms);
            } else {
                xit_posix_sleep_ms(o->timeout_ms - now);
            }
        }
    }

    if (have_first != 0) {
        (void)printf("summary: first byte2 >= 0x%02X at %" PRIu32
                     " ms; last 3-byte %02X %02X %02X (%" PRIu32 " polls)\n",
                     (unsigned)SATPROBE_THRESHOLD, first_ms,
                     (unsigned)last_three[0], (unsigned)last_three[1],
                     (unsigned)last_three[2], polls);
    } else if (have_last != 0) {
        (void)printf("summary: first byte2 >= 0x%02X never; last 3-byte "
                     "%02X %02X %02X (%" PRIu32 " polls)\n",
                     (unsigned)SATPROBE_THRESHOLD, (unsigned)last_three[0],
                     (unsigned)last_three[1], (unsigned)last_three[2], polls);
    } else {
        (void)printf("summary: first byte2 >= 0x%02X never; last 3-byte none "
                     "(%" PRIu32 " polls)\n",
                     (unsigned)SATPROBE_THRESHOLD, polls);
    }
    (void)fflush(stdout);

    if (have_first != 0) {
        run_stream_phase(&dev, &backend, first_ms);
    }

    post_loop_one_byte(&dev);

    (void)printf("done              exit 0 (the log is the data)\n");
    (void)fflush(stdout);

    xit_device_fini(&dev);
    xit_libusb_shutdown(&backend);
    return 0;
#else
    (void)o;
    (void)fprintf(stderr,
                  "--real needs the Linux libusb backend, which was not built:\n"
                  "  install libusb-1.0-0-dev and reconfigure.\n");
    return 0;
#endif
}

int main(int argc, char **argv)
{
    struct satprobe_options options;
    int parsed;

    parsed = parse_options(argc, argv, &options);
    if (parsed < 0) {
        return 0;
    }
    if (parsed == 0) {
        usage(stderr);
        return 2;
    }
    return run_satprobe(&options);
}
