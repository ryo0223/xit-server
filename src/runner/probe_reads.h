/* probe_reads.h - PROBE-READS: post-init XDATA reads + the 0xF424 watch.
 *
 * One opt-in diagnostic mode of the runner (--probe-reads). It answers three
 * questions left open by FW-TUNE-ANALYSIS.md section 7:
 *
 *   1. what the chip-ID gate inputs read AFTER the init replay
 *      (0x4979, 0x49E8, and the firmware flag 0x4910 they produce);
 *   2. what the shared 0xF424 address-phase bit reads at the instant of the
 *      18-byte 0x03c0 terrestrial tune write;
 *   3. how 0xF424 (or, in v2, a caller-selected XDATA address) behaves after
 *      that write, together with the lock byte / AGC / status page.
 *
 * [PROBE2] The watch is now configurable (--watch-secs, --watch-addr) and is
 * paced: it samples the established five-byte status block every 250 ms
 * (STATUS-WATCH) while polling the watch address every 10 ms. With the new
 * flags absent the duration is still 300 ms and the address still 0xF424.
 *
 * [PROBE3] Three scheduling controls on the watch, all relative to the watch
 * anchor (the PRE-TUNE read, t=0):
 *
 *   --status-interval-ms N  0..10000; 0 = endpoint-only (no STATUS-WATCH at
 *                           all during the watch; FINAL still reads the status
 *                           block exactly once). Default 250.
 *   --insert-status-at-ms N 0..watch duration; one STATUS-INSERT, taken at the
 *                           first 10 ms poll opportunity at or after +N ms.
 *                           The insert occupies that poll slot, so two runs
 *                           that differ only by the insert have the same poll
 *                           grid and the same poll count minus the one replaced
 *                           poll. Default off.
 *   --silent-after-ms N     0..watch duration; after +N ms the watch issues no
 *                           device command at all (polls, status samples and
 *                           inserts included), logs WATCH-SILENCE and sleeps
 *                           out the remainder. FINAL still runs. Default off.
 *
 * The 10 ms poll slot is the scheduler's granularity: status deadlines and the
 * insert deadline are serviced at the first slot at or after them, never as a
 * catch-up burst. Every line carries its actual t=+S.mmm ms, so the schedule is
 * auditable from the transcript.
 *
 * [PROBE4] Two endpoint additions: --endpoint-double-read reads the FINAL status
 * block twice, 100 ms apart (FINAL-STATUS-1/2/AGREE). --stream-after-watch is
 * the raw TS observation, implemented in probe_stream.{c,h}; it skips FINAL and
 * the endpoint status block entirely, so this module's FINAL path is not used
 * in that mode.
 *
 * [TAKEOVER] --takeover reuses the exact same four-read set, but the runner
 * calls it before OUR tune with no init replay and no session open, so the
 * reads observe the vendor application's live session. The only difference in
 * this module is the label: POST-TAKEOVER instead of POST-INIT. The read
 * addresses, order, framing and return value are unchanged.
 *
 * Every probe read is one READ_MEM command (cmd 0x00, args [n=1][space=0x02]
 * [addr32]), the same plain XDATA read the vendor init trace uses for its 0x49xx
 * reads (artifacts/xit-init-trace.txt lines 18-23: `READ_MEM 010200004979`). It
 * is not a 0x03xx register-window access, so the probe's own reads cannot toggle
 * the 0xF424 doorbell it is measuring. The 250 ms status block is the exception
 * the brief accepts: it is the minitune sequence, and its own f424=01/00
 * brackets are part of the traffic it measures.
 *
 * The 18-byte write lives inside the core tune body, so the two bracketing
 * reads are installed as the xit_tune_probe hooks on the device
 * (xit_device.h). With no probe installed the tune body is unchanged.
 */
#ifndef XIT_PROBE_READS_H
#define XIT_PROBE_READS_H

#include <stdint.h>
#include <stdio.h>

#include "xit/xit_device.h"
#include "xit/xit_tune.h"

