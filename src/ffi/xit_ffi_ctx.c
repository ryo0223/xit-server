/* xit_ffi_ctx.c - the core-facing translation unit of the Step 2 C ABI layer.
 *
 * This file owns everything the ABI promises:
 *   - allocation and lifetime of struct xit_ctx (heap, opaque to the ABI);
 *   - the single owner thread ("the actor") that is the ONLY thread touching
 *     the core device/stream objects and libusb (PLAN-STEP2.md section 4.6);
 *   - the C-owned packet ring (xit_ffi_ring.c) fed by the core sink;
 *   - the job queue that carries every command to the owner thread, and the
 *     tune job's own session-open replay (CCP-15: the real device refuses a
 *     tune with no session behind it, while job_init stays exactly the
 *     408-command captured replay);
 *   - the per-context tune history that selects the CCP-20 warm same-band
 *     retune composition (cleared by init and by every device (re)open);
 *   - fake-backend pacing and fixture configuration carried by `path`
 *     (PLAN-STEP2.md section 4.7) and the XIT_FFI_RING_BYTES override;
 *   - error and cancellation mapping (PLAN-STEP2.md section 4.5).
 *
 * It includes the core headers and "xit_ffi_internal.h"; it never includes
 * "xit_ffi.h". That split is what keeps the four colliding names apart
 * (REPORT-STEP1.md D6) and is checked mechanically by gate S2.
 *
 * The TS bytes this file reads are passed through unmodified to the ring and
 * fed to xit/xit_psi.h for the scan's post-lock capture and the running
 * stream's live PSI/EIT view (PAT/PMT/SDT/EIT). It never opens sockets or
 * installs a log hook. The FFI never calls xit_log_set(): a C hook wired to
 * Rust would be exactly the callback this ABI forbids (the ABI RULES at the
 * top of xit_ffi.h).
 */
#define _POSIX_C_SOURCE 200809L

#include "xit_ffi_internal.h"
#include "xit_ffi_ring.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "xit/xit_card.h"
#include "xit/xit_config.h"
#include "xit/xit_device.h"
#include "xit/xit_pretune_delay.h"
#include "xit/xit_psi.h"
#include "xit/xit_replay.h"
#include "xit/xit_scan.h"
#include "xit/xit_stream.h"
#include "xit/xit_tune.h"
#include "xit/xit_tune_retune.h"
#include "xit/xit_tune_tsid.h"

#include "xit_fake.h"

#if defined(XIT_HAVE_LIBUSB)
#include "xit_libusb.h"
#endif

/* [GHOSTDEDUP] 256 KiB -> 1 MiB. The capture job keeps a full PSI collector
 * (its 96-service result plus the section buffers) on this thread's stack, and
 * a scan of a network-wide SDT needs that many services to lose no mention to
 * a fixed array; 256 KiB no longer fits. */
#define XIT_FFI_OWNER_STACK_BYTES (1024u * 1024u)
/* [FIX2D] One stop slice. A stop that cannot quiesce within one slice is
 * retried inside the same ABI call (up to XIT_FFI_STOP_TOTAL_MS) and, if the
 * whole budget is spent, by the owner loop, which keeps driving the backend's
 * event loop so a cancelled transfer is always reaped. The old single 2 s call
 * left the core stream started on a timeout while the owner stopped pumping,
 * which orphaned the in-flight URBs for good. */
#define XIT_FFI_STOP_TIMEOUT_MS 300u
/* [FIX2D] The whole stop budget inside one xit_stream_stop() call: under the
 * server's 1 s stop target and well inside its 5 s job bound. */
#define XIT_FFI_STOP_TOTAL_MS 900u
/* [FIX2D] The draining retry slice the owner loop uses after a stop that spent
 * the whole budget. */
#define XIT_FFI_STOP_RETRY_MS 50u
#define XIT_FFI_IDLE_WAIT_MS 100u
#define XIT_FFI_PUMP_SLICE_MS 10u
#define XIT_FFI_ERR_MAX 256u

/* The fake backend's transfer buffer. 153,408 = 816 x 188 is the captured
 * nominal device buffer (xit_config.h XIT_STREAM_NOMINAL_URB). */
#define XIT_FFI_FAKE_BUF_MAX ((size_t)XIT_STREAM_NOMINAL_URB)
#define XIT_FFI_FAKE_DEFAULT_SIZE 16384u
#define XIT_FFI_FAKE_DEFAULT_BPS 3700000u
#define XIT_FFI_FAKE_LOCK_MARKER 0x03u

/* [FIX4] The scan's per-channel composition. The settle is the vendor's
 * 51.1-52.1 ms gap (the same value the runner and the tune job use); the
 * acquisition window and cadence are the runner scan's, now shared through
 * xit/xit_scan.h. */
#define XIT_FFI_SCAN_SETTLE_MS 55u
/* [FIX4] Fixture bounds. scanms is a fake-only pause; keeping it under the
 * scan-channel job timeout (6 s) means a slow offline scan still answers before
 * the FFI's own backstop fires. The lock pattern has one byte per channel at
 * most in the tests; 8 entries is enough to script a mixture and to prove the
 * pattern cycles. */
#define XIT_FFI_SCAN_DELAY_MAX_MS 3000u
/* [FIX5] Raised from 8: the satellite plan tests script a 12-entry mix. */
#define XIT_FFI_LOCK_PAT_MAX 16u

enum xit_ffi_backend {
    XIT_FFI_BACKEND_FAKE = 0,
    XIT_FFI_BACKEND_LIBUSB = 1
};

enum xit_ffi_job_kind {
    XIT_FFI_JOB_INIT = 0,
    XIT_FFI_JOB_TUNE = 1,
    XIT_FFI_JOB_LOCK = 2,
    XIT_FFI_JOB_STREAM_START = 3,
    XIT_FFI_JOB_STREAM_STOP = 4,
    XIT_FFI_JOB_CARD_READ = 5,
    XIT_FFI_JOB_CARD_WRITE = 6,
    XIT_FFI_JOB_SCAN_BEGIN = 7,
    XIT_FFI_JOB_SCAN_CHANNEL = 8,
    XIT_FFI_JOB_SCAN_CAPTURE = 9,
    XIT_FFI_JOB_LIVE_SERVICES = 10,
    /* [EPG] The live schedule drain. */
    XIT_FFI_JOB_LIVE_GUIDE = 11
};

/* One command. Allocated on the caller's stack; the owner thread fills in the
 * result and sets `done` under ctx->lock. The caller's stack frame outlives the
 * wait because submit_job() does not return before `done`. */
struct xit_ffi_job {
    int kind;
    int status;
    int done;
    struct xit_ffi_job *next;

    /* [FIX2D] 1 for a stop: it goes to the head of the queue so a queued
     * command cannot delay the one job that must always be served. */
    int priority;
    /* [FIX2D] 1 while the owner is executing this job. Set under ctx->lock when
     * the job is dequeued, so a waiting caller can tell "still queued" (safe to
     * unlink and abandon) from "already running" (its buffers are in use). */
    int running;

    int exact_replay;
    int band;
    uint64_t freq_hz;
    uint32_t urb_count;
    uint32_t urb_size;
    uint8_t *buf;
    size_t cap;
    size_t n;
    const uint8_t *wbuf;
    size_t wlen;
    uint8_t byte_out;
    /* [FIX8] The lock job's raw acquisition page: 3 bytes for an ISDB-S tune,
     * 1 for ISDB-T (page_len says which). */
    uint8_t page[3];
    uint32_t page_len;

    /* [FIX4] The scan channel job: the requested physical channel and the
     * core composition's row. The owner fills scan_row; the caller copies it
     * out after the job completes.
     * [FIX5] `target`/`index` select a plan entry; the FIX4 channel call leaves
     * target 0 and sets `channel`. */
    uint32_t channel;
    uint32_t target;
    uint32_t index;
    struct xit_scan_result scan_row;

    /* [FIX5] The service-capture job: caller-owned fixed-size records, filled
     * by the owner thread while the caller waits. */
    void *services;
    uint32_t services_cap;
    uint32_t service_count;
    uint32_t tsid;
    uint32_t have_tsid;
    uint32_t elapsed_ms;
    /* [LATCHFIX] The live PAT programme loop: caller-owned fixed records,
     * filled by the owner thread in the same live-PSI job. */
    void *programs;
    uint32_t programs_cap;
    uint32_t program_count;
    /* [EPG] Caller-owned guide-event array and its collector statistics.
     * `since`/`last_seq` implement the live drain cursor. */
    void *events;
    uint32_t events_cap;
    uint32_t event_count;
    uint32_t event_seen;
    uint32_t since;
    uint32_t last_seq;
};

/* [FIX2D] The published stream counters. The owner thread is their only
 * writer; xit_stream_stats() copies this snapshot under stats_lock for a few
 * instructions, so a stats read can never block behind a device call (it used
 * to take the same lock the owner held across a whole pump slice or stop). */
struct xit_ffi_stats {
    uint64_t buffers;
    uint64_t bytes;
    uint64_t fixed;
    uint64_t bad;
    uint64_t dropped;
};

struct xit_ffi_fake_opts {
    uint64_t buffers; /* 0 = unlimited */
    uint32_t size;
    uint32_t bps; /* 0 = unlimited (no pacing) */
    uint32_t stop_failures; /* [FIX2D] fixture: fail the next N stops */
    int size_set;
    /* [FIX4] Scan fixtures, fake backend only: a per-channel pause, a
     * one-shot channel failure, and the lock byte cycle the scan uses. */
    uint32_t scan_ms;
    uint32_t scan_fail_at;
    uint8_t lock_pat[XIT_FFI_LOCK_PAT_MAX];
    size_t lock_pat_len;
    /* [FIX5] Service-discovery fixture: a generated PSI multiplex. */
    uint8_t psi;
    /* [TRANSFORM-DEBUG3] The PSI multiplex delivered as a raw byte image that
     * starts `psi_phase` bytes into it, so the first buffer begins mid-packet
     * exactly like a USB transfer boundary. 0 keeps the aligned shape. */
    size_t psi_phase;
    int psi_phase_set;
    /* [TRANSFORM-DEBUG5] Fixture: force the first delivered byte to 0x17 even
     * at a mid-packet phase (a lone sync that is not a grid). */
    uint8_t psi_force17;
    /* [GUIDE-RING] Fake-only: seed N unique schedule events + repeat + 0x58
     * extended-only copy for full-cycle FFI ring testing. */
    uint32_t psi_guide;
};

/* [EPG] The FFI mirror (struct xit_ffi_guide_event) must keep this exact
 * layout: the impl layer casts the caller's array to xit_psi_event. 24 bytes
 * of fixed header (including the SI identity and version) + 96 + 256 + 512
 * bytes of text. */
_Static_assert(sizeof(struct xit_psi_event) == 888u,
               "xit_psi_event layout changed; update xit_ffi_guide_event");

struct xit_ctx {
    pthread_mutex_t lock;       /* job queue, shutdown, owner wakeups */
    pthread_cond_t cond;        /* job posted/done, shutdown, pacing */
    pthread_t thread;
    int lock_inited;
    int stats_inited;
    int cond_inited;
    int thread_started;
    int shutdown;

    int open_done;
    int open_status;
    char err[XIT_FFI_ERR_MAX];

    struct xit_ffi_job *head;
    struct xit_ffi_job *tail;

    struct xit_ffi_ring ring;
    int ring_inited;

    /* Guards the published counter snapshot only. It is never held across a
     * device call, so xit_stream_stats() cannot be blocked by the pump or by a
     * stop. [FIX2D] */
    pthread_mutex_t stats_lock;

    /* [FIX2D] The snapshot xit_stream_stats() reads, written by the owner. */
    struct xit_ffi_stats stats;

    enum xit_ffi_backend backend;
    struct xit_device dev;
    struct xit_stream stream;
    int streaming; /* written by the owner thread only */
    /* [FIX2D] 1 after a stop that spent its whole budget without quiescing: the
     * core stream is still started, so the owner keeps driving the backend's
     * event loop and retries the stop instead of orphaning the in-flight
     * transfers. Cleared by the first retry that succeeds. Written by the owner
     * thread only. */
    int draining;
    /* [CCP-15] 1 once the tune job's session-open replay has completed for the
     * current device session. Written by the owner thread only (init and tune
     * are jobs on it, so no lock is needed), cleared by job_init and by every
     * device (re)open: both reset the device and any earlier session is gone. */
    int session_open;
    /* [CCP-20] Tune history of the current device session: how many tunes have
     * completed since init/open and the band of the last one. Cleared by
     * job_init and by every device (re)open, exactly like session_open, because
     * both reset the device and the warm-retune rule must start from cold.
     * Written by the owner thread only (init and tune are jobs on it). job_tune
     * hands it to xit_tune_params_conv_delays_history(), which selects the
     * vendor's warm same-band retune composition and records completed tunes. */
    struct xit_tune_history tune_history;

    struct xit_fake fake;
    struct xit_fake_stream fake_stream;
    uint8_t *fake_buf;
    size_t fake_buf_cap;
    uint32_t fake_size;
    uint32_t fake_bps;
    uint64_t fake_buffers;   /* configured total; 0 = unlimited */
    /* [FIX2D] Test fixture: the stop failures the fake stream starts with. */
    uint32_t fake_stop_failures;
    uint64_t fake_remaining; /* buffers left in the current run */
    uint64_t fake_next_ns;   /* monotonic deadline for the next buffer */
    int fake_size_set;       /* `size=` was present in the fake path */

    /* [FIX4] The scan session and its fixtures. scan_started is set by a
     * successful scan begin and cleared by init/open (a new device session has
     * no prepared scan). scan_calls counts channel jobs since the begin, for
     * the `scanfail` fixture; scan_pat_pos cycles the `lockpat` bytes. All are
     * written by the owner thread only. */
    int scan_started;
    uint32_t scan_calls;
    uint32_t scan_pat_pos;
    uint32_t scan_delay_ms;
    uint32_t scan_fail_at;
    uint8_t lock_pat[XIT_FFI_LOCK_PAT_MAX];
    size_t lock_pat_len;
    /* [FIX5] The prepared target and the last entry's lock verdict. The
     * capture job refuses to run unless the last entry locked. */
    uint8_t scan_target;
    uint8_t scan_last_locked;
    uint32_t scan_last_index;
    /* [FIX5] Fake-only `psimux=1`: the capture job makes the fake stream emit
     * a generated PAT/PMT/SDT/EIT multiplex. */
    uint8_t fake_psi;
    /* [TRANSFORM-DEBUG3] Fake-only `psiphase=<0..187>`: deliver that multiplex
     * as a raw image starting mid-packet. */
    size_t fake_psi_phase;
    int fake_psi_phase_set;
    /* [TRANSFORM-DEBUG5] Fake-only `psiforce17=1`: the first delivered byte is
     * 0x17 even though the transfer starts mid-packet. */
    uint8_t fake_psi_force17;
    /* [GUIDE-RING] Fake-only: seed N unique schedule events + repeat + 0x58. */
    uint32_t fake_psi_guide;
    int fake_psi_guide_fed;
    /* [FIX5] The live PSI collector fed by ffi_sink while a stream runs: the
     * server's zero-tuner now/next view. Written and read on the owner thread
     * only (the sink runs inside a pump, the query is a job). */
    struct xit_psi live_psi;
    uint8_t live_eit;
    /* [EPG] The live schedule-event ring. One entry per (service,event,start)
     * the running stream has carried; the sequence lets the server drain only
     * new/changed entries once a second. 1024 slots x 888 bytes = 888 KiB,
     * heap-allocated with the context. Reset at every stream start with the
     * live PSI view. */
    struct xit_psi_event live_events[XIT_FFI_LIVE_GUIDE_CAP];
    struct xit_psi_event_table live_table;

#if defined(XIT_HAVE_LIBUSB)
    struct xit_libusb usb;
#endif
};

/* Forward declarations: the owner-thread helpers refer to each other. */
static void *owner_main(void *arg);
static void owner_loop(struct xit_ctx *ctx);
static void owner_teardown(struct xit_ctx *ctx);
static int owner_stop_stream(struct xit_ctx *ctx);

/* --- small helpers -------------------------------------------------------- */

/* [CCP-20] No completed tune in a fresh device session: the next tune is cold.
 * Kept next to session_open's resets, which have the same lifetime.
 * [CCP-24] A new session also has not run the live card conversation, so the
 * once-per-session flag starts clear and the next terrestrial tune selects
 * LIVE_TERR again. */
static void tune_history_reset(struct xit_ctx *ctx)
{
    ctx->tune_history.completed = 0u;
    ctx->tune_history.last_band = 0u;
    ctx->tune_history.last_band_valid = 0u;
    ctx->tune_history.terr_conv_done = 0u;
}

static void copy_err(char *dst, size_t cap, const char *text)
{
    if (dst == NULL || cap == 0u) {
        return;
    }
    (void)snprintf(dst, cap, "%s", (text != NULL) ? text : "");
}

static void set_err(struct xit_ctx *ctx, const char *fmt, ...)
{
    va_list ap;

    if (ctx == NULL) {
        return;
    }
    va_start(ap, fmt);
    (void)vsnprintf(ctx->err, sizeof(ctx->err), fmt, ap);
    va_end(ap);
}

static void set_status_err(struct xit_ctx *ctx, const char *what, int status)
{
    set_err(ctx, "%s: %s", what, xit_status_name(status));
}

static void clear_err(struct xit_ctx *ctx)
{
    if (ctx != NULL) {
        ctx->err[0] = '\0';
    }
}

static uint64_t mono_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static struct timespec ctx_deadline(uint64_t deadline_ns)
{
    struct timespec ts;

    /* The argument is already a CLOCK_MONOTONIC value (mono_ns), and every
     * context condition variable is created on CLOCK_MONOTONIC, so the absolute
     * deadline can be handed to pthread_cond_timedwait unchanged. There is no
     * wall-clock conversion left to do and no overflow-prone add: the split
     * below keeps tv_nsec in [0, 1e9), which is the only invariant pthread
     * needs, for every deadline a real uptime clock can produce. */
    ts.tv_sec = (time_t)(deadline_ns / 1000000000ull);
    ts.tv_nsec = (long)(deadline_ns % 1000000000ull);
    return ts;
}

static int ctx_sync_init(struct xit_ctx *ctx)
{
    pthread_condattr_t attr;

    if (pthread_mutex_init(&ctx->lock, NULL) != 0) {
        return 0;
    }
    ctx->lock_inited = 1;
    if (pthread_mutex_init(&ctx->stats_lock, NULL) != 0) {
        return 0;
    }
    ctx->stats_inited = 1;
    /* G2: ctx->cond carries every owner-thread deadline, so it must run on the
     * monotonic clock; ctx_deadline() then hands it a monotonic absolute time
     * and a wall-clock step cannot perturb an idle wait or a pacing wait. */
    if (pthread_condattr_init(&attr) != 0) {
        return 0;
    }
    if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) != 0) {
        (void)pthread_condattr_destroy(&attr);
        return 0;
    }
    if (pthread_cond_init(&ctx->cond, &attr) != 0) {
        (void)pthread_condattr_destroy(&attr);
        return 0;
    }
    (void)pthread_condattr_destroy(&attr);
    ctx->cond_inited = 1;
    return 1;
}

static void ctx_sync_fini(struct xit_ctx *ctx)
{
    if (ctx->cond_inited != 0) {
        (void)pthread_cond_destroy(&ctx->cond);
        ctx->cond_inited = 0;
    }
    if (ctx->stats_inited != 0) {
        (void)pthread_mutex_destroy(&ctx->stats_lock);
        ctx->stats_inited = 0;
    }
    if (ctx->lock_inited != 0) {
        (void)pthread_mutex_destroy(&ctx->lock);
        ctx->lock_inited = 0;
    }
}

static size_t ring_capacity_from_env(void)
{
    const char *text = getenv(XIT_FFI_RING_ENV_BYTES);
    unsigned long long value;
    char *end = NULL;

    if (text == NULL || *text == '\0') {
        return (size_t)XIT_FFI_RING_DEFAULT_BYTES;
    }
    value = strtoull(text, &end, 10);
    if (end == text || (end != NULL && *end != '\0')) {
        return (size_t)XIT_FFI_RING_DEFAULT_BYTES;
    }
    if (value < 188ull) {
        value = 188ull;
    }
    if (value > (unsigned long long)XIT_FFI_RING_MAX_BYTES) {
        value = (unsigned long long)XIT_FFI_RING_MAX_BYTES;
    }
    value -= value % 188ull;
    return (size_t)value;
}

static int key_equals(const char *key, size_t key_len, const char *want)
{
    size_t i;

    if (strlen(want) != key_len) {
        return 0;
    }
    for (i = 0u; i < key_len; i++) {
        if (key[i] != want[i]) {
            return 0;
        }
    }
    return 1;
}

/* [FIX4] `lockpat=3.16.3`: up to XIT_FFI_LOCK_PAT_MAX decimal or 0x-prefixed
 * bytes separated by dots. The value is a per-channel script, not a number, so
 * it is parsed before the numeric path. */
static int parse_lock_pattern(const char *value, const char *value_end,
                              struct xit_ffi_fake_opts *opts)
{
    const char *p = value;
    size_t count = 0u;

    if (value == value_end || value_end[-1] == '.') {
        return 0;
    }
    while (p < value_end) {
        const char *dot = p;
        char token[8];
        size_t token_len;
        unsigned long number;
        char *end = NULL;

        while (dot < value_end && *dot != '.') {
            dot++;
        }
        token_len = (size_t)(dot - p);
        if (token_len == 0u || token_len >= sizeof(token) ||
            count >= XIT_FFI_LOCK_PAT_MAX) {
            return 0;
        }
        (void)memcpy(token, p, token_len);
        token[token_len] = '\0';
        errno = 0;
        number = strtoul(token, &end, 0);
        if (end == token || *end != '\0' || errno == ERANGE || number > 0xFFul) {
            return 0;
        }
        opts->lock_pat[count] = (uint8_t)number;
        count++;
        p = (dot < value_end) ? dot + 1 : dot;
    }
    if (count == 0u) {
        return 0;
    }
    opts->lock_pat_len = count;
    return 1;
}

static int parse_fake_path(const char *path, struct xit_ffi_fake_opts *opts)
{
    const char *p;

    opts->buffers = 0u;
    opts->size = XIT_FFI_FAKE_DEFAULT_SIZE;
    opts->bps = XIT_FFI_FAKE_DEFAULT_BPS;
    opts->stop_failures = 0u;
    opts->size_set = 0;
    opts->scan_ms = 0u;
    opts->scan_fail_at = 0u;
    opts->lock_pat_len = 0u;
    opts->psi = 0u;
    opts->psi_phase = 0u;
    opts->psi_phase_set = 0;
    opts->psi_force17 = 0u;
    opts->psi_guide = 0u;
    if (path == NULL || *path == '\0') {
        return 1;
    }

    p = path;
    while (*p != '\0') {
        const char *key = p;
        const char *value;
        const char *value_end;
        size_t key_len;
        unsigned long long number;
        char *end = NULL;

        while (*p != '\0' && *p != ',' && *p != '=') {
            p++;
        }
        key_len = (size_t)(p - key);
        if (*p != '=') {
            return 0;
        }
        p++;
        if (*p == '\0') {
            return 0;
        }
        value = p;
        while (*p != '\0' && *p != ',') {
            p++;
        }
        value_end = p;
        if (key_equals(key, key_len, "lockpat")) {
            if (parse_lock_pattern(value, value_end, opts) == 0) {
                return 0;
            }
            if (*p == ',') {
                p++;
            }
            continue;
        }
        errno = 0;
        number = strtoull(value, &end, 0);
        /* CTX1-5: strtoull reports out-of-range values only through errno, so
         * clear it first and reject the path on ERANGE. Without this a huge
         * buffers= value would silently saturate to ULLONG_MAX. This applies to
         * every numeric key: buffers=, size=, bps= and the FIX4 fixtures all
         * reach the same call. */
        if (end == value || errno == ERANGE || end != value_end) {
            return 0;
        }
        if (key_equals(key, key_len, "buffers")) {
            opts->buffers = (uint64_t)number;
        } else if (key_equals(key, key_len, "size")) {
            if (number == 0ull ||
                number > (unsigned long long)XIT_FFI_FAKE_BUF_MAX) {
                return 0;
            }
            opts->size = (uint32_t)number;
            opts->size_set = 1;
        } else if (key_equals(key, key_len, "bps")) {
            if (number > 0xFFFFFFFFull) {
                return 0;
            }
            opts->bps = (uint32_t)number;
        } else if (key_equals(key, key_len, "stopfail")) {
            /* [FIX2D] Test fixture: the next N stop calls answer
             * XIT_ERR_TIMEOUT before they succeed. It is the only way to
             * exercise the bounded stop/retry path without a device that
             * refuses to confirm a cancellation. */
            if (number > 0xFFFFFFFFull) {
                return 0;
            }
            opts->stop_failures = (uint32_t)number;
        } else if (key_equals(key, key_len, "scanms")) {
            /* [FIX4] Test fixture: pause this many ms at the start of every
             * scan channel, so an HTTP client can observe a running scan. */
            if (number > (unsigned long long)XIT_FFI_SCAN_DELAY_MAX_MS) {
                return 0;
            }
            opts->scan_ms = (uint32_t)number;
        } else if (key_equals(key, key_len, "psimux")) {
            /* [FIX5] Test fixture: the fake stream emits a valid PSI
             * multiplex, so service discovery can be driven offline. */
            if (number > 1ull) {
                return 0;
            }
            opts->psi = (uint8_t)number;
        } else if (key_equals(key, key_len, "psiphase")) {
            /* [TRANSFORM-DEBUG3] Test fixture: the generated PSI multiplex is
             * delivered as a raw image starting this many bytes into it, so the
             * first buffer begins mid-packet (the bench's phase-108 shape).
             * Implies psimux=1. */
            if (number >= (unsigned long long)XIT_TS_PACKET_SIZE) {
                return 0;
            }
            opts->psi = 1;
            opts->psi_phase = (size_t)number;
            opts->psi_phase_set = 1;
        } else if (key_equals(key, key_len, "psiforce17")) {
            /* [TRANSFORM-DEBUG5] Test fixture: force the byte at the delivery
             * start to 0x17, so a mid-packet first transfer begins with a byte
             * that looks like a wire sync without being one. */
            if (number > 1ull) {
                return 0;
            }
            opts->psi = 1;
            opts->psi_force17 = (uint8_t)number;
        } else if (key_equals(key, key_len, "psiguide")) {
            /* [GUIDE-RING] Fake-only: seed N unique schedule events. */
            if (number > (unsigned long long)XIT_FFI_LIVE_GUIDE_CAP) {
                return 0;
            }
            opts->psi = 1;
            opts->psi_guide = (uint32_t)number;
        } else if (key_equals(key, key_len, "scanfail")) {
            /* [FIX4] Test fixture: fail the nth scan channel (1-based) with
             * XIT_ERR_IO, after the channels before it completed. */
            if (number > 0xFFFFFFFFull) {
                return 0;
            }
            opts->scan_fail_at = (uint32_t)number;
        } else {
            return 0;
        }
        if (*p == ',') {
            p++;
        }
    }
    return 1;
}

/* --- lifetime ------------------------------------------------------------- */

static void ctx_destroy(struct xit_ctx *ctx)
{
    int join_thread = 0;

    if (ctx == NULL) {
        return;
    }
    if (ctx->lock_inited != 0) {
        (void)pthread_mutex_lock(&ctx->lock);
        ctx->shutdown = 1;
        /* CTX1-4: read thread_started under the same lock that guards the
         * owner's exit path, so the decision to join cannot race a start. */
        join_thread = ctx->thread_started;
        if (ctx->cond_inited != 0) {
            (void)pthread_cond_broadcast(&ctx->cond);
        }
        (void)pthread_mutex_unlock(&ctx->lock);
    } else {
        /* No lock exists to read it under, and none is needed: the owner
         * thread is created only after ctx_sync_init() succeeded, so without
         * lock_inited there is no thread to join. */
        join_thread = 0;
    }
    if (join_thread != 0) {
        (void)pthread_join(ctx->thread, NULL);
        ctx->thread_started = 0;
    }
    if (ctx->ring_inited != 0) {
        xit_ffi_ring_fini(&ctx->ring);
        ctx->ring_inited = 0;
    }
    ctx_sync_fini(ctx);
    free(ctx->fake_buf);
    free(ctx);
}

/* --- owner thread: open, teardown, loop ----------------------------------- */

static int owner_open(struct xit_ctx *ctx)
{
    int rc;

    /* [CCP-15] A device (re)open starts a new device session: whatever session
     * an earlier one had opened is gone, so the tune job must run the
     * session-open replay again. (The context is calloc'd, so this states the
     * guarantee explicitly rather than repairing it.)
     * [CCP-20] The same holds for the tune history: a new device session has no
     * completed tune, so the first tune is cold again. */
    ctx->session_open = 0;
    tune_history_reset(ctx);
    /* [FIX4] A new device session has no prepared scan either. */
    ctx->scan_started = 0;
    ctx->scan_calls = 0u;
    ctx->scan_pat_pos = 0u;
    switch (ctx->backend) {
    case XIT_FFI_BACKEND_FAKE: {
        uint8_t marker = XIT_FFI_FAKE_LOCK_MARKER;

        xit_fake_init(&ctx->fake);
        xit_fake_set_auto(&ctx->fake, 1);
        xit_fake_set_payload(&ctx->fake, &marker, 1u);
        xit_fake_stream_init(&ctx->fake_stream, ctx->fake_buf,
                             ctx->fake_buf_cap);
        /* [FIX2D] The fixture is re-armed on every device (re)open, because
         * xit_fake_stream_init() clears the struct. */
        ctx->fake_stream.stop_failures = ctx->fake_stop_failures;
        rc = xit_device_init(&ctx->dev, xit_fake_transport(&ctx->fake), NULL);
        break;
    }
    case XIT_FFI_BACKEND_LIBUSB:
#if defined(XIT_HAVE_LIBUSB)
        rc = xit_libusb_init(&ctx->usb);
        if (rc == XIT_OK) {
            rc = xit_device_init(&ctx->dev, xit_libusb_cmd_transport(&ctx->usb),
                                 NULL);
        }
        break;
#else
        rc = XIT_ERR_UNSUPPORTED;
        set_err(ctx, "open: libusb backend was not built into this binary");
        break;
#endif
    default:
        rc = XIT_ERR_ARG;
        set_err(ctx, "open: unknown backend");
        break;
    }
    if (rc != XIT_OK && ctx->err[0] == '\0') {
        set_status_err(ctx, "open", rc);
    }
    return rc;
}