#ifdef __cplusplus
extern "C" {
#endif

/* XDATA addresses under observation (16-bit addresses on the wire). */
#define XIT_PROBE_ADDR_CHIPID 0x4979u
#define XIT_PROBE_ADDR_DEMODID 0x49E8u
#define XIT_PROBE_ADDR_GATE 0x4910u
#define XIT_PROBE_ADDR_F424 0xF424u

/* The watch window: from the PRE-TUNE read until this many ms after it. The
 * PRE read is the last operation before the block write, so the window covers
 * the write plus the watch duration. [PROBE2] The duration is now a CLI option
 * (--watch-secs); 300 ms stays the default, exactly as in v1. */
#define XIT_PROBE_WATCH_MS 300u
#define XIT_PROBE_WATCH_MS_MIN 300u
#define XIT_PROBE_WATCH_MS_MAX 30000u

/* [PROBE2] Cadence inside the watch. The v1 loop polled as fast as the
 * transport answered, which was right for a fixed 300 ms window but would
 * produce tens of thousands of lines over a multi-second window and would leave
 * the dry run (a fake that answers in microseconds) with no wall-clock duration
 * at all. The loop is therefore paced: one poll every 10 ms - the established
 * ~10 ms lock-poll cadence - and one status-page block every 250 ms. */
#define XIT_PROBE_POLL_INTERVAL_MS 10u
#define XIT_PROBE_STATUS_INTERVAL_MS 250u

/* [PROBE3] --status-interval-ms range. 0 is the endpoint-only arm: no
 * STATUS-WATCH at all during the watch. */
#define XIT_PROBE_STATUS_INTERVAL_MS_MAX 10000u

/* Bound on the poll loop. The deadline binds (the loop sleeps between polls);
 * the cap only guards a clock that stalls. xit_probe_poll_cap() derives the
 * caller's cap from the requested duration, so a longer watch is never cut
 * short by it; this constant is the fallback for a zero cap. */
#define XIT_PROBE_REAL_MAX_POLLS 100000u

/* [PROBE4] --endpoint-double-read: the two FINAL status block reads are
 * start-to-start 100 ms apart. If the first block itself takes longer than
 * that, the second starts immediately after it and the printed t= fields show
 * the actual gap; no extra sleep is inserted. */
#define XIT_PROBE_DOUBLE_READ_GAP_MS 100u

struct xit_probe_reads {
    struct xit_device *dev;
    FILE *out;
    uint32_t watch_ms;
    uint32_t max_polls;
    /* [PROBE2] The address the watch polls. PRE/POST-TUNE and FINAL stay on
     * 0xF424; only the watch loop is redirected (neutral-address control). */
    uint32_t watch_addr;

    /* [TAKEOVER] When set, the same four reads are labelled POST-TAKEOVER
     * because the runner performs them before our tune on a device the vendor
     * application initialised. Default 0: POST-INIT, byte-identical to v4. */
    int takeover;

    /* POST-INIT (POST-TAKEOVER under --takeover) */
    uint8_t post_init_chipid;
    uint8_t post_init_demodid;
    uint8_t post_init_gate;
    uint8_t post_init_f424;
    int have_post_init;

    /* tune bracket */
    uint8_t pre_tune_f424;
    uint8_t post_tune_f424;
    int have_pre_tune;
    int have_post_tune;

    /* FINAL */
    uint8_t final_demodid;
    uint8_t final_gate;
    uint8_t final_f424;
    int have_final;

    /* [PROBE4] --endpoint-double-read. The normal FINAL path reads the status
     * block twice, 100 ms apart, and prints both as FINAL-STATUS-1/2. Both
     * results are kept so a caller can compare them without parsing the log.
     * Default off: one block, exactly as PROBE3. */
    int endpoint_double_read;
    struct xit_lock_status final_status1;
    struct xit_lock_status final_status2;
    int have_final_status1;
    int have_final_status2;
    uint64_t t_final_status1_us;
    uint64_t t_final_status2_us;

    /* watch bookkeeping */
    uint64_t t_anchor_us;   /* PRE read start: t=0 of the watch */
    uint64_t t_watch_end_us;
    uint64_t t_next_status_us;
    int last_value;         /* -1 before the first value */
    uint32_t polls;         /* poll intervals after interval 0 */
    uint32_t transitions;
    int cap_reached;
    int aborted;

    /* [PROBE2] STATUS-WATCH samples (the established five-byte status block). */
    uint32_t status_samples;
    uint32_t status_errors;
    struct xit_lock_status last_status;
    int have_last_status;

    /* [PROBE3] The scheduling controls. All times are ms after t_anchor_us.
     * status_interval_ms == 0 means endpoint-only (no STATUS-WATCH at all).
     * insert_status is a one-shot extra status block at the first poll slot at
     * or after insert_status_ms; it replaces that slot's poll. silent_after is
     * a one-shot boundary after which no device command is issued. */
    uint32_t status_interval_ms;
    int insert_status;
    uint32_t insert_status_ms;
    int insert_done;
    uint32_t inserts;
    int silent_after;
    uint32_t silent_after_ms;
    int silence_started;
    uint64_t t_silence_us;

    uint32_t polls_skipped; /* slots skipped because a block overran its slot */

    /* Every status-block read issued: STATUS-WATCH samples + STATUS-INSERTs +
     * the one FINAL block. The endpoint-only arm is therefore 1, not 0. */
    uint32_t status_blocks;

    uint32_t reads;         /* every probe read issued */
    int error;              /* first failing status, XIT_OK if none */
};

/* Initialises the object and binds it to `dev`/`out`. Sends no frame. The
 * watch defaults to 300 ms on 0xF424; xit_probe_reads_set_watch() overrides
 * both before the tune. */
void xit_probe_reads_init(struct xit_probe_reads *p, struct xit_device *dev,
                          FILE *out, uint32_t max_polls);

/* [PROBE2] Sets the watch duration (ms, 300..30000) and polled address
 * (0x0000..0xFFFF). Values outside those bounds are refused and leave the
 * current settings unchanged; returns XIT_OK on success. */
int xit_probe_reads_set_watch(struct xit_probe_reads *p, uint32_t watch_ms,
                              uint32_t watch_addr);

/* [PROBE2] The poll cap for a requested duration: enough intervals for the
 * whole window at XIT_PROBE_POLL_INTERVAL_MS plus slack for the status blocks. */
uint32_t xit_probe_poll_cap(uint32_t watch_ms);

/* [PROBE3] Sets the watch schedule. `status_interval_ms` is 0..10000 (0 =
 * endpoint-only). `insert_status`/`silent_after` are on/off; their times are
 * 0..watch_ms. An insert at or after the silence boundary can never fire, so
 * that combination is refused (XIT_ERR_ARG), as is any out-of-range value; on
 * failure every current setting is left unchanged. Call after
 * xit_probe_reads_set_watch(). */
int xit_probe_reads_set_schedule(struct xit_probe_reads *p,
                                 uint32_t status_interval_ms,
                                 int insert_status, uint32_t insert_status_ms,
                                 int silent_after, uint32_t silent_after_ms);

/* [PROBE3] True when the schedule is not the v2 default (250 ms status, no
 * insert, no silence). The extra WATCH-CONFIG line and the end-line counters
 * are printed only then, so a default run's log is byte-identical to v2. */
int xit_probe_schedule_nondefault(const struct xit_probe_reads *p);

/* [PROBE4] Enables the endpoint double-read (on != 0) or restores the single
 * FINAL status block (on == 0). Default off; affects only xit_probe_final(). */
int xit_probe_reads_set_double_read(struct xit_probe_reads *p, int on);

/* [TAKEOVER] Selects the POST-TAKEOVER label for the four pre-tune reads
 * (on != 0) or the default POST-INIT label (on == 0). Changes no address, no
 * order and no frame; the runner calls it before xit_probe_post_init(). */
int xit_probe_reads_set_takeover(struct xit_probe_reads *p, int on);

/* The xit_tune_probe callbacks. Install them with
 *   hooks.before_tune_write = xit_probe_before_tune_write;
 *   hooks.after_tune_write  = xit_probe_after_tune_write;
 *   hooks.ctx = &probe;
 *   xit_device_set_tune_probe(dev, &hooks);
 * `before` records t=0, reads 0xF424 (PRE-TUNE) and opens interval 0.
 * `after` reads 0xF424 (POST-TUNE), closes interval 0 as the one that contains
 * the block write, then runs the paced watch: a status-page sample immediately
 * (when status_interval_ms != 0) and then at the first 10 ms slot at or after
 * each interval deadline; one poll of `watch_addr` in every 10 ms slot not
 * taken by a status sample or the one-shot insert; the silence boundary stops
 * all device traffic for the rest of the watch. The loop ends at the watch
 * duration or the poll cap. */
void xit_probe_before_tune_write(void *ctx, struct xit_device *dev);
void xit_probe_after_tune_write(void *ctx, struct xit_device *dev);

/* POST-INIT: 0x4979, 0x49E8, 0x4910, 0xF424, in that order. Every read is
 * attempted even when an earlier one failed; returns the first failing status.
 * [TAKEOVER] The same four reads, labelled POST-TAKEOVER. */
int xit_probe_post_init(struct xit_probe_reads *p);

/* FINAL: 0x49E8, 0x4910, 0xF424, then the established lock-status block
 * (lock byte + five-byte status page). `st` receives the status block. Returns
 * the first failing status (the status block's own status if it failed).
 * [PROBE4] With the endpoint double-read enabled the status block is read twice,
 * 100 ms apart (start-to-start), and printed as FINAL-STATUS-1 and
 * FINAL-STATUS-2 followed by FINAL-STATUS-AGREE; `st` is then the first read. */
int xit_probe_final(struct xit_probe_reads *p, struct xit_lock_status *st);

/* Prints the compact three-line summary used by a bench log. */
void xit_probe_print_summary(const struct xit_probe_reads *p);

#ifdef __cplusplus
}
#endif

#endif /* XIT_PROBE_READS_H */