static void *owner_main(void *arg)
{
    struct xit_ctx *ctx = (struct xit_ctx *)arg;
    int rc = owner_open(ctx);

    (void)pthread_mutex_lock(&ctx->lock);
    ctx->open_status = rc;
    ctx->open_done = 1;
    (void)pthread_cond_broadcast(&ctx->cond);
    (void)pthread_mutex_unlock(&ctx->lock);

    if (rc == XIT_OK) {
        owner_loop(ctx);
    }
    owner_teardown(ctx);
    return NULL;
}

static void sleep_ms(uint32_t ms)
{
    struct timespec req;
    struct timespec rem;

    req.tv_sec = (time_t)(ms / 1000u);
    req.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&req, &rem) != 0 && errno == EINTR) {
        req = rem;
    }
}

static void owner_publish_stats(struct xit_ctx *ctx)
{
    struct xit_ffi_stats snapshot;
    uint64_t dropped = 0u;

    snapshot.buffers = (uint64_t)ctx->stream.buffers;
    snapshot.bytes = ctx->stream.bytes;
    snapshot.fixed = ctx->stream.fixed;
    snapshot.bad = ctx->stream.bad_markers;
    xit_ffi_ring_stats(&ctx->ring, NULL, NULL, NULL, NULL, &dropped, NULL);
    snapshot.dropped = dropped;
    (void)pthread_mutex_lock(&ctx->stats_lock);
    ctx->stats = snapshot;
    (void)pthread_mutex_unlock(&ctx->stats_lock);
}

static void owner_teardown(struct xit_ctx *ctx)
{
    if (ctx->streaming != 0 || ctx->draining != 0) {
        (void)owner_stop_stream(ctx);
    }
    /* [FIX2D] A stream that still refuses to quiesce must not be zeroed
     * underneath a live callback, but the process is leaving: stop retrying so
     * shutdown cannot spin here forever (the pre-FIX2D xit_stream_destroy()
     * loop is unbounded by design). */
    if (ctx->stream.started == 0u) {
        xit_stream_destroy(&ctx->stream);
    }
    owner_publish_stats(ctx);
    xit_device_fini(&ctx->dev);
#if defined(XIT_HAVE_LIBUSB)
    if (ctx->backend == XIT_FFI_BACKEND_LIBUSB) {
        xit_libusb_shutdown(&ctx->usb);
    }
#endif
}

static int owner_stop_stream(struct xit_ctx *ctx)
{
    uint64_t deadline_ns =
        mono_ns() + (uint64_t)XIT_FFI_STOP_TOTAL_MS * 1000000ull;
    int rc;

    ctx->live_eit = 0u;

    /* [FIX2D] Bounded, retried stop. A backend that cannot quiesce within one
     * slice is retried until the whole budget is spent; every slice drives the
     * backend's own event loop, so a cancelled transfer is reaped here instead
     * of being orphaned. The old single 2 s call returned on the first timeout
     * and cleared `streaming`, after which nothing pumped libusb again: the
     * ring starved, a restart answered XIT_ERR_BUSY and xit_stream_destroy()
     * spun forever at shutdown. */
    for (;;) {
        rc = xit_stream_stop(&ctx->stream, XIT_FFI_STOP_TIMEOUT_MS);
        if (rc == XIT_OK || mono_ns() >= deadline_ns) {
            break;
        }
        /* A backend that refuses instantly must not turn the retry into a busy
         * spin; 5 ms keeps a 900 ms budget at ~180 attempts. */
        sleep_ms(5u);
    }
    owner_publish_stats(ctx);
    /* G1 policy: a wedged context is strictly worse than a stopped ring over a
     * stream whose stop failed. Therefore the ring is stopped and streaming is
     * cleared regardless of the stop result, and the stop's status is returned
     * unchanged (callers and run_job already surface it through last_error).
     *
     * [FIX2D] The difference from G1 as written before: a failed stop now sets
     * `draining` instead of walking away. The owner loop keeps pumping and
     * retries the stop, so the core stream does reach `started == 0`, the
     * backend's transfers are freed, and a later start is not refused with
     * XIT_ERR_BUSY. Sink writes into a stopped ring stay safe: the ring counts
     * them (started stays 1 until the next ring start) and
     * xit_ffi_ring_start() resets the counters, so nothing is lost silently.
     *
     * There is deliberately no `streaming == 0` early return: stop while not
     * streaming must keep calling the core and return whatever it says. */
    ctx->streaming = 0;
    xit_ffi_ring_stop(&ctx->ring);
    ctx->draining = (rc == XIT_OK) ? 0 : 1;
    return rc;
}

/* [TRANSFORM-DEBUG5] The ring is written here and nowhere else, so a trace of
 * the first writes names the producer side of a bench divergence. Gated by the
 * same XIT_STREAM_TRACE switch the core sink reads; off by default. */
static void ffi_trace_ring(struct xit_ctx *ctx, const uint8_t *data, size_t len)
{
    static int cached = -1;
    static unsigned traced;

    if (cached < 0) {
        const char *value = getenv("XIT_STREAM_TRACE");

        cached = (value != NULL && value[0] != '\0' &&
                  !(value[0] == '0' && value[1] == '\0'))
                     ? 1
                     : 0;
    }
    if (cached == 0 || traced >= 8u) {
        return;
    }
    traced++;
    (void)fprintf(stderr,
                  "xit-stream: ring-write producer=ffi_sink len=%lu "
                  "first4=%02x%02x%02x%02x fixed=%llu bad=%llu\n",
                  (unsigned long)len, (len > 0u) ? (unsigned)data[0] : 0u,
                  (len > 1u) ? (unsigned)data[1] : 0u,
                  (len > 2u) ? (unsigned)data[2] : 0u,
                  (len > 3u) ? (unsigned)data[3] : 0u,
                  (unsigned long long)ctx->stream.fixed,
                  (unsigned long long)ctx->stream.bad_markers);
}

/* The core sink: copy whole packets into the ring and never ask the core to
 * stop. Drop-oldest is the approved policy (PLAN-STEP2.md section 17.2); the
 * ring counts every dropped packet exactly. Runs on the owner thread inside a
 * pump/stop call. [FIX2D] It takes only the ring's own lock: the pump no longer
 * holds stats_lock, so a slow HTTP consumer can never make the sink block and
 * the counters are published separately by owner_publish_stats(). */
static int ffi_sink(void *arg, uint8_t *data, size_t len, uint32_t flags)
{
    struct xit_ctx *ctx = (struct xit_ctx *)arg;

    (void)flags; /* the core owns this namespace (xit_stream.h) */
    ffi_trace_ring(ctx, data, len);
    if (ctx->live_eit != 0u) {
        xit_psi_feed(&ctx->live_psi, data, len);
    }
    (void)xit_ffi_ring_write(&ctx->ring, data, len);
    return XIT_SINK_OK;
}

/* --- jobs ---------------------------------------------------------------- */

static const char *job_name(int kind)
{
    switch (kind) {
    case XIT_FFI_JOB_INIT:
        return "init";
    case XIT_FFI_JOB_TUNE:
        return "tune";
    case XIT_FFI_JOB_LOCK:
        return "lock";
    case XIT_FFI_JOB_STREAM_START:
        return "stream start";
    case XIT_FFI_JOB_STREAM_STOP:
        return "stream stop";
    case XIT_FFI_JOB_CARD_READ:
        return "card read";
    case XIT_FFI_JOB_CARD_WRITE:
        return "card write";
    case XIT_FFI_JOB_SCAN_BEGIN:
        return "scan begin";
    case XIT_FFI_JOB_SCAN_CHANNEL:
        return "scan channel";
    case XIT_FFI_JOB_SCAN_CAPTURE:
        return "scan capture";
    case XIT_FFI_JOB_LIVE_SERVICES:
        return "live services";
    default:
        return "operation";
    }
}

static int job_init(struct xit_ctx *ctx, struct xit_ffi_job *job)
{
    struct xit_replay_policy policy;

    /* [CCP-15] A re-init resets the device, so any earlier session is gone: the
     * next tune replays the session-open. Cleared before the replay because a
     * failed init leaves the device in an unknown state too.
     * [CCP-20] A re-init also ends the tune history: the first tune after it is
     * cold, whatever this context completed before. */
    ctx->session_open = 0;
    tune_history_reset(ctx);
    /* [FIX4] A re-init ends the device session a scan begin prepared. */
    ctx->scan_started = 0;
    ctx->scan_calls = 0u;
    ctx->scan_pat_pos = 0u;
    policy.exact_seq = (uint8_t)((job->exact_replay != 0) ? 1u : 0u);
    policy.stop_on_error = 1u;
    /* The fake backend records delays instead of sleeping, so an offline init
     * replay need not honour the trace timeline; the real device does. */
    policy.use_delays =
        (uint8_t)((ctx->backend == XIT_FFI_BACKEND_LIBUSB &&
                   job->exact_replay != 0)
                      ? 1u
                      : 0u);
    return xit_replay_init(&ctx->dev, &policy);
}

/* [CCP-15] The session-open the tune job owns, run once per initialisation.
 *
 * The real device refuses a tune that was not preceded by the captured 167-step
 * session-open: PI-SESSION-20261105 isolated it with the Step 1 runner (init +
 * tune with no session is refused at tune step 4 with status 0x15, the server's
 * exact failure), while init + live session-open + live tune completes. The FFI
 * job layer predates CCP-4/7/8/13/14, so no job ever replayed a session; the
 * runner composes init -> session-open -> tune and is proven on hardware. This
 * helper composes that same sequence inside the tune job, which keeps job_init
 * exactly the 408-command replay the captures define (the server API has no
 * session endpoint and gains none).
 *
 * The policy is built the way job_init builds its own: exact_seq and
 * stop_on_error set, use_delays as job_init computes it for an exact replay (so
 * the libusb backend sleeps the captured gaps and the fake records them). The
 * diagnostic/experiment bytes stay at their zero (off) defaults, exactly as a
 * fresh job_init leaves them.
 *
 * live_conv is libusb-only: CCP-14's live conversation is the real session's
 * conversation, which the runner refuses in dry runs; on the fake the startup
 * replays its captured table verbatim.
 *
 * On success the flag is set and later tunes skip the replay. On failure the
 * status is returned unchanged and the flag stays clear, so the next tune
 * retries the startup rather than tuning a device with no session. */
static int session_open_once(struct xit_ctx *ctx)
{
    struct xit_replay_policy policy;
    int rc;

    if (ctx->session_open != 0) {
        return XIT_OK;
    }
    policy.exact_seq = 1u;
    policy.stop_on_error = 1u;
    policy.use_delays =
        (uint8_t)((ctx->backend == XIT_FFI_BACKEND_LIBUSB) ? 1u : 0u);
    policy.log_responses = 0u;
    policy.startup_full_delays = 0u;
    policy.e1b_apdu = 0u;
    policy.e3_apdu_t1 = 0u;
    policy.e2x_d1_bs = 0u;
    policy.live_conv =
        (uint8_t)((ctx->backend == XIT_FFI_BACKEND_LIBUSB) ? 1u : 0u);
    rc = xit_replay_startup(&ctx->dev, &policy);
    if (rc != XIT_OK) {
        return rc;
    }
    ctx->session_open = 1;
    return XIT_OK;
}

/* [CCP-15] The tune, composed exactly as the Step 1 runner's real path composes
 * it after a completed session-open:
 *   - skip_preamble: the session-open just replayed (or had already replayed)
 *     the CCP-2 preamble at startup steps 115-121, so the tune must not repeat
 *     the seven band-select writes; the runner sets the same flag from its
 *     session state, which also removes the explicit xit_band_select() this job
 *     used to emit before the tune;
 *   - conv: on libusb, the CCP-13 live conversation for a terrestrial tune only
 *     until this device session has already run it, then XIT_TUNE_CONV_OFF
 *     ([CCP-24], see the selection site); XIT_TUNE_CONV_OFF for satellite
 *     ([CCP-23]: the satellite band takes the composition proven on hardware,
 *     see the selection site); XIT_TUNE_CONV_OFF for both bands on the fake (the
 *     live forms are real-only: they drive live card counters, which is the
 *     runner's own real/dry split);
 *   - delays: the CCP-8 per-band pre-tune pacing always on (the device refuses
 *     the tune without it). The band selects the profile inside the core; on
 *     the fake a per-step delay is recorded, not slept, as with the init
 *     policy.
 * [CCP-20] The composition is the CCP-15 cold tune for the first tune of a
 * device session and the vendor's warm same-band terrestrial retune for a later
 * same-band terrestrial tune (BRIEF-CCP20). The decision is made below the
 * frozen ABI: this job keeps one struct xit_tune_history on the context
 * (cleared by job_init and by owner_open) and hands it to
 * xit_tune_params_conv_delays_history(), which selects and records. The warm
 * path ignores `conv` on purpose: the vendor's fast retune carries no card
 * conversation, so LIVE_TERR must not insert one. Satellite and cross-band
 * retunes stay on the cold composition (CCP-20 scope fence).
 * [CCP-24] The scope fence still holds for a cross-band return, but only for
 * the COMPOSITION: it stays cold, while its CONVERSATION is selected by session
 * state. F3b (CCP-19 A2) proves the live card conversation completes once per
 * device session; a terr -> sat -> terr return is cold (last_band is ISDBS) and
 * used to attempt the conversation a second time, stall and pay the ~13 s
 * recovery on the server's 10 s budget (BENCH-X390-20261107). It now passes
 * XIT_TUNE_CONV_OFF once history.terr_conv_done records the first cold
 * terrestrial LIVE tune. Delays stay ON and no frame of the cold composition
 * changes: only whether the conversation block is inserted changes.
 * The band argument is rejected before the session-open: an invalid band is a
 * caller error and must not put device traffic on the wire; the frequency is
 * validated inside the tune call, after the session, as the composition above
 * requires. */
static int job_tune(struct xit_ctx *ctx, struct xit_ffi_job *job)
{
    struct xit_tune_params params;
    enum xit_band band;
    enum xit_tune_conv conv;
    int rc;

    if (job->band == (int)XIT_BAND_ISDBT) {
        band = XIT_BAND_ISDBT;
    } else if (job->band == (int)XIT_BAND_ISDBS) {
        band = XIT_BAND_ISDBS;
    } else {
        return XIT_ERR_ARG;
    }

    rc = session_open_once(ctx);
    if (rc != XIT_OK) {
        return rc;
    }

    params.freq_hz = job->freq_hz;
    params.skip_preamble = 1u;
    /* [CCP-23] Satellite tunes take the conversation-OFF composition. The only
     * satellite composition proven on hardware (CCP-9/CCP-10, 198/198 frames)
     * ran with no in-tune conversation, while the forced live BS conversation
     * (CCP-13) is where F3c stalls - AUDIT-CCP22 section 5.1: the round-A 0x4956
     * fill gate, counter stuck at 1. Terrestrial keeps the live conversation;
     * delays stay ON; the live session-open above is unchanged.
     *
     * [CCP-24] Terrestrial selects the conversation by SESSION STATE, not by the
     * band alone. F3b (CCP-19 A2, BRIEF-CCP24) proves the live card conversation
     * completes ONCE per device session: a second attempt stalls at the XDATA
     * 0x4956 fill gate and pays the ~13 s CCP-21 recovery, which overruns the
     * server's 10 s job budget. The core sets history.terr_conv_done only when
     * a COLD terrestrial tune with LIVE_TERR completed, and tune_history_reset
     * clears it with the rest of the history, so the first cold terrestrial tune
     * runs the conversation and every later terrestrial tune in the session -
     * including a cold cross-band return such as terr -> sat -> terr - composes
     * with XIT_TUNE_CONV_OFF. The cold composition is otherwise unchanged
     * (delays ON); only the conversation block is omitted. */
    conv = (ctx->backend == XIT_FFI_BACKEND_LIBUSB)
               ? ((band == XIT_BAND_ISDBS)
                      ? XIT_TUNE_CONV_OFF
                      : ((ctx->tune_history.terr_conv_done != 0u)
                             ? XIT_TUNE_CONV_OFF
                             : XIT_TUNE_CONV_LIVE_TERR))
               : XIT_TUNE_CONV_OFF;
    /* [FIX2B] The vendor's 51.1-52.1 ms settle between the 18-byte tune write
     * and the postamble, applied by the core's cold and warm terrestrial bodies.
     * It is a timing setting, not a frame: the composition is unchanged. The
     * runner applies the same default (XIT_TUNE_POSTAMBLE_SETTLE_MS), so the
     * server and the runner issue the tune with the same inter-frame gap. */
    (void)xit_tune_set_postamble_delay_ms(&ctx->dev,
                                          XIT_TUNE_POSTAMBLE_SETTLE_MS);
    return xit_tune_params_conv_delays_history(&ctx->dev, band, &params, conv,
                                               XIT_PRETUNE_DELAYS_ON,
                                               &ctx->tune_history);
}

/* [FIX8] The fake backend's 0x03c8 payload for the band of the last tune: one
 * byte for terrestrial (unchanged) and the vendor's three-byte page for
 * satellite, with 0x03 widened to the live signature 35 00 7c and anything
 * else to the acquiring page 31 00 03. Fixture shaping only. */
static void fake_set_lock_payload_mode(struct xit_ctx *ctx, uint8_t marker,
                                       int satellite)
{
    xit_fake_set_payload(&ctx->fake, &marker, 1u);
    if (satellite != 0) {
        uint8_t page[XIT_SAT_PAGE_LEN];

        page[0] = (marker == 0x03u) ? XIT_SAT_PAGE_STATUS_LIVE
                                    : XIT_SAT_PAGE_STATUS_ACQUIRING;
        page[1] = 0x00u;
        page[2] = (marker == 0x03u) ? XIT_SAT_PAGE_LIVE_LEVEL : 0x03u;
        xit_fake_set_wide_payload(&ctx->fake, page, sizeof(page));
    } else {
        xit_fake_set_wide_payload(&ctx->fake, NULL, 0u);
    }
}

static int job_lock(struct xit_ctx *ctx, struct xit_ffi_job *job)
{
    enum xit_lock_state state = XIT_LOCKSTATE_UNKNOWN;
    uint32_t page_len = 0u;
    int rc;

    if (ctx->backend == XIT_FFI_BACKEND_FAKE) {
        fake_set_lock_payload_mode(
            ctx, XIT_FFI_FAKE_LOCK_MARKER,
            (ctx->dev.last_tune_band == (uint8_t)XIT_BAND_ISDBS) ? 1 : 0);
    }
    /* [FIX2B] One ABI lock call is one acquisition poll, and the acquisition
     * poll is the vendor's five-frame unit, not the status block. The capture's
     * three post-tune episodes are 51-63 consecutive copies of that unit at
     * ~10.6 ms (RETUNE-ANALYSIS section 1.2); the 62-frame measurement block
     * (xit_lock_status_block) is sent only after the first TS data and about
     * once a second, so issuing it per acquisition poll (FIX2) was the wrong
     * composition. The server's Rust loop owns the cadence and window, exactly
     * as the runner's core helper does; only the byte leaves this job, so the
     * ABI and its Rust binding are unchanged. */
    if (ctx->dev.last_tune_band == (uint8_t)XIT_BAND_ISDBS) {
        /* [FIX8] The vendor's 3-byte satellite unit, re-armed every poll. */
        rc = xit_lock_poll_sat_page(&ctx->dev, job->page, &state);
        page_len = XIT_SAT_PAGE_LEN;
    } else {
        uint8_t raw = 0u;

        rc = xit_lock_poll_cycle_n(&ctx->dev, &raw, 1u);
        if (rc == XIT_OK) {
            state = xit_lock_state_from_byte(raw);
            job->page[0] = raw;
            page_len = 1u;
        }
    }
    if (rc == XIT_OK) {
        job->byte_out = (uint8_t)state;
        job->page_len = page_len;
    }
    return rc;
}

/* [EPG] Defined with the capture job below; the stream start arms the live
 * ring before that definition in file order. */
static void guide_event_sink(void *ctx, const struct xit_psi_event *event);

static int job_stream_start(struct xit_ctx *ctx, struct xit_ffi_job *job)
{
    struct xit_stream_config cfg;
    const struct xit_stream_transport *transport = NULL;
    size_t size;
    int rc;

    /* [FIX2D] A stream that is still draining (a stop that has not quiesced
     * yet) owns the backend's transfers: starting over it would race the
     * cancellation, so it answers BUSY exactly as a started stream does. */
    if (ctx->streaming != 0 || ctx->draining != 0) {
        return XIT_ERR_BUSY;
    }
    if (job->urb_count == 0u || job->urb_size == 0u) {
        return XIT_ERR_ARG;
    }
    size = (size_t)job->urb_size;

    if (ctx->backend == XIT_FFI_BACKEND_FAKE) {
        if (size > ctx->fake_buf_cap) {
            return XIT_ERR_ARG;
        }
        if (ctx->fake_size_set != 0) {
            /* An explicit `size=` and an explicit start geometry must agree;
             * silently preferring one would make the gate numbers depend on
             * which source a caller happened to set. */
            if (size != (size_t)ctx->fake_size) {
                return XIT_ERR_ARG;
            }
            size = (size_t)ctx->fake_size;
        }
        transport = xit_fake_stream_transport(&ctx->fake_stream);
    } else {
#if defined(XIT_HAVE_LIBUSB)
        transport = xit_libusb_stream_transport(&ctx->usb);
#else
        return XIT_ERR_UNSUPPORTED;
#endif
    }
    if (transport == NULL) {
        return XIT_ERR_ARG;
    }

    cfg.urb_count = job->urb_count;
    cfg.urb_size = (uint32_t)size;
    cfg.stop_timeout_ms = XIT_FFI_STOP_TIMEOUT_MS;

    /* [FIX2D] No stats_lock here: the core stream object is touched only by
     * this thread, and the published snapshot is refreshed below. Holding the
     * lock across the start (which sends the heartbeat) made every concurrent
     * xit_stream_stats() wait for the device. */
    xit_ffi_ring_start(&ctx->ring);
    if (ctx->backend == XIT_FFI_BACKEND_FAKE && ctx->fake_psi != 0u) {
        /* [FIX5] The fake-only PSI fixture also feeds the normal stream, so
         * the live EIT view (/api/live) can be driven offline. */
        xit_fake_stream_set_psi_at(&ctx->fake_stream, 0x1234u, 2u,
                                   (uint32_t)time(NULL));
        if (ctx->fake_psi_phase_set != 0) {
            /* [TRANSFORM-DEBUG3] Same multiplex, delivered from `phase` bytes
             * into the image: the first transfer starts mid-packet. */
            xit_fake_stream_set_psi_phase(&ctx->fake_stream, ctx->fake_psi_phase);
        }
        if (ctx->fake_psi_force17 != 0u) {
            /* [TRANSFORM-DEBUG5] Fixture: the transfer starts mid-packet but
             * its first byte looks like a wire sync. */
            xit_fake_stream_force_start_sync(&ctx->fake_stream);
        }
    }
    rc = xit_stream_start(&ctx->stream, &ctx->dev, transport, &cfg, ffi_sink,
                          ctx);
    owner_publish_stats(ctx);

    if (rc == XIT_OK) {
        ctx->streaming = 1;
        ctx->draining = 0;
        /* [FIX5] Start a fresh live PSI view for this run: the sink feeds it
         * from the first forwarded packet, at zero tuner cost. */
        xit_psi_init(&ctx->live_psi);
        ctx->live_eit = 1u;
        /* [EPG] A fresh schedule ring for this run, fed by the same live PSI
         * collector from the first forwarded packet (zero tuner cost). */
        xit_psi_event_table_init(&ctx->live_table, ctx->live_events,
                                 XIT_FFI_LIVE_GUIDE_CAP);
        ctx->fake_psi_guide_fed = 0;
        xit_psi_set_event_sink(&ctx->live_psi, guide_event_sink,
                               &ctx->live_table);
        if (ctx->backend == XIT_FFI_BACKEND_FAKE) {
            /* CTX2-3: publish the transfer length only once the start really
             * succeeded. Nothing pumps while streaming == 0, and the fake-size
             * agreement check above still compares against the last successful
             * (or open-time) value, so a failed start leaves no trace. */
            ctx->fake_size = (uint32_t)size;
        }
        ctx->fake_remaining = ctx->fake_buffers;
        ctx->fake_next_ns = mono_ns();
        /* [FIX2C] Honour the configured rate before the FIRST buffer too. The
         * old schedule delivered one buffer immediately and only then applied
         * the period, so `--fake-bps 1` could not model a silent device. The
         * default 3.7 MB/s period is ~4.4 ms; the no-data gate uses bps=1 to
         * keep the run silent for the start job's first-data window. */
        if (ctx->fake_bps != 0u) {
            uint64_t period =
                ((uint64_t)ctx->fake_size * 1000000000ull) /
                (uint64_t)ctx->fake_bps;
            if (period == 0u) {
                period = 1u;
            }
            ctx->fake_next_ns += period;
        }
    } else {
        /* A failed start must not leave readers waiting on a stream that will
         * never produce: mark the ring stopped so they get CANCELLED. */
        xit_ffi_ring_stop(&ctx->ring);
    }
    return rc;
}

static int job_stream_stop(struct xit_ctx *ctx, struct xit_ffi_job *job)
{
    (void)job;
    return owner_stop_stream(ctx);
}

static int job_card_read(struct xit_ctx *ctx, struct xit_ffi_job *job)
{
    size_t want = job->n;

    if (want == 0u || want > (size_t)XIT_CARD_MAX_READ) {
        return XIT_ERR_RANGE;
    }
    if (ctx->backend == XIT_FFI_BACKEND_FAKE) {
        uint8_t pattern[XIT_CARD_MAX_READ];
        size_t i;

        /* Fixture only: the fake echoes a deterministic payload of exactly the
         * requested length, so the FFI test can prove copy/opacity semantics
         * without asserting any APDU/T=1 structure (never allowed). */
        for (i = 0u; i < want; i++) {
            pattern[i] = (uint8_t)(0xA0u + (unsigned)i);
        }
        xit_fake_set_payload(&ctx->fake, pattern, want);
    }
    return xit_card_read(&ctx->dev, job->buf, job->cap, &job->n);
}

static int job_card_write(struct xit_ctx *ctx, struct xit_ffi_job *job)
{
    return xit_card_write(&ctx->dev, job->wbuf, job->wlen);
}

/* [FIX4] The clock the core scan composition's acquisition deadline reads. The
 * runner passes posix_time; the FFI already has mono_ns() for its condition
 * variables, so it passes the same monotonic instant truncated to the
 * millisecond counter the composition expects (the subtraction is modulo 2^32,
 * exactly as in the runner). */
static uint32_t ffi_scan_now_ms(void *clock_ctx)
{
    (void)clock_ctx;
    return (uint32_t)(mono_ns() / 1000000ull);
}

/* [FIX4] Prepare the open session for a scan. This is the session-open the
 * first tune job normally owns (CCP-15); doing it here means the scan works on
 * a freshly initialised device with no prior tune, and every entry afterwards
 * is a plain post-session tune. A stream owns the backend's transfers, so the
 * scan refuses to start until the caller has stopped it (the server's explicit
 * sequencing).
 *
 * [FIX5] The job's target then gets its band: the session-open replay already
 * performed the terrestrial band select, and a satellite target needs the one
 * ISDB-S select before its plan walk. */
static int job_scan_begin(struct xit_ctx *ctx, struct xit_ffi_job *job)
{
    int rc;

    if (ctx->streaming != 0 || ctx->draining != 0) {
        return XIT_ERR_BUSY;
    }
    if (job->target >= XIT_SCAN_TARGET_COUNT) {
        return XIT_ERR_ARG;
    }
    rc = session_open_once(ctx);
    if (rc != XIT_OK) {
        return rc;
    }
    rc = xit_scan_target_begin(&ctx->dev, job->target);
    if (rc != XIT_OK) {
        return rc;
    }
    ctx->scan_started = 1;
    ctx->scan_target = (uint8_t)job->target;
    ctx->scan_calls = 0u;
    ctx->scan_pat_pos = 0u;
    ctx->scan_last_locked = 0u;
    ctx->scan_last_index = 0u;
    return XIT_OK;
}

/* [FIX4] One terrestrial channel through the shared core composition. The
 * per-entry device errors become a row (lock = XIT_SCAN_LOCK_ERROR) and this
 * job still answers XIT_OK: the server records the row and continues, exactly
 * as the runner does. A negative return is a caller error only.
 *
 * [FIX5] The same job runs a satellite plan entry when `target` is BS or CS;
 * `index` selects the entry and the FIX4 channel call derives it from
 * `channel` for the terrestrial target.
 *
 * The fake fixtures are applied before the composition so the test can script
 * a multi-entry result through the public ABI: `scanms` slows the entry,
 * `scanfail` fails one entry outright, and `lockpat` cycles the byte every
 * automatic read returns (which is both the lock byte and, on a locked entry,
 * the AGC the status block reads). */
static int job_scan_channel(struct xit_ctx *ctx, struct xit_ffi_job *job)
{
    struct xit_scan_channel_config cfg;
    unsigned target = job->target;
    unsigned index;
    int rc;

    if (ctx->streaming != 0 || ctx->draining != 0) {
        return XIT_ERR_BUSY;
    }
    if (ctx->scan_started == 0) {
        return XIT_ERR_BUSY;
    }
    if (target >= XIT_SCAN_TARGET_COUNT) {
        return XIT_ERR_ARG;
    }
    index = job->index;
    if (index >= xit_scan_target_count(target)) {
        return XIT_ERR_RANGE;
    }
    if (ctx->backend == XIT_FFI_BACKEND_FAKE) {
        uint8_t marker = XIT_FFI_FAKE_LOCK_MARKER;

        if (ctx->scan_delay_ms != 0u) {
            sleep_ms(ctx->scan_delay_ms);
        }
        ctx->scan_calls++;
        if (ctx->scan_fail_at != 0u && ctx->scan_calls == ctx->scan_fail_at) {
            return XIT_ERR_IO;
        }
        if (ctx->lock_pat_len != 0u) {
            marker = ctx->lock_pat[ctx->scan_pat_pos % ctx->lock_pat_len];
            ctx->scan_pat_pos++;
        }
        /* [FIX8] A satellite entry acquires on the 3-byte page, so the scripted
         * marker is widened into the vendor's page; terrestrial keeps one byte. */
        fake_set_lock_payload_mode(
            ctx, marker,
            (target != XIT_SCAN_TARGET_TERRESTRIAL) ? 1 : 0);
    }

    (void)memset(&cfg, 0, sizeof(cfg));
    cfg.window_ms = 0u; /* the target's default window */
    cfg.interval_ms = XIT_SCAN_ACQUIRE_INTERVAL_MS;
    cfg.settle_ms = XIT_FFI_SCAN_SETTLE_MS;
    /* The scan begin just replayed (or found already replayed) the CCP-2
     * preamble in the session-open, and selected the satellite band for a
     * satellite target, exactly as the runner's scan does. */
    cfg.skip_preamble = 1u;
    cfg.pretune_delays = 1u;
    rc = xit_scan_entry_run(&ctx->dev, target, index, &cfg, ffi_scan_now_ms,
                            NULL, &job->scan_row);
    if (rc == XIT_OK) {
        ctx->scan_last_locked =
            (job->scan_row.locked == XIT_SCAN_LOCK_LOCKED) ? 1u : 0u;
        ctx->scan_last_index = index;
    }
    return rc;
}

/* [FIX5] The mirror of the ABI's struct xit_ffi_service (this translation
 * unit must not include xit_ffi.h; xit_ffi.c pins the layout with a
 * _Static_assert). */
/* [LATCHFIX] The ABI's `struct xit_ffi_program_pids`, mirrored here because
 * this translation unit must not include the ABI header. */
#define XIT_FFI_PROGRAMS_OUT_MAX 8u

struct xit_ffi_program_pids_out {
    uint16_t program_number;
    uint16_t pmt_pid;
    uint16_t video_pid;
    uint16_t audio_pid;
};

struct xit_ffi_service_out {
    uint16_t service_id;
    char service_name[64];
    char provider_name[64];
    char now_title[96];
    uint16_t pmt_pid;
    uint16_t video_pid;
    uint16_t audio_pid;
    uint32_t start_time;
    uint32_t duration;
    uint8_t have_now;
    char now_desc[512];
    char now_desc_long[1536];
    /* [GHOSTDEDUP] Home identity; see xit_ffi.h. */
    uint16_t home_tsid;
    uint16_t original_network_id;
    uint8_t on_this_ts;
    uint8_t home_known;
};

_Static_assert(sizeof(struct xit_ffi_service_out) == 2296u,
               "the service mirror must match struct xit_ffi_service");

/* [ENRICH] One psi service -> one ABI record. Shared by the scan capture and
 * the live view so the two can never drift. */
/* [GHOSTDEDUP] True when the captured PAT's programme loop names this
 * service. The PAT is the authoritative statement of what is on the visited
 * TS; an SDT-other mention is not in it. */
static int psi_result_has_program(const struct xit_psi_result *result,
                                  uint16_t service_id)
{
    size_t i;

    for (i = 0u; i < result->program_count; i++) {
        if (result->program_ids[i] == service_id) {
            return 1;
        }
    }
    return 0;
}

static void copy_service_out(struct xit_ffi_service_out *service,
                             const struct xit_psi_result *result,
                             const struct xit_psi_service *source)
{
    (void)memset(service, 0, sizeof(*service));
    service->service_id = source->service_id;
    (void)snprintf(service->service_name, sizeof(service->service_name), "%s",
                   source->service_name);
    (void)snprintf(service->provider_name, sizeof(service->provider_name), "%s",
                   source->provider_name);
    (void)snprintf(service->now_title, sizeof(service->now_title), "%s",
                   source->now_title);
    service->pmt_pid = source->pmt_pid;
    service->video_pid = source->video_pid;
    service->audio_pid = source->audio_pid;
    service->start_time = source->start_time;
    service->duration = source->duration;
    service->have_now = source->have_now;
    (void)snprintf(service->now_desc, sizeof(service->now_desc), "%s",
                   source->now_desc);
    (void)snprintf(service->now_desc_long, sizeof(service->now_desc_long), "%s",
                   source->now_desc_long);
    /* [GHOSTDEDUP] The standard path knows the section's home identity. The
     * device-framed path does not: recover the only thing its clear data
     * proves, whether the service is on this TS, from the PAT. A mention that
     * is not in the PAT and carries no home TSID stays unplaced (home_known
     * 0, home_tsid 0) rather than becoming a ghost on the visited row. */
    service->home_tsid = source->home_tsid;
    service->original_network_id = source->original_network_id;
    service->home_known = source->home_known;
    service->on_this_ts = source->sdt_actual;
    if (source->home_known == 0u) {
        /* No PAT at all: the capture cannot prove membership, and dropping a
         * real service to avoid a maybe-ghost is the worse trade. Keep it on
         * the visited row (the pre-ghostdedup behaviour) and let the next
         * capture with a PAT place it. */
        if (result->have_pat == 0u) {
            service->on_this_ts = 1u;
            return;
        }
        if (psi_result_has_program(result, source->service_id) != 0) {
            service->on_this_ts = 1u;
            if (result->have_tsid != 0u) {
                service->home_tsid = result->tsid;
                service->original_network_id = result->network_id;
                service->home_known = 1u;
            }
        }
    } else if (service->home_tsid == result->tsid) {
        service->on_this_ts = 1u;
    }
}

/* [FIX5] The capture sink: every forwarded whole packet goes straight into
 * the parser. The sink runs on the owner thread (the capture job drives the
 * pump itself), so no lock is needed. */
struct xit_ffi_capture_sink {
    struct xit_psi psi;
};

static int capture_sink_fn(void *ctx, uint8_t *data, size_t len,
                           uint32_t flags)
{
    struct xit_ffi_capture_sink *sink = (struct xit_ffi_capture_sink *)ctx;

    (void)flags;
    xit_psi_feed(&sink->psi, data, len);
    return XIT_SINK_OK;
}

/* [EPG] The schedule sink: appends to the caller-owned ring. */
static void guide_event_sink(void *ctx, const struct xit_psi_event *event)
{
    xit_psi_event_table_add((struct xit_psi_event_table *)ctx, event);
}

/* [FIX7] 5 s, not FIX5's ~3 s: the ch24 sample's SDT repeats every 39,838
 * packets = 3.56 s at 16.851476 Mbit/s, so a 3 s window could miss it.
 * [FIX10] The capture stops when PAT+PMT+SDT are collected AND the SDT has
 * named at least one service; a satellite section that names nothing no longer
 * ends the capture (see xit_psi_complete). */
#define XIT_FFI_SCAN_CAPTURE_MS 5000u
#define XIT_FFI_SCAN_CAPTURE_URB 153408u
/* [ENRICH] After PAT+PMT+SDT are complete the capture stays a little longer
 * for the EIT present/following sections (one per service, repeating). This is
 * the extra tuner dwell the per-service now_* fields cost; it is bounded and
 * ends as soon as every named service has a present event. */
#define XIT_FFI_SCAN_EIT_GRACE_MS 1800u
/* [EPG] After the p/f view is ready the capture waits at most this much longer
 * for the first EIT schedule event, then gives up. The schedule tables repeat
 * on a slower cycle than p/f, so without this the guide would almost always be
 * empty; the bound keeps the added dwell per mux at 1.2 s even on a mux that
 * never sends schedule tables (the overall capture cap stays 6.5 s). */
#define XIT_FFI_SCAN_GUIDE_GRACE_MS 1200u
#define XIT_FFI_SCAN_CAPTURE_MAX_MS 6500u

/* [GUIDE-SI-KEY] True when a service id may become a guide/scan record. An id
 * the SDT has not named yet is kept: EIT can arrive before the SDT, and
 * dropping an unknown service would lose a real one on a short dwell. */
static int psi_service_recordable(const struct xit_psi_result *result,
                                  uint16_t service_id)
{
    size_t i;

    for (i = 0u; i < result->service_count; i++) {
        if (result->services[i].service_id == service_id) {
            return (result->services[i].filtered == 0u) ? 1 : 0;
        }
    }
    return 1;
}

/* [GUIDE-SI-KEY] Compact the schedule ring, dropping events that belong to a
 * service the SDT filtered out. Sequence numbers are left untouched; the
 * caller's cursor is unaffected. */
static size_t event_table_drop_filtered(struct xit_psi_event_table *table,
                                        const struct xit_psi_result *result)
{
    size_t read;
    size_t write = 0u;
    size_t dropped = 0u;

    if (table == NULL || table->items == NULL) {
        return 0u;
    }
    for (read = 0u; read < table->count; read++) {
        if (psi_service_recordable(result, table->items[read].service_id) == 0) {
            dropped++;
            continue;
        }
        if (write != read) {
            table->items[write] = table->items[read];
        }
        write++;
    }
    table->count = write;
    table->next = (table->cap != 0u && write < table->cap) ? write : 0u;
    return dropped;
}

/* [ENRICH] True when every named service has a present event with a start
 * time. No services means no EIT can arrive. [GUIDE-SI-KEY] Only the records
 * that survive the service_type filter are waited for: a data/1seg service
 * without a p/f event must not stretch the capture. */
static int psi_eit_ready(const struct xit_psi_result *result)
{
    size_t i;
    size_t kept = 0u;

    for (i = 0u; i < result->service_count; i++) {
        if (result->services[i].filtered != 0u) {
            continue;
        }
        kept++;
        if (result->services[i].start_time == 0u) {
            return 0;
        }
    }
    return (kept != 0u) ? 1 : 0;
}

static void feed_fake_guide_cycle(struct xit_psi_event_table *table,
                                  const struct xit_psi_result *result,
                                  uint32_t count)
{
    uint16_t sid = (result != NULL && result->service_count > 0u)
                       ? result->services[0].service_id
                       : 0x0408u;
    uint16_t tsid = (result != NULL && result->have_tsid != 0u)
                        ? result->tsid
                        : 0x1234u;
    uint32_t pass;
    uint32_t k;
    struct xit_psi_event ev;

    /* Reset table to seed a clean N-event cycle + identical repeat cycle. */
    xit_psi_event_table_init(table, table->items, table->cap);
    for (pass = 0u; pass < 2u; pass++) {
        for (k = 0u; k < count; k++) {
            (void)memset(&ev, 0, sizeof(ev));
            ev.service_id = sid;
            ev.event_id = (uint16_t)(k + 1u);
            ev.onid = 0x7FE8u;
            ev.tsid = tsid;
            ev.start_time = 1795000000u + k * 1800u;
            ev.duration = 1800u;
            ev.genre = 0x10u;
            ev.version = 1u;
            ev.table_id = (uint8_t)(0x50u + (k % 16u));
            (void)snprintf(ev.title, sizeof(ev.title), "Ch22 Event %u",
                           (unsigned)k);
            (void)snprintf(ev.desc, sizeof(ev.desc), "Ch22 Desc %u",
                           (unsigned)k);
            xit_psi_event_table_add(table, &ev);
        }
    }
    /* Extended-only (0x58) copy of event #0: must preserve original title. */
    if (count > 0u) {
        (void)memset(&ev, 0, sizeof(ev));
        ev.service_id = sid;
        ev.event_id = 1u;
        ev.onid = 0x7FE8u;
        ev.tsid = tsid;
        ev.start_time = 1795000000u;
        ev.duration = 1800u;
        ev.genre = 0x10u;
        ev.version = 1u;
        ev.table_id = 0x58u;
        (void)snprintf(ev.desc_long, sizeof(ev.desc_long),
                       "Extended only copy for event 0");
        xit_psi_event_table_add(table, &ev);
    }
}

/* [FIX5] Service discovery on the entry the last scan job locked: start the
 * normal stream path, parse PSI for at most XIT_FFI_SCAN_CAPTURE_MS (or until
 * PAT+PMT+SDT are collected), stop the stream, copy the services out. A locked
 * entry with no parseable tables is an empty list, not an error. */
static int job_scan_capture(struct xit_ctx *ctx, struct xit_ffi_job *job)
{
    struct xit_ffi_capture_sink sink;
    struct xit_psi_event_table guide;
    struct xit_stream_config cfg;
    const struct xit_stream_transport *transport;
    const struct xit_psi_result *result;
    uint32_t t0;
    uint32_t i;
    uint32_t count;
    int guide_on = 0;
    int rc;
    int stop_rc;

    if (ctx->streaming != 0 || ctx->draining != 0) {
        return XIT_ERR_BUSY;
    }
    if (ctx->scan_started == 0) {
        return XIT_ERR_BUSY;
    }
    if (job->services == NULL || job->services_cap == 0u) {
        return XIT_ERR_ARG;
    }
    job->service_count = 0u;
    job->tsid = 0u;
    job->have_tsid = 0u;
    job->elapsed_ms = 0u;
    job->event_count = 0u;
    job->event_seen = 0u;
    if (ctx->scan_last_locked == 0u) {
        /* A no-signal/error entry has nothing to parse; that is not an error. */
        return XIT_OK;
    }

    xit_psi_init(&sink.psi);
    if (job->events != NULL && job->events_cap != 0u) {
        /* [EPG] The caller's array is the ring: no second copy, and the
         * events land exactly where xit_scan_capture_guide() promised. */
        xit_psi_event_table_init(&guide, (struct xit_psi_event *)job->events,
                                 (size_t)job->events_cap);
        xit_psi_set_event_sink(&sink.psi, guide_event_sink, &guide);
        guide_on = 1;
    }
    (void)memset(&cfg, 0, sizeof(cfg));
    if (ctx->backend == XIT_FFI_BACKEND_FAKE) {
        cfg.urb_count = 4u;
        cfg.urb_size = (ctx->fake_size != 0u) ? ctx->fake_size
                                             : XIT_FFI_FAKE_DEFAULT_SIZE;
        cfg.stop_timeout_ms = 500u;
        if (ctx->fake_psi != 0u) {
            /* The offline fixture: two named services and their titles. */
            xit_fake_stream_set_psi_at(&ctx->fake_stream, 0x1234u, 2u,
                                       (uint32_t)time(NULL));
        }
        transport = xit_fake_stream_transport(&ctx->fake_stream);
    } else {
        cfg.urb_count = 6u;
        cfg.urb_size = XIT_FFI_SCAN_CAPTURE_URB;
        cfg.stop_timeout_ms = 2000u;
        transport = NULL;
    }
    if (ctx->backend == XIT_FFI_BACKEND_FAKE) {
        rc = xit_stream_start(&ctx->stream, &ctx->dev, transport, &cfg,
                              capture_sink_fn, &sink);
    } else {
#if defined(XIT_HAVE_LIBUSB)
        rc = xit_stream_start(&ctx->stream, &ctx->dev,
                              xit_libusb_stream_transport(&ctx->usb), &cfg,
                              capture_sink_fn, &sink);
#else
        rc = XIT_ERR_UNSUPPORTED;
#endif
    }
    if (rc != XIT_OK) {
        return rc;
    }
    t0 = ffi_scan_now_ms(NULL);
    {
        /* [ENRICH] Two phases: the base tables (the pre-ENRICH completion
         * condition), then a bounded EIT grace so the present event's title
         * and start/duration are captured too. The overall cap keeps the dwell
         * a few seconds even when a multiplex never sends EIT. */
        int base_complete = 0;
        uint32_t base_at = 0u;
        uint32_t guide_at = 0u;

        for (;;) {
            uint32_t now = ffi_scan_now_ms(NULL);

            if (xit_psi_complete(&sink.psi) != 0) {
                if (base_complete == 0) {
                    base_complete = 1;
                    base_at = now;
                }
                if (psi_eit_ready(xit_psi_result(&sink.psi)) != 0) {
                    if (guide_on == 0 || guide.count != 0u) {
                        break;
                    }
                    if (guide_at == 0u) {
                        guide_at = now;
                    }
                    if ((uint32_t)(now - guide_at) >=
                        XIT_FFI_SCAN_GUIDE_GRACE_MS) {
                        break;
                    }
                }
                if ((uint32_t)(now - base_at) >= XIT_FFI_SCAN_EIT_GRACE_MS) {
                    break;
                }
            }
            if ((uint32_t)(now - t0) >= XIT_FFI_SCAN_CAPTURE_MAX_MS) {
                break;
            }
            if (ctx->backend == XIT_FFI_BACKEND_FAKE) {
                (void)xit_fake_stream_pump(&ctx->fake_stream, 1u, cfg.urb_size,
                                           XIT_TS_SYNC_WIRE);
            } else {
#if defined(XIT_HAVE_LIBUSB)
                (void)xit_libusb_pump(&ctx->usb, 20u);
#endif
            }
            sleep_ms(2u);
        }
    }
    job->elapsed_ms = ffi_scan_now_ms(NULL) - t0;
    /* [INVESTIGATE] Report a capture stop that could not quiesce. The old
     * `(void)` discard left the core stream started with cancelled-but-
     * unreaped URBs while `ctx->streaming` stayed 0, so nothing pumped the
     * backend and the next start answered BUSY (or, on the real device,
     * submitted a chain that never completed). The server turns this status
     * into a bounded context replacement. */
    stop_rc = xit_stream_stop(&ctx->stream, cfg.stop_timeout_ms);

    result = xit_psi_result(&sink.psi);
    count = 0u;
    for (i = 0u; i < (uint32_t)result->service_count; i++) {
        struct xit_ffi_service_out *service;

        /* [GUIDE-SI-KEY] Data/1seg/audio services never become scan records;
         * every kept record is copied unchanged (tunability is untouched). */
        if (result->services[i].filtered != 0u) {
            continue;
        }
        if (count >= job->services_cap) {
            break;
        }
        service = &((struct xit_ffi_service_out *)job->services)[count];
        copy_service_out(service, result, &result->services[i]);
        count++;
    }
    job->service_count = count;
    if (guide_on != 0) {
        if (ctx->backend == XIT_FFI_BACKEND_FAKE &&
            ctx->fake_psi_guide != 0u) {
            feed_fake_guide_cycle(&guide, result, ctx->fake_psi_guide);
        }
        (void)event_table_drop_filtered(&guide, result);
        job->event_count = (uint32_t)guide.count;
        job->event_seen = (uint32_t)guide.seen;
    }
    job->tsid = (uint32_t)result->tsid;
    job->have_tsid = (uint32_t)result->have_tsid;
    /* [FIX5] The stream's PAT is authoritative when it arrived. If the capture
     * parsed no TSID, the CCP-25 record-proven satellite table may still name
     * this transponder (five fields only); it is a fallback, never a value
     * derived from the frequency. */
    if (job->have_tsid == 0u &&
        ctx->scan_target != XIT_SCAN_TARGET_TERRESTRIAL) {
        struct xit_scan_plan_entry entry;
        uint16_t tsid = 0u;

        if (xit_scan_target_entry(ctx->scan_target, ctx->scan_last_index,
                                  &entry) == XIT_OK &&
            xit_sat_tsid_lookup(entry.wire_field, &tsid) == XIT_OK) {
            job->tsid = (uint32_t)tsid;
            job->have_tsid = 1u;
        }
    }
    return stop_rc;
}

/* [FIX5] The live view of the running stream: the parser fed by ffi_sink.
 * Runs on the owner thread, like the sink, so the two never race. */
static int job_live_services(struct xit_ctx *ctx, struct xit_ffi_job *job)
{
    const struct xit_psi_result *result = xit_psi_result(&ctx->live_psi);
    uint32_t count;
    uint32_t i;

    job->service_count = 0u;
    job->program_count = 0u;
    job->tsid = 0u;
    job->have_tsid = 0u;
    if ((job->services == NULL || job->services_cap == 0u) &&
        (job->programs == NULL || job->programs_cap == 0u)) {
        return XIT_ERR_ARG;
    }
    count = 0u;
    for (i = 0u; job->services != NULL && i < (uint32_t)result->service_count;
         i++) {
        struct xit_ffi_service_out *service;

        /* [GUIDE-SI-KEY] Same ingest filter as the scan capture. */
        if (result->services[i].filtered != 0u) {
            continue;
        }
        if (count >= job->services_cap) {
            break;
        }
        service = &((struct xit_ffi_service_out *)job->services)[count];
        copy_service_out(service, result, &result->services[i]);
        count++;
    }
    job->service_count = count;
    /* [LATCHFIX] The PAT programme loop, with both elementary PIDs. It is the
     * authoritative order (PAT order), unlike the SDT-created service list. */
    if (job->programs != NULL && job->programs_cap != 0u) {
        uint32_t programs = (uint32_t)result->program_count;

        if (programs > job->programs_cap) {
            programs = job->programs_cap;
        }
        if (programs > XIT_FFI_PROGRAMS_OUT_MAX) {
            programs = XIT_FFI_PROGRAMS_OUT_MAX;
        }
        for (i = 0u; i < programs; i++) {
            struct xit_ffi_program_pids_out *record =
                &((struct xit_ffi_program_pids_out *)job->programs)[i];

            record->program_number = result->program_ids[i];
            record->pmt_pid = result->program_pmt_pids[i];
            record->video_pid = result->program_video_pids[i];
            record->audio_pid = result->program_audio_pids[i];
        }
        job->program_count = programs;
    }
    job->tsid = (uint32_t)result->tsid;
    job->have_tsid = (uint32_t)result->have_tsid;
    return XIT_OK;
}

/* [EPG] The live schedule drain: selects the oldest `events_cap` entries with
 * seq > job->since, in sequence order, so advancing the caller's cursor past
 * the highest copied seq can never skip an older unwritten one. */
static int job_live_guide(struct xit_ctx *ctx, struct xit_ffi_job *job)
{
    struct xit_psi_event *selected[XIT_FFI_LIVE_GUIDE_CAP];
    size_t picked = 0u;
    size_t i;
    size_t j;
    uint32_t last = job->since;

    job->event_count = 0u;
    job->last_seq = job->since;
    if (job->events == NULL || job->events_cap == 0u) {
        return XIT_ERR_ARG;
    }
    if (ctx->live_table.items == NULL) {
        return XIT_OK;
    }
    if (ctx->backend == XIT_FFI_BACKEND_FAKE && ctx->fake_psi_guide != 0u &&
        ctx->fake_psi_guide_fed == 0 &&
        ctx->live_psi.result.service_count > 0u) {
        feed_fake_guide_cycle(&ctx->live_table, &ctx->live_psi.result,
                              ctx->fake_psi_guide);
        ctx->fake_psi_guide_fed = 1;
        ctx->live_eit = 0u;
    }
    for (i = 0u;
         i < ctx->live_table.count && picked < XIT_FFI_LIVE_GUIDE_CAP; i++) {
        if (ctx->live_table.items[i].seq <= job->since) {
            continue;
        }
        /* [GUIDE-SI-KEY] A non-TV service's live schedule event is never
         * handed to the store, even if its EIT arrived before the SDT. */
        if (psi_service_recordable(&ctx->live_psi.result,
                                   ctx->live_table.items[i].service_id) == 0) {
            continue;
        }
        selected[picked++] = &ctx->live_table.items[i];
    }
    /* Insertion sort by sequence: at most 1024 entries, and the ring is
     * already almost ordered. */
    for (i = 1u; i < picked; i++) {
        struct xit_psi_event *value = selected[i];

        j = i;
        while (j > 0u && selected[j - 1u]->seq > value->seq) {
            selected[j] = selected[j - 1u];
            j--;
        }
        selected[j] = value;
    }
    if (picked > (size_t)job->events_cap) {
        picked = (size_t)job->events_cap;
    }
    for (i = 0u; i < picked; i++) {
        ((struct xit_psi_event *)job->events)[i] = *selected[i];
        last = selected[i]->seq;
    }
    job->event_count = (uint32_t)picked;
    job->last_seq = last;
    job->event_seen = (uint32_t)ctx->live_table.seen;
    return XIT_OK;
}

static void run_job(struct xit_ctx *ctx, struct xit_ffi_job *job)
{
    switch (job->kind) {
    case XIT_FFI_JOB_INIT:
        job->status = job_init(ctx, job);
        break;
    case XIT_FFI_JOB_TUNE:
        job->status = job_tune(ctx, job);
        break;
    case XIT_FFI_JOB_LOCK:
        job->status = job_lock(ctx, job);
        break;
    case XIT_FFI_JOB_STREAM_START:
        job->status = job_stream_start(ctx, job);
        break;
    case XIT_FFI_JOB_STREAM_STOP:
        job->status = job_stream_stop(ctx, job);
        break;
    case XIT_FFI_JOB_CARD_READ:
        job->status = job_card_read(ctx, job);
        break;
    case XIT_FFI_JOB_CARD_WRITE:
        job->status = job_card_write(ctx, job);
        break;
    case XIT_FFI_JOB_SCAN_BEGIN:
        job->status = job_scan_begin(ctx, job);
        break;
    case XIT_FFI_JOB_SCAN_CHANNEL:
        job->status = job_scan_channel(ctx, job);
        break;
    case XIT_FFI_JOB_SCAN_CAPTURE:
        job->status = job_scan_capture(ctx, job);
        break;
    case XIT_FFI_JOB_LIVE_SERVICES:
        job->status = job_live_services(ctx, job);
        break;
    case XIT_FFI_JOB_LIVE_GUIDE:
        job->status = job_live_guide(ctx, job);
        break;
    default:
        job->status = XIT_ERR_ARG;
        break;
    }
    if (job->status != XIT_OK) {
        set_status_err(ctx, job_name(job->kind), job->status);
    }
}

/* --- owner loop ----------------------------------------------------------- */

static void owner_wait_until(struct xit_ctx *ctx, uint64_t deadline_ns)
{
    struct timespec ts = ctx_deadline(deadline_ns);

    (void)pthread_mutex_lock(&ctx->lock);
    if (ctx->head == NULL && ctx->shutdown == 0) {
        (void)pthread_cond_timedwait(&ctx->cond, &ctx->lock, &ts);
    }
    (void)pthread_mutex_unlock(&ctx->lock);
}

static void owner_fake_step(struct xit_ctx *ctx)
{
    int pumped;

    pumped = xit_fake_stream_pump(&ctx->fake_stream, 1u, (size_t)ctx->fake_size,
                                  XIT_TS_SYNC_WIRE);

    if (pumped < 0) {
        (void)owner_stop_stream(ctx);
        return;
    }
    if (ctx->fake_buffers != 0u && ctx->fake_remaining != 0u) {
        ctx->fake_remaining--;
    }
}

static void owner_loop(struct xit_ctx *ctx)
{
    for (;;) {
        struct xit_ffi_job *job = NULL;

        (void)pthread_mutex_lock(&ctx->lock);
        if (ctx->head != NULL) {
            job = ctx->head;
            ctx->head = job->next;
            job->running = 1;
            if (ctx->head == NULL) {
                ctx->tail = NULL;
            }
        } else if (ctx->shutdown != 0) {
            (void)pthread_mutex_unlock(&ctx->lock);
            return;
        }
        (void)pthread_mutex_unlock(&ctx->lock);

        if (job != NULL) {
            run_job(ctx, job);
            (void)pthread_mutex_lock(&ctx->lock);
            job->done = 1;
            (void)pthread_cond_broadcast(&ctx->cond);
            (void)pthread_mutex_unlock(&ctx->lock);
            continue;
        }

        if (ctx->streaming == 0 && ctx->draining == 0) {
            /* Nothing to pump: sleep interruptibly so a new job is picked up
             * immediately and shutdown is honoured within 100 ms. */
            owner_wait_until(ctx,
                             mono_ns() +
                                 (uint64_t)XIT_FFI_IDLE_WAIT_MS * 1000000ull);
            continue;
        }

        if (ctx->backend == XIT_FFI_BACKEND_FAKE) {
            uint64_t now;

            if (ctx->streaming != 0 && ctx->fake_buffers != 0u &&
                ctx->fake_remaining == 0u) {
                /* Every configured buffer has been delivered: stop the stream
                 * cleanly (the ring keeps the last packets for the reader). */
                (void)owner_stop_stream(ctx);
                continue;
            }
            now = mono_ns();
            if (ctx->streaming != 0 && now >= ctx->fake_next_ns) {
                owner_fake_step(ctx);
                if (ctx->streaming != 0) {
                    uint64_t period = 0u;

                    if (ctx->fake_bps != 0u) {
                        period =
                            ((uint64_t)ctx->fake_size * 1000000000ull) /
                            (uint64_t)ctx->fake_bps;
                        if (period == 0u) {
                            period = 1u;
                        }
                    }
                    ctx->fake_next_ns = mono_ns() + period;
                }
            } else if (ctx->streaming != 0) {
                owner_wait_until(ctx, ctx->fake_next_ns);
            }
        } else {
#if defined(XIT_HAVE_LIBUSB)
            /* [FIX2D] The pump is the only thing that reaps a cancelled URB, so
             * it also runs while a stream is draining, and no stats lock is
             * held across it: a stats read can never wait for libusb. */
            (void)xit_libusb_pump(&ctx->usb, XIT_FFI_PUMP_SLICE_MS);
#else
            ctx->streaming = 0;
#endif
        }
        owner_publish_stats(ctx);

        if (ctx->draining != 0) {
            /* [FIX2D] A stop that spent its budget: keep the event loop alive
             * and retry until the core stream really is stopped. Each retry
             * cancels nothing (the transfers are already cancelling) and frees
             * them as soon as the completion arrives. */
            int rc = xit_stream_stop(&ctx->stream, XIT_FFI_STOP_RETRY_MS);

            owner_publish_stats(ctx);
            if (rc == XIT_OK) {
                ctx->draining = 0;
            }
        }
    }
}

/* --- job submission and the public implementation ------------------------ */

/* [FIX2D] How long one ABI call may wait for its job before the caller gives up
 * on a job that has not started yet. The values are deliberately larger than
 * the Rust-side reply bounds (init 60 s, tune 10 s, lock 5 s, stream 5 s): the
 * server's own timeout stays the reported one, and this is the backstop that
 * keeps a wedged owner from parking a caller forever. */
static uint32_t job_timeout_ms(int kind)
{
    switch (kind) {
    case XIT_FFI_JOB_INIT:
        return 65000u;
    case XIT_FFI_JOB_TUNE:
        return 15000u;
    case XIT_FFI_JOB_LOCK:
        return 6000u;
    case XIT_FFI_JOB_STREAM_START:
    case XIT_FFI_JOB_STREAM_STOP:
        return 3000u;
    /* [FIX4] A scan begin may replay the 167-step session open on the real
     * device; a scan channel is the 1.2 s acquisition plus one tune and one
     * status block, and the fake fixtures are bounded below this. */
    case XIT_FFI_JOB_SCAN_BEGIN:
        return 15000u;
    case XIT_FFI_JOB_SCAN_CHANNEL:
        /* [FIX5] A satellite entry is the longer cold tune plus the 3 s
         * acquisition plus one status block. */
        return 15000u;
    case XIT_FFI_JOB_SCAN_CAPTURE:
        return 12000u;
    case XIT_FFI_JOB_LIVE_SERVICES:
        return 3000u;
    default:
        return 5000u;
    }
}

/* Removes a job that has not started yet from the queue. Called with ctx->lock
 * held; the job is on the caller's stack, so once it is unlinked the caller may
 * return without the owner ever touching it. */
static void unlink_job(struct xit_ctx *ctx, struct xit_ffi_job *job)
{
    struct xit_ffi_job *prev = NULL;
    struct xit_ffi_job *cur = ctx->head;

    while (cur != NULL && cur != job) {
        prev = cur;
        cur = cur->next;
    }
    if (cur == NULL) {
        return;
    }
    if (prev == NULL) {
        ctx->head = job->next;
    } else {
        prev->next = job->next;
    }
    if (ctx->tail == job) {
        ctx->tail = prev;
    }
}

static int submit_job(struct xit_ctx *ctx, struct xit_ffi_job *job)
{
    uint64_t deadline_ns =
        mono_ns() + (uint64_t)job_timeout_ms(job->kind) * 1000000ull;
    struct timespec deadline = ctx_deadline(deadline_ns);
    int status;

    (void)pthread_mutex_lock(&ctx->lock);
    if (ctx->shutdown != 0) {
        (void)pthread_mutex_unlock(&ctx->lock);
        return XIT_ERR_CANCELLED;
    }
    job->done = 0;
    job->running = 0;
    job->next = NULL;
    if (job->priority != 0) {
        /* [FIX2D] A stop jumps the queue: it is the one job whose latency the
         * server bounds at under a second, and it must not wait behind a
         * periodic lock refresh that is already queued. */
        job->next = ctx->head;
        ctx->head = job;
        if (ctx->tail == NULL) {
            ctx->tail = job;
        }
    } else if (ctx->tail != NULL) {
        ctx->tail->next = job;
        ctx->tail = job;
    } else {
        ctx->head = job;
        ctx->tail = job;
    }
    (void)pthread_cond_broadcast(&ctx->cond);
    while (job->done == 0) {
        int rc;

        if (job->running != 0) {
            /* The owner is already executing this job: its buffers and its
             * stack are in use, so the caller must keep waiting. */
            (void)pthread_cond_wait(&ctx->cond, &ctx->lock);
            continue;
        }
        rc = pthread_cond_timedwait(&ctx->cond, &ctx->lock, &deadline);
        if (rc == ETIMEDOUT && job->done == 0 && job->running == 0) {
            /* Still queued: take it back and fail the call. Without this a job
             * queued behind a device call that never returns parked the caller
             * (and, for the server, the whole device actor) forever. */
            unlink_job(ctx, job);
            (void)pthread_mutex_unlock(&ctx->lock);
            set_err(ctx, "%s: timed out waiting for the device thread",
                    job_name(job->kind));
            return XIT_ERR_TIMEOUT;
        }
    }
    status = job->status;
    (void)pthread_mutex_unlock(&ctx->lock);
    return status;
}

struct xit_ctx *xit_ffi_impl_open(const char *backend, const char *path,
                                  char *err, size_t err_cap)
{
    struct xit_ctx *ctx;
    struct xit_ffi_fake_opts opts;
    enum xit_ffi_backend kind;
    pthread_attr_t attr;
    size_t ring_bytes;
    int rc;

    if (err != NULL && err_cap != 0u) {
        err[0] = '\0';
    }
    if (backend == NULL) {
        copy_err(err, err_cap, "open: backend is NULL");
        return NULL;
    }
    if (strcmp(backend, "fake") == 0) {
        kind = XIT_FFI_BACKEND_FAKE;
    } else if (strcmp(backend, "libusb") == 0) {
        kind = XIT_FFI_BACKEND_LIBUSB;
    } else {
        copy_err(err, err_cap,
                 "open: unknown backend (expected \"fake\" or \"libusb\")");
        return NULL;
    }

    if (kind == XIT_FFI_BACKEND_LIBUSB) {
#if !defined(XIT_HAVE_LIBUSB)
        copy_err(err, err_cap,
                 "open: libusb backend was not built into this binary");
        return NULL;
#else
        if (path != NULL) {
            copy_err(err, err_cap,
                     "open: the libusb backend takes no path (NULL means "
                     "VID:PID discovery)");
            return NULL;
        }
#endif
    }

    opts.buffers = 0u;
    opts.size = XIT_FFI_FAKE_DEFAULT_SIZE;
    opts.bps = XIT_FFI_FAKE_DEFAULT_BPS;
    opts.size_set = 0;
    if (kind == XIT_FFI_BACKEND_FAKE && parse_fake_path(path, &opts) == 0) {
        copy_err(err, err_cap,
                 "open: bad fake path (expected buffers=N,size=N,bps=N)");
        return NULL;
    }

    ctx = (struct xit_ctx *)calloc(1u, sizeof(*ctx));
    if (ctx == NULL) {
        copy_err(err, err_cap, "open: out of memory");
        return NULL;
    }
    ctx->backend = kind;
    if (kind == XIT_FFI_BACKEND_FAKE) {
        ctx->fake_buffers = opts.buffers;
        ctx->fake_size = opts.size;
        ctx->fake_size_set = opts.size_set;
        ctx->fake_bps = opts.bps;
        ctx->fake_stop_failures = opts.stop_failures;
        ctx->scan_delay_ms = opts.scan_ms;
        ctx->scan_fail_at = opts.scan_fail_at;
        ctx->lock_pat_len = opts.lock_pat_len;
        ctx->fake_psi = opts.psi;
        ctx->fake_psi_phase = opts.psi_phase;
        ctx->fake_psi_phase_set = opts.psi_phase_set;
        ctx->fake_psi_force17 = opts.psi_force17;
        ctx->fake_psi_guide = opts.psi_guide;
        if (opts.lock_pat_len != 0u) {
            (void)memcpy(ctx->lock_pat, opts.lock_pat, opts.lock_pat_len);
        }
        ctx->fake_buf_cap = XIT_FFI_FAKE_BUF_MAX;
        ctx->fake_buf = (uint8_t *)malloc(ctx->fake_buf_cap);
        if (ctx->fake_buf == NULL) {
            ctx_destroy(ctx);
            copy_err(err, err_cap, "open: out of memory (fake buffer)");
            return NULL;
        }
    }

    ring_bytes = ring_capacity_from_env();
    if (xit_ffi_ring_init(&ctx->ring, ring_bytes) == 0) {
        ctx_destroy(ctx);
        copy_err(err, err_cap, "open: cannot allocate the stream ring");
        return NULL;
    }
    ctx->ring_inited = 1;

    if (ctx_sync_init(ctx) == 0) {
        ctx_destroy(ctx);
        copy_err(err, err_cap, "open: cannot initialise thread primitives");
        return NULL;
    }

    if (pthread_attr_init(&attr) != 0) {
        ctx_destroy(ctx);
        copy_err(err, err_cap, "open: cannot initialise thread attributes");
        return NULL;
    }
    (void)pthread_attr_setstacksize(&attr, (size_t)XIT_FFI_OWNER_STACK_BYTES);
    rc = pthread_create(&ctx->thread, &attr, owner_main, ctx);
    (void)pthread_attr_destroy(&attr);
    if (rc != 0) {
        ctx_destroy(ctx);
        copy_err(err, err_cap, "open: cannot start the owner thread");
        return NULL;
    }
    ctx->thread_started = 1;

    (void)pthread_mutex_lock(&ctx->lock);
    while (ctx->open_done == 0) {
        (void)pthread_cond_wait(&ctx->cond, &ctx->lock);
    }
    rc = ctx->open_status;
    if (rc != XIT_OK) {
        copy_err(err, err_cap, ctx->err);
    }
    (void)pthread_mutex_unlock(&ctx->lock);

    if (rc != XIT_OK) {
        ctx_destroy(ctx);
        return NULL;
    }
    return ctx;
}

void xit_ffi_impl_close(struct xit_ctx *ctx)
{
    ctx_destroy(ctx);
}

int xit_ffi_impl_init(struct xit_ctx *ctx, int exact_replay)
{
    struct xit_ffi_job job;

    if (ctx == NULL) {
        return XIT_ERR_ARG;
    }
    clear_err(ctx);
    (void)memset(&job, 0, sizeof(job));
    job.kind = XIT_FFI_JOB_INIT;
    job.exact_replay = (exact_replay != 0) ? 1 : 0;
    return submit_job(ctx, &job);
}

int xit_ffi_impl_tune(struct xit_ctx *ctx, int band, uint64_t freq_hz)
{
    struct xit_ffi_job job;

    if (ctx == NULL) {
        return XIT_ERR_ARG;
    }
    clear_err(ctx);
    (void)memset(&job, 0, sizeof(job));
    job.kind = XIT_FFI_JOB_TUNE;
    job.band = band;
    job.freq_hz = freq_hz;
    return submit_job(ctx, &job);
}

int xit_ffi_impl_lock(struct xit_ctx *ctx, uint8_t *out)
{
    return xit_ffi_impl_lock_page(ctx, out, NULL, NULL);
}

int xit_ffi_impl_lock_page(struct xit_ctx *ctx, uint8_t *out, uint8_t *page,
                           uint32_t *page_len)
{
    struct xit_ffi_job job;
    int rc;

    if (page_len != NULL) {
        *page_len = 0u;
    }
    if (ctx == NULL || (out == NULL && page == NULL)) {
        return XIT_ERR_ARG;
    }
    clear_err(ctx);
    (void)memset(&job, 0, sizeof(job));
    job.kind = XIT_FFI_JOB_LOCK;
    rc = submit_job(ctx, &job);
    if (rc != XIT_OK) {
        return rc;
    }
    if (out != NULL) {
        *out = job.byte_out;
    }
    if (page != NULL) {
        (void)memcpy(page, job.page, sizeof(job.page));
        if (page_len != NULL) {
            *page_len = job.page_len;
        }
    }
    return XIT_OK;
}

int xit_ffi_impl_stream_start(struct xit_ctx *ctx, uint32_t urb_count,
                              uint32_t urb_size)
{
    struct xit_ffi_job job;

    if (ctx == NULL) {
        return XIT_ERR_ARG;
    }
    clear_err(ctx);
    if (ctx->streaming != 0 || ctx->draining != 0) {
        return XIT_ERR_BUSY;
    }
    (void)memset(&job, 0, sizeof(job));
    job.kind = XIT_FFI_JOB_STREAM_START;
    job.urb_count = urb_count;
    job.urb_size = urb_size;
    return submit_job(ctx, &job);
}

int32_t xit_ffi_impl_stream_read(struct xit_ctx *ctx, uint8_t *buf, size_t cap,
                                 uint32_t timeout_ms)
{
    size_t copied = 0u;
    int result;

    if (ctx == NULL) {
        return XIT_ERR_ARG;
    }
    clear_err(ctx);
    if (buf == NULL) {
        return XIT_ERR_ARG;
    }
    /* xit_stream_read returns 0 only for cap == 0 (see xit_ffi.h). */
    if (cap == 0u) {
        return 0;
    }
    if (cap < (size_t)XIT_FFI_RING_PACKET_SIZE) {
        set_err(ctx, "stream read: %s",
                xit_status_name(XIT_ERR_SPACE));
        return XIT_ERR_SPACE;
    }

    result = xit_ffi_ring_read(&ctx->ring, buf, cap, timeout_ms, &copied);
    switch (result) {
    case XIT_FFI_RING_DATA:
        return (int32_t)copied;
    case XIT_FFI_RING_TIMEOUT:
        set_err(ctx, "stream read: %s", xit_status_name(XIT_ERR_TIMEOUT));
        return XIT_ERR_TIMEOUT;
    case XIT_FFI_RING_STOPPED:
        return XIT_ERR_CANCELLED;
    case XIT_FFI_RING_NOT_STARTED:
        return XIT_ERR_BUSY;
    default:
        /* CTX3-2: an unknown ring state is a generic failure, not "buffer too
         * small" (XIT_ERR_SPACE is produced only by the cap < packet-size check
         * above). There is no XIT_ERR_INTERNAL in the frozen core enum.
         * Defensive: xit_ffi_ring_read() returns one of the four cases above. */
        return XIT_ERR_IO;
    }
}

int xit_ffi_impl_stream_stop(struct xit_ctx *ctx)
{
    struct xit_ffi_job job;

    if (ctx == NULL) {
        return XIT_ERR_ARG;
    }
    clear_err(ctx);
    (void)memset(&job, 0, sizeof(job));
    job.kind = XIT_FFI_JOB_STREAM_STOP;
    /* [FIX2D] Head of the queue: the stop's latency is the server's <1 s
     * target, so it must not wait behind a queued command. */
    job.priority = 1;
    return submit_job(ctx, &job);
}

int xit_ffi_impl_stream_stats(struct xit_ctx *ctx, uint64_t *buffers,
                              uint64_t *bytes, uint64_t *fixed, uint64_t *bad,
                              uint64_t *dropped)
{
    if (ctx == NULL) {
        return XIT_ERR_ARG;
    }
    if (buffers == NULL && bytes == NULL && fixed == NULL && bad == NULL &&
        dropped == NULL) {
        return XIT_ERR_ARG;
    }
    /* [FIX2D] Copy the owner's published snapshot; never touch the core stream
     * object and never wait for a device call. The counters are diagnostics, so
     * lagging one pump slice behind is correct and the ABI makes no stronger
     * promise. */
    (void)pthread_mutex_lock(&ctx->stats_lock);
    if (buffers != NULL) {
        *buffers = ctx->stats.buffers;
    }
    if (bytes != NULL) {
        *bytes = ctx->stats.bytes;
    }
    if (fixed != NULL) {
        *fixed = ctx->stats.fixed;
    }
    if (bad != NULL) {
        *bad = ctx->stats.bad;
    }
    if (dropped != NULL) {
        *dropped = ctx->stats.dropped;
    }
    (void)pthread_mutex_unlock(&ctx->stats_lock);
    return XIT_OK;
}

int xit_ffi_impl_card_read(struct xit_ctx *ctx, uint8_t *buf, size_t cap,
                           size_t *n)
{
    struct xit_ffi_job job;
    size_t requested;

    if (ctx == NULL || buf == NULL || n == NULL) {
        return XIT_ERR_ARG;
    }
    clear_err(ctx);
    requested = *n;
    (void)memset(&job, 0, sizeof(job));
    job.kind = XIT_FFI_JOB_CARD_READ;
    job.buf = buf;
    job.cap = cap;
    job.n = requested;
    {
        int rc = submit_job(ctx, &job);

        /* The core reports the needed length on XIT_ERR_SPACE; keep that. When
         * the request was rejected before the core call, *n stays as
         * requested. */
        *n = job.n;
        return rc;
    }
}

int xit_ffi_impl_card_write(struct xit_ctx *ctx, const uint8_t *buf, size_t n)
{
    struct xit_ffi_job job;

    if (ctx == NULL || buf == NULL) {
        return XIT_ERR_ARG;
    }
    clear_err(ctx);
    (void)memset(&job, 0, sizeof(job));
    job.kind = XIT_FFI_JOB_CARD_WRITE;
    job.wbuf = buf;
    job.wlen = n;
    return submit_job(ctx, &job);
}

int xit_ffi_impl_scan_plan(uint32_t index, uint32_t *channel, uint64_t *freq_hz)
{
    uint64_t hz = 0u;
    unsigned ch;
    int rc;

    if (channel == NULL && freq_hz == NULL) {
        return XIT_ERR_ARG;
    }
    if (index >= (uint32_t)XIT_SCAN_TERR_CHANNEL_COUNT) {
        return XIT_ERR_RANGE;
    }
    ch = XIT_SCAN_TERR_FIRST_CHANNEL + (unsigned)index;
    rc = xit_scan_terrestrial_freq_hz(ch, &hz);
    if (rc != XIT_OK) {
        return rc;
    }
    if (channel != NULL) {
        *channel = (uint32_t)ch;
    }
    if (freq_hz != NULL) {
        *freq_hz = hz;
    }
    return XIT_OK;
}

int xit_ffi_impl_scan_begin(struct xit_ctx *ctx)
{
    return xit_ffi_impl_scan_begin_target(ctx, XIT_SCAN_TARGET_TERRESTRIAL);
}

/* [GHOSTDEDUP] The TSID the curated satellite table assigns to one plan entry.
 * Terrestrial entries and satellite entries the table does not know return
 * XIT_ERR_RANGE; the caller keeps its visited-frequency identity then. */
int xit_ffi_impl_scan_plan_tsid(uint32_t target, uint32_t index,
                                uint32_t *tsid)
{
    struct xit_scan_plan_entry entry;
    uint16_t value = 0u;
    int rc;

    if (tsid == NULL) {
        return XIT_ERR_ARG;
    }
    *tsid = 0u;
    if (target >= XIT_SCAN_TARGET_COUNT ||
        index >= (uint32_t)xit_scan_target_count(target)) {
        return XIT_ERR_RANGE;
    }
    if (target == XIT_SCAN_TARGET_TERRESTRIAL) {
        return XIT_ERR_RANGE;
    }
    rc = xit_scan_target_entry(target, index, &entry);
    if (rc != XIT_OK) {
        return rc;
    }
    if (xit_sat_tsid_lookup(entry.wire_field, &value) != XIT_OK) {
        return XIT_ERR_RANGE;
    }
    *tsid = (uint32_t)value;
    return XIT_OK;
}

int xit_ffi_impl_scan_begin_target(struct xit_ctx *ctx, uint32_t target)
{
    struct xit_ffi_job job;

    if (ctx == NULL) {
        return XIT_ERR_ARG;
    }
    if (target >= XIT_SCAN_TARGET_COUNT) {
        return XIT_ERR_ARG;
    }
    clear_err(ctx);
    (void)memset(&job, 0, sizeof(job));
    job.kind = XIT_FFI_JOB_SCAN_BEGIN;
    job.target = target;
    return submit_job(ctx, &job);
}

int xit_ffi_impl_scan_target_count(uint32_t target, uint32_t *count)
{
    unsigned total;

    if (count == NULL) {
        return XIT_ERR_ARG;
    }
    total = xit_scan_target_count(target);
    if (total == 0u) {
        *count = 0u;
        return XIT_ERR_ARG;
    }
    *count = (uint32_t)total;
    return XIT_OK;
}

int xit_ffi_impl_scan_target_plan(uint32_t target, uint32_t index,
                                  uint32_t *channel, uint64_t *freq_hz,
                                  uint32_t *wire_field, char *label,
                                  size_t label_cap)
{
    struct xit_scan_plan_entry entry;
    int rc;

    if (label == NULL || label_cap == 0u) {
        return XIT_ERR_ARG;
    }
    label[0] = '\0';
    rc = xit_scan_target_entry(target, index, &entry);
    if (rc != XIT_OK) {
        return rc;
    }
    if (channel != NULL) {
        *channel = (uint32_t)entry.channel;
    }
    if (freq_hz != NULL) {
        *freq_hz = entry.freq_hz;
    }
    if (wire_field != NULL) {
        *wire_field = entry.wire_field;
    }
    (void)snprintf(label, label_cap, "%s", entry.label);
    return XIT_OK;
}

/* Shared body of the FIX4 channel call and the FIX5 entry call: the outputs
 * are zeroed on every failure path so the caller cannot record a row after a
 * negative return. */
static int scan_entry_submit(struct xit_ctx *ctx, uint32_t target,
                             uint32_t index, uint32_t *lock, uint32_t *agc,
                             uint32_t *acquire_ms, uint32_t *error_step,
                             int32_t *error_status,
                             uint32_t *error_device_status, uint8_t *page,
                             uint32_t *page_len)
{
    struct xit_ffi_job job;
    int rc;

    if (lock != NULL) {
        *lock = XIT_SCAN_LOCK_NO_SIGNAL;
    }
    if (agc != NULL) {
        *agc = UINT32_MAX;
    }
    if (acquire_ms != NULL) {
        *acquire_ms = UINT32_MAX;
    }
    if (error_step != NULL) {
        *error_step = XIT_SCAN_STEP_NONE;
    }
    if (error_status != NULL) {
        *error_status = XIT_OK;
    }
    if (error_device_status != NULL) {
        *error_device_status = 0u;
    }
    if (page_len != NULL) {
        *page_len = 0u;
    }
    if (ctx == NULL) {
        return XIT_ERR_ARG;
    }
    clear_err(ctx);
    (void)memset(&job, 0, sizeof(job));
    job.kind = XIT_FFI_JOB_SCAN_CHANNEL;
    job.target = target;
    job.index = index;
    rc = submit_job(ctx, &job);
    if (rc != XIT_OK) {
        return rc;
    }
    if (lock != NULL) {
        *lock = (uint32_t)job.scan_row.locked;
    }
    if (agc != NULL) {
        *agc = (job.scan_row.have_agc != 0u) ? (uint32_t)job.scan_row.agc
                                            : UINT32_MAX;
    }
    if (acquire_ms != NULL) {
        *acquire_ms = (job.scan_row.locked == XIT_SCAN_LOCK_LOCKED &&
                       job.scan_row.have_acquire_ms != 0u)
                          ? (uint32_t)job.scan_row.acquire_ms
                          : UINT32_MAX;
    }
    if (error_step != NULL) {
        *error_step = (uint32_t)job.scan_row.error_step;
    }
    if (error_status != NULL) {
        *error_status = (int32_t)job.scan_row.error_status;
    }
    if (error_device_status != NULL) {
        *error_device_status = (uint32_t)job.scan_row.error_device_status;
    }
    if (page != NULL && job.scan_row.have_lock_page != 0u) {
        (void)memcpy(page, job.scan_row.lock_page,
                     sizeof(job.scan_row.lock_page));
        if (page_len != NULL) {
            *page_len = (uint32_t)sizeof(job.scan_row.lock_page);
        }
    }
    return XIT_OK;
}

int xit_ffi_impl_scan_channel(struct xit_ctx *ctx, uint32_t channel,
                              uint32_t *lock, uint32_t *agc,
                              uint32_t *acquire_ms, uint32_t *error_step,
                              int32_t *error_status,
                              uint32_t *error_device_status)
{
    if (channel < XIT_SCAN_TERR_FIRST_CHANNEL ||
        channel > XIT_SCAN_TERR_LAST_CHANNEL) {
        return XIT_ERR_RANGE;
    }
    return scan_entry_submit(ctx, XIT_SCAN_TARGET_TERRESTRIAL,
                             channel - XIT_SCAN_TERR_FIRST_CHANNEL, lock, agc,
                             acquire_ms, error_step, error_status,
                             error_device_status, NULL, NULL);
}

int xit_ffi_impl_scan_entry(struct xit_ctx *ctx, uint32_t target,
                            uint32_t index, uint32_t *lock, uint32_t *agc,
                            uint32_t *acquire_ms, uint32_t *error_step,
                            int32_t *error_status,
                            uint32_t *error_device_status)
{
    if (target >= XIT_SCAN_TARGET_COUNT) {
        return XIT_ERR_ARG;
    }
    if (index >= xit_scan_target_count(target)) {
        return XIT_ERR_RANGE;
    }
    return scan_entry_submit(ctx, target, index, lock, agc, acquire_ms,
                             error_step, error_status, error_device_status,
                             NULL, NULL);
}

int xit_ffi_impl_scan_entry_page(struct xit_ctx *ctx, uint32_t target,
                                 uint32_t index, uint32_t *lock,
                                 uint32_t *agc, uint32_t *acquire_ms,
                                 uint32_t *error_step, int32_t *error_status,
                                 uint32_t *error_device_status, uint8_t *page,
                                 uint32_t *page_len)
{
    if (target >= XIT_SCAN_TARGET_COUNT) {
        return XIT_ERR_ARG;
    }
    if (index >= xit_scan_target_count(target)) {
        return XIT_ERR_RANGE;
    }
    return scan_entry_submit(ctx, target, index, lock, agc, acquire_ms,
                             error_step, error_status, error_device_status,
                             page, page_len);
}

/* [EPG] The one capture implementation: xit_scan_capture() is this with
 * events == NULL, so the tuning/dwell/copy semantics cannot drift between the
 * two entry points. */
static int scan_capture_common(struct xit_ctx *ctx, void *services,
                               uint32_t cap, uint32_t *count, uint32_t *tsid,
                               uint32_t *have_tsid, uint32_t *elapsed_ms,
                               void *events, uint32_t event_cap,
                               uint32_t *event_count, uint32_t *event_seen)
{
    struct xit_ffi_job job;
    int rc;

    if (count != NULL) {
        *count = 0u;
    }
    if (tsid != NULL) {
        *tsid = 0u;
    }
    if (have_tsid != NULL) {
        *have_tsid = 0u;
    }
    if (elapsed_ms != NULL) {
        *elapsed_ms = 0u;
    }
    if (event_count != NULL) {
        *event_count = 0u;
    }
    if (event_seen != NULL) {
        *event_seen = 0u;
    }
    if (ctx == NULL || services == NULL || cap == 0u) {
        return XIT_ERR_ARG;
    }
    if (events != NULL && event_cap == 0u) {
        return XIT_ERR_ARG;
    }
    clear_err(ctx);
    (void)memset(&job, 0, sizeof(job));
    job.kind = XIT_FFI_JOB_SCAN_CAPTURE;
    job.services = services;
    job.services_cap = cap;
    job.events = events;
    job.events_cap = event_cap;
    rc = submit_job(ctx, &job);
    if (rc != XIT_OK) {
        return rc;
    }
    if (count != NULL) {
        *count = job.service_count;
    }
    if (tsid != NULL) {
        *tsid = job.tsid;
    }
    if (have_tsid != NULL) {
        *have_tsid = job.have_tsid;
    }
    if (elapsed_ms != NULL) {
        *elapsed_ms = job.elapsed_ms;
    }
    if (event_count != NULL) {
        *event_count = job.event_count;
    }
    if (event_seen != NULL) {
        *event_seen = job.event_seen;
    }
    return XIT_OK;
}

int xit_ffi_impl_scan_capture(struct xit_ctx *ctx, void *services,
                              uint32_t cap, uint32_t *count, uint32_t *tsid,
                              uint32_t *have_tsid, uint32_t *elapsed_ms)
{
    return scan_capture_common(ctx, services, cap, count, tsid, have_tsid,
                               elapsed_ms, NULL, 0u, NULL, NULL);
}

int xit_ffi_impl_scan_capture_guide(struct xit_ctx *ctx, void *services,
                                    uint32_t cap, uint32_t *count,
                                    uint32_t *tsid, uint32_t *have_tsid,
                                    uint32_t *elapsed_ms, void *events,
                                    uint32_t event_cap, uint32_t *event_count,
                                    uint32_t *event_seen)
{
    return scan_capture_common(ctx, services, cap, count, tsid, have_tsid,
                               elapsed_ms, events, event_cap, event_count,
                               event_seen);
}

int xit_ffi_impl_live_services(struct xit_ctx *ctx, void *services,
                               uint32_t cap, uint32_t *count, uint32_t *tsid,
                               uint32_t *have_tsid)
{
    struct xit_ffi_job job;
    int rc;

    if (count != NULL) {
        *count = 0u;
    }
    if (tsid != NULL) {
        *tsid = 0u;
    }
    if (have_tsid != NULL) {
        *have_tsid = 0u;
    }
    if (ctx == NULL || services == NULL || cap == 0u) {
        return XIT_ERR_ARG;
    }
    clear_err(ctx);
    (void)memset(&job, 0, sizeof(job));
    job.kind = XIT_FFI_JOB_LIVE_SERVICES;
    job.services = services;
    job.services_cap = cap;
    rc = submit_job(ctx, &job);
    if (rc != XIT_OK) {
        return rc;
    }
    if (count != NULL) {
        *count = job.service_count;
    }
    if (tsid != NULL) {
        *tsid = job.tsid;
    }
    if (have_tsid != NULL) {
        *have_tsid = job.have_tsid;
    }
    return XIT_OK;
}

int xit_ffi_impl_live_programs(struct xit_ctx *ctx, void *programs,
                               uint32_t cap, uint32_t *count)
{
    struct xit_ffi_job job;
    int rc;

    if (count != NULL) {
        *count = 0u;
    }
    if (ctx == NULL || programs == NULL || cap == 0u) {
        return XIT_ERR_ARG;
    }
    clear_err(ctx);
    (void)memset(&job, 0, sizeof(job));
    job.kind = XIT_FFI_JOB_LIVE_SERVICES;
    job.programs = programs;
    job.programs_cap = cap;
    rc = submit_job(ctx, &job);
    if (rc != XIT_OK) {
        return rc;
    }
    if (count != NULL) {
        *count = job.program_count;
    }
    return XIT_OK;
}

int xit_ffi_impl_live_guide(struct xit_ctx *ctx, uint32_t since, void *events,
                            uint32_t event_cap, uint32_t *event_count,
                            uint32_t *last_seq)
{
    struct xit_ffi_job job;
    int rc;

    if (event_count != NULL) {
        *event_count = 0u;
    }
    if (last_seq != NULL) {
        *last_seq = since;
    }
    if (ctx == NULL || events == NULL || event_cap == 0u) {
        return XIT_ERR_ARG;
    }
    clear_err(ctx);
    (void)memset(&job, 0, sizeof(job));
    job.kind = XIT_FFI_JOB_LIVE_GUIDE;
    job.events = events;
    job.events_cap = event_cap;
    job.since = since;
    rc = submit_job(ctx, &job);
    if (rc != XIT_OK) {
        return rc;
    }
    if (event_count != NULL) {
        *event_count = job.event_count;
    }
    if (last_seq != NULL) {
        *last_seq = job.last_seq;
    }
    return XIT_OK;
}

const char *xit_ffi_impl_last_error(struct xit_ctx *ctx)
{
    return (ctx != NULL) ? ctx->err : "no context";
}
