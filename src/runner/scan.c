/* scan.c - [FIX3] the terrestrial channel scan (channels 13..52): the runner's
 * 40-channel loop and its serialisers.
 *
 * [FIX4] The per-channel composition moved to src/core/xit_scan.c so the C ABI
 * layer runs exactly the same sequence behind the FFI. This file keeps the
 * runner's part: one call per channel, the progress line, the final table and
 * the JSON document.
 *
 * One scan is one device session: the caller has already run init and the
 * session-open replay, and this file only tunes and reads. No warm retune and
 * no stream start are issued between channels.
 */
#include "scan.h"

#include <string.h>

#include "xit/xit_config.h"
#include "xit/xit_log.h"
#include "xit/xit_tune_tsid.h"
#include "posix_time.h"

/* The core helper takes its clock through a context pointer; the runner's
 * posix_time entry point takes none. */
static uint32_t scan_now_ms(void *clock_ctx)
{
    (void)clock_ctx;
    return xit_posix_now_ms();
}

int xit_scan_run(struct xit_device *dev, const struct xit_scan_config *cfg,
                 struct xit_scan_result *rows, size_t cap, size_t *count,
                 unsigned *failed_channel)
{
    struct xit_scan_channel_config channel_cfg;
    FILE *progress = NULL;
    unsigned channel;
    size_t done = 0u;

    if (dev == NULL || rows == NULL || count == NULL) {
        return XIT_ERR_ARG;
    }
    *count = 0u;
    if (failed_channel != NULL) {
        *failed_channel = 0u;
    }
    if (cap < (size_t)XIT_SCAN_TERR_CHANNEL_COUNT) {
        return XIT_ERR_SPACE;
    }

    (void)memset(&channel_cfg, 0, sizeof(channel_cfg));
    channel_cfg.window_ms = XIT_SCAN_ACQUIRE_WINDOW_MS;
    channel_cfg.interval_ms = XIT_SCAN_ACQUIRE_INTERVAL_MS;
    channel_cfg.skip_preamble = 1u;
    channel_cfg.pretune_delays = 1u;
    if (cfg != NULL) {
        if (cfg->window_ms != 0u) {
            channel_cfg.window_ms = cfg->window_ms;
        }
        if (cfg->interval_ms != 0u) {
            channel_cfg.interval_ms = cfg->interval_ms;
        }
        channel_cfg.settle_ms = cfg->settle_ms;
        channel_cfg.skip_preamble = (cfg->skip_preamble != 0u) ? 1u : 0u;
        channel_cfg.pretune_delays = (cfg->pretune_delays != 0u) ? 1u : 0u;
        progress = cfg->progress;
    }

    for (channel = XIT_SCAN_TERR_FIRST_CHANNEL;
         channel <= XIT_SCAN_TERR_LAST_CHANNEL; channel++) {
        struct xit_scan_result row;
        int rc;

        rc = xit_scan_channel_run(dev, channel, &channel_cfg, scan_now_ms,
                                  NULL, &row);
        if (rc != XIT_OK) {
            /* Caller errors only: the per-channel device errors are rows. */
            if (failed_channel != NULL) {
                *failed_channel = channel;
            }
            return rc;
        }

        rows[done] = row;
        done++;
        *count = done;
        if (row.locked == XIT_SCAN_LOCK_ERROR && failed_channel != NULL &&
            *failed_channel == 0u) {
            *failed_channel = channel;
        }

        if (progress != NULL) {
            char agc[8];
            char acquire[32];
            char note[128];

            note[0] = '\0';
            if (row.locked == XIT_SCAN_LOCK_LOCKED) {
                (void)snprintf(agc, sizeof(agc), "0x%02x", (unsigned)row.agc);
                (void)snprintf(acquire, sizeof(acquire), "%u ms",
                               (unsigned)row.acquire_ms);
            } else {
                (void)snprintf(agc, sizeof(agc), "-");
                (void)snprintf(acquire, sizeof(acquire), "-");
            }
            if (row.locked == XIT_SCAN_LOCK_ERROR) {
                (void)snprintf(note, sizeof(note), "  %s: %s",
                               xit_scan_error_step_name((int)row.error_step),
                               xit_status_name(row.error_status));
            }
            (void)fprintf(progress,
                          "scan ch %u/%u  %llu Hz  %-9s  agc %-4s  "
                          "acquire %s%s\n",
                          channel, XIT_SCAN_TERR_LAST_CHANNEL,
                          (unsigned long long)row.freq_hz,
                          xit_scan_lock_name((int)row.locked), agc, acquire,
                          note);
            (void)fflush(progress);
        }
    }
    return XIT_OK;
}

int xit_scan_write_json(FILE *out, const struct xit_scan_result *rows,
                        size_t count)
{
    size_t i;

    if (out == NULL || (rows == NULL && count != 0u)) {
        return XIT_ERR_ARG;
    }
    (void)fputs("[\n", out);
    for (i = 0u; i < count; i++) {
        const struct xit_scan_result *row = &rows[i];

        (void)fprintf(out,
                      "  {\"channel\":%u,\"freq_hz\":%llu,\"lock\":\"%s\","
                      "\"agc\":",
                      row->channel, (unsigned long long)row->freq_hz,
                      xit_scan_lock_name((int)row->locked));
        if (row->have_agc != 0u) {
            (void)fprintf(out, "%u", (unsigned)row->agc);
        } else {
            (void)fputs("null", out);
        }
        (void)fputs(",\"acquire_ms\":", out);
        if (row->locked == XIT_SCAN_LOCK_LOCKED &&
            row->have_acquire_ms != 0u) {
            (void)fprintf(out, "%u", (unsigned)row->acquire_ms);
        } else {
            (void)fputs("null", out);
        }
        if (row->locked == XIT_SCAN_LOCK_ERROR) {
            (void)fprintf(out,
                          ",\"error\":{\"step\":\"%s\",\"status\":%d,"
                          "\"device_status\":%u,\"name\":\"%s\"}",
                          xit_scan_error_step_name((int)row->error_step),
                          row->error_status,
                          (unsigned)row->error_device_status,
                          xit_status_name(row->error_status));
        }
        (void)fputs((i + 1u < count) ? "},\n" : "}\n", out);
    }
    (void)fputs("]\n", out);
    return (ferror(out) != 0) ? XIT_ERR_IO : XIT_OK;
}

void xit_scan_print_table(FILE *out, const struct xit_scan_result *rows,
                          size_t count)
{
    size_t i;

    if (out == NULL || (rows == NULL && count != 0u)) {
        return;
    }
    (void)fprintf(out, "%-7s  %-11s  %-10s  %-4s  %-10s  %s\n", "channel",
                  "freq_hz", "lock", "agc", "acquire_ms", "note");
    for (i = 0u; i < count; i++) {
        const struct xit_scan_result *row = &rows[i];
        char agc[8];
        char acquire[32];
        char note[128];

        if (row->have_agc != 0u) {
            (void)snprintf(agc, sizeof(agc), "0x%02x", (unsigned)row->agc);
        } else {
            (void)snprintf(agc, sizeof(agc), "-");
        }
        if (row->locked == XIT_SCAN_LOCK_LOCKED &&
            row->have_acquire_ms != 0u) {
            (void)snprintf(acquire, sizeof(acquire), "%u",
                           (unsigned)row->acquire_ms);
        } else {
            (void)snprintf(acquire, sizeof(acquire), "-");
        }
        if (row->locked == XIT_SCAN_LOCK_ERROR) {
            (void)snprintf(note, sizeof(note), "%s: %s",
                           xit_scan_error_step_name((int)row->error_step),
                           xit_status_name(row->error_status));
        } else {
            (void)snprintf(note, sizeof(note), "-");
        }
        (void)fprintf(out, "%-7u  %-11llu  %-10s  %-4s  %-10s  %s\n",
                      row->channel, (unsigned long long)row->freq_hz,
                      xit_scan_lock_name((int)row->locked), agc, acquire, note);
    }
}

void xit_scan_print_summary(FILE *out, const struct xit_scan_result *rows,
                            size_t count)
{
    size_t i;
    size_t locked = 0u;
    size_t errors = 0u;

    if (out == NULL || (rows == NULL && count != 0u)) {
        return;
    }
    for (i = 0u; i < count; i++) {
        if (rows[i].locked == XIT_SCAN_LOCK_LOCKED) {
            locked++;
        } else if (rows[i].locked == XIT_SCAN_LOCK_ERROR) {
            errors++;
        }
    }
    (void)fprintf(out, "scan summary      %zu channel(s): %zu locked, %zu "
                       "no_signal, %zu error\n",
                  count, locked, count - locked - errors, errors);
}

/* --- [FIX5] the per-target plan walk and the service rows ------------------- */

static int scan_capture_elapsed(uint32_t *elapsed_ms, uint32_t t0)
{
    if (elapsed_ms != NULL) {
        *elapsed_ms = xit_posix_now_ms() - t0;
    }
    return XIT_OK;
}

int xit_scan_capture_ring(struct xit_stream_ring *ring,
                          xit_scan_pump_fn pump, void *pump_ctx,
                          uint32_t cap_ms, struct xit_psi_result *out,
                          uint32_t *elapsed_ms)
{
    struct xit_psi psi;
    uint8_t chunk[XIT_TS_PACKET_SIZE * 4u];
    uint32_t t0;
    int rc = XIT_OK;

    if (ring == NULL || out == NULL) {
        return XIT_ERR_ARG;
    }
    xit_psi_init(&psi);
    t0 = xit_posix_now_ms();
    for (;;) {
        size_t n;

        while ((n = xit_ring_read(ring, chunk, sizeof(chunk))) > 0u) {
            xit_psi_feed(&psi, chunk, n);
        }
        if (xit_psi_complete(&psi) != 0) {
            break;
        }
        if ((uint32_t)(xit_posix_now_ms() - t0) >= cap_ms) {
            break;
        }
        if (pump != NULL) {
            (void)pump(pump_ctx, 20u);
        } else {
            xit_posix_sleep_ms(5u);
        }
    }
    /* One last drain: the pump's final delivery may have completed the tables
     * after the completeness check above. */
    {
        size_t n;

        while ((n = xit_ring_read(ring, chunk, sizeof(chunk))) > 0u) {
            xit_psi_feed(&psi, chunk, n);
        }
    }
    *out = *xit_psi_result(&psi);
    (void)scan_capture_elapsed(elapsed_ms, t0);
    return rc;
}

static void scan_copy_psi(struct xit_scan_row *row,
                          const struct xit_psi_result *psi)
{
    size_t i;

    row->have_tsid = psi->have_tsid;
    row->tsid = psi->tsid;
    row->service_count = psi->service_count;
    if (row->service_count > XIT_PSI_MAX_SERVICES) {
        row->service_count = XIT_PSI_MAX_SERVICES;
    }
    for (i = 0u; i < row->service_count; i++) {
        row->services[i] = psi->services[i];
    }
}

/* One progress line. The FIX4 terrestrial prefix is kept byte for byte (the
 * CTest cases pin it); the services tail is appended after it. */
static void scan_progress_line(FILE *out, unsigned target,
                               const struct xit_scan_plan_entry *entry,
                               unsigned index, unsigned total,
                               const struct xit_scan_row *row,
                               uint32_t capture_ms)
{
    char agc[8];
    char acquire[32];
    char note[160];

    note[0] = '\0';
    if (row->result.locked == XIT_SCAN_LOCK_LOCKED) {
        (void)snprintf(agc, sizeof(agc), "0x%02x", (unsigned)row->result.agc);
        (void)snprintf(acquire, sizeof(acquire), "%u ms",
                       (unsigned)row->result.acquire_ms);
    } else {
        (void)snprintf(agc, sizeof(agc), "-");
        (void)snprintf(acquire, sizeof(acquire), "-");
    }
    if (row->result.locked == XIT_SCAN_LOCK_ERROR) {
        (void)snprintf(note, sizeof(note), "  %s: %s",
                       xit_scan_error_step_name((int)row->result.error_step),
                       xit_status_name(row->result.error_status));
    }
    if (target == XIT_SCAN_TARGET_TERRESTRIAL) {
        (void)fprintf(out,
                      "scan ch %u/%u  %llu Hz  %-9s  agc %-4s  acquire %s%s",
                      entry->channel, XIT_SCAN_TERR_LAST_CHANNEL,
                      (unsigned long long)row->result.freq_hz,
                      xit_scan_lock_name((int)row->result.locked), agc,
                      acquire, note);
    } else {
        (void)fprintf(out,
                      "scan %-6s %u/%u  %llu Hz  %-9s  agc %-4s  acquire %s%s",
                      entry->label, index + 1u, total,
                      (unsigned long long)row->result.freq_hz,
                      xit_scan_lock_name((int)row->result.locked), agc,
                      acquire, note);
        /* [FIX8] The raw 3-byte satellite acquisition page, so a no_signal row
         * shows what the tuner actually answered (e.g. 31 00 03 while the AGC
         * is still climbing) instead of only the mapped state. */
        if (row->result.have_lock_page != 0u) {
            (void)fprintf(out, "  page %02x %02x %02x",
                          (unsigned)row->result.lock_page[0],
                          (unsigned)row->result.lock_page[1],
                          (unsigned)row->result.lock_page[2]);
        }
    }
    if (row->result.locked == XIT_SCAN_LOCK_LOCKED) {
        size_t i;

        if (row->service_count == 0u) {
            (void)fprintf(out, "  services 0 (no tables in %u ms)",
                          (unsigned)capture_ms);
        } else {
            (void)fprintf(out, "  services %zu:", row->service_count);
            for (i = 0u; i < row->service_count; i++) {
                (void)fprintf(out, " %s%s%s",
                              row->services[i].service_name[0] != '\0'
                                  ? row->services[i].service_name
                                  : "(unnamed)",
                              row->services[i].now_title[0] != '\0' ? " ["
                                                                    : "",
                              row->services[i].now_title[0] != '\0'
                                  ? row->services[i].now_title
                                  : "");
                if (row->services[i].now_title[0] != '\0') {
                    (void)fputc(']', out);
                }
            }
        }
    }
    (void)fputc('\n', out);
    (void)fflush(out);
}

int xit_scan_run_target(struct xit_device *dev, unsigned target,
                        const struct xit_scan_config *cfg,
                        xit_scan_capture_fn capture, void *capture_ctx,
                        struct xit_scan_row *rows, size_t cap, size_t *count,
                        unsigned *failed_entry)
{
    struct xit_scan_channel_config channel_cfg;
    FILE *progress = NULL;
    unsigned total;
    unsigned index;
    size_t done = 0u;

    if (dev == NULL || rows == NULL || count == NULL) {
        return XIT_ERR_ARG;
    }
    *count = 0u;
    if (failed_entry != NULL) {
        *failed_entry = 0u;
    }
    total = xit_scan_target_count(target);
    if (total == 0u) {
        return XIT_ERR_ARG;
    }
    if (cap < (size_t)total) {
        return XIT_ERR_SPACE;
    }

    (void)memset(&channel_cfg, 0, sizeof(channel_cfg));
    channel_cfg.window_ms = 0u; /* target default */
    channel_cfg.interval_ms = XIT_SCAN_ACQUIRE_INTERVAL_MS;
    channel_cfg.skip_preamble = 1u;
    channel_cfg.pretune_delays = 1u;
    if (cfg != NULL) {
        channel_cfg.window_ms = cfg->window_ms;
        if (cfg->interval_ms != 0u) {
            channel_cfg.interval_ms = cfg->interval_ms;
        }
        channel_cfg.settle_ms = cfg->settle_ms;
        channel_cfg.skip_preamble = (cfg->skip_preamble != 0u) ? 1u : 0u;
        channel_cfg.pretune_delays = (cfg->pretune_delays != 0u) ? 1u : 0u;
        progress = cfg->progress;
    }

    for (index = 0u; index < total; index++) {
        struct xit_scan_plan_entry entry;
        struct xit_scan_row row;
        uint32_t capture_ms = 0u;
        int rc;

        (void)memset(&row, 0, sizeof(row));
        rc = xit_scan_target_entry(target, index, &entry);
        if (rc != XIT_OK) {
            if (failed_entry != NULL) {
                *failed_entry = index;
            }
            return rc;
        }
        rc = xit_scan_entry_run(dev, target, index, &channel_cfg, scan_now_ms,
                                NULL, &row.result);
        if (rc != XIT_OK) {
            /* Caller errors only: the per-entry device errors are rows. */
            if (failed_entry != NULL) {
                *failed_entry = index;
            }
            return rc;
        }
        row.plan_index = index;
        (void)snprintf(row.label, sizeof(row.label), "%s", entry.label);
        if (row.result.locked == XIT_SCAN_LOCK_LOCKED && capture != NULL) {
            struct xit_psi_result psi;

            (void)memset(&psi, 0, sizeof(psi));
            if (capture(capture_ctx, target, &entry, &psi, &capture_ms) ==
                XIT_OK) {
                scan_copy_psi(&row, &psi);
            }
            /* [FIX5] The stream's PAT is authoritative when it arrived. If the
             * capture parsed no TSID, the CCP-25 record-proven satellite table
             * may still name this transponder (five fields only); it is a
             * fallback, never a value derived from the frequency. */
            if (row.have_tsid == 0u && target != XIT_SCAN_TARGET_TERRESTRIAL) {
                uint16_t tsid = 0u;

                if (xit_sat_tsid_lookup(entry.wire_field, &tsid) == XIT_OK) {
                    row.have_tsid = 1u;
                    row.tsid = tsid;
                }
            }
        }
        rows[done] = row;
        done++;
        *count = done;
        if (row.result.locked == XIT_SCAN_LOCK_ERROR && failed_entry != NULL &&
            *failed_entry == 0u) {
            *failed_entry = index;
        }
        if (progress != NULL) {
            scan_progress_line(progress, target, &entry, index, total, &row,
                               capture_ms);
        }
    }
    return XIT_OK;
}

/* --- [FIX5] the FIX5 JSON schema ------------------------------------------ */

static void json_string(FILE *out, const char *text)
{
    const unsigned char *p = (const unsigned char *)text;

    (void)fputc('"', out);
    for (; *p != '\0'; p++) {
        switch (*p) {
        case '"':
            (void)fputs("\\\"", out);
            break;
        case '\\':
            (void)fputs("\\\\", out);
            break;
        case '\n':
            (void)fputs("\\n", out);
            break;
        case '\r':
            (void)fputs("\\r", out);
            break;
        case '\t':
            (void)fputs("\\t", out);
            break;
        default:
            if (*p < 0x20u) {
                (void)fprintf(out, "\\u%04x", (unsigned)*p);
            } else {
                (void)fputc((int)*p, out);
            }
            break;
        }
    }
    (void)fputc('"', out);
}

static void json_optional_string(FILE *out, const char *text)
{
    if (text != NULL && text[0] != '\0') {
        json_string(out, text);
    } else {
        (void)fputs("null", out);
    }
}

static void json_services(FILE *out, const struct xit_scan_row *row)
{
    size_t i;

    (void)fputs("\"services\":[", out);
    for (i = 0u; i < row->service_count; i++) {
        const struct xit_psi_service *service = &row->services[i];

        if (i != 0u) {
            (void)fputc(',', out);
        }
        (void)fprintf(out, "{\"service_id\":%u,\"service_name\":",
                      (unsigned)service->service_id);
        json_string(out, service->service_name);
        (void)fputs(",\"provider_name\":", out);
        json_optional_string(out, service->provider_name);
        (void)fputs(",\"now_title\":", out);
        json_optional_string(out, service->now_title);
        (void)fputc('}', out);
    }
    (void)fputc(']', out);
}

int xit_scan_write_target_json(FILE *out, unsigned target,
                               const struct xit_scan_row *rows, size_t count)
{
    size_t i;

    if (out == NULL || (rows == NULL && count != 0u)) {
        return XIT_ERR_ARG;
    }
    (void)fprintf(out, "  \"%s\":{\n    \"target\":\"%s\",\n    \"results\":[\n",
                  xit_scan_target_name(target), xit_scan_target_name(target));
    for (i = 0u; i < count; i++) {
        const struct xit_scan_row *row = &rows[i];
        const struct xit_scan_result *result = &row->result;

        (void)fprintf(out,
                      "      {\"plan\":\"%s\",\"band\":\"%s\",\"label\":",
                      xit_scan_target_name(result->target),
                      (result->target == XIT_SCAN_TARGET_TERRESTRIAL)
                          ? "isdb-t"
                          : "isdb-s");
        json_string(out, row->label);
        (void)fprintf(out, ",\"channel\":%u,\"freq_hz\":%llu",
                      (unsigned)result->channel,
                      (unsigned long long)result->freq_hz);
        if (result->target != XIT_SCAN_TARGET_TERRESTRIAL) {
            (void)fprintf(out, ",\"wire_field\":%u",
                          (unsigned)result->wire_field);
            /* [FIX8] The raw satellite acquisition page (3 bytes), the same
             * value the progress line prints. Terrestrial rows keep their
             * pre-FIX8 schema exactly. */
            if (result->have_lock_page != 0u) {
                (void)fprintf(out, ",\"lock_page\":[%u,%u,%u]",
                              (unsigned)result->lock_page[0],
                              (unsigned)result->lock_page[1],
                              (unsigned)result->lock_page[2]);
            }
        }
        (void)fprintf(out, ",\"lock\":\"%s\",\"agc\":",
                      xit_scan_lock_name((int)result->locked));
        if (result->have_agc != 0u) {
            (void)fprintf(out, "%u", (unsigned)result->agc);
        } else {
            (void)fputs("null", out);
        }
        (void)fputs(",\"acquire_ms\":", out);
        if (result->locked == XIT_SCAN_LOCK_LOCKED &&
            result->have_acquire_ms != 0u) {
            (void)fprintf(out, "%u", (unsigned)result->acquire_ms);
        } else {
            (void)fputs("null", out);
        }
        if (row->have_tsid != 0u) {
            (void)fprintf(out, ",\"tsid\":%u", (unsigned)row->tsid);
        }
        if (result->locked == XIT_SCAN_LOCK_ERROR) {
            (void)fprintf(out,
                          ",\"error\":{\"step\":\"%s\",\"status\":%d,"
                          "\"device_status\":%u,\"name\":\"%s\"}",
                          xit_scan_error_step_name((int)result->error_step),
                          result->error_status,
                          (unsigned)result->error_device_status,
                          xit_status_name(result->error_status));
        }
        (void)fputc(',', out);
        json_services(out, row);
        (void)fputs((i + 1u < count) ? "},\n" : "}\n", out);
    }
    (void)fputs("    ]\n  }", out);
    return (ferror(out) != 0) ? XIT_ERR_IO : XIT_OK;
}

void xit_scan_print_rows_table(FILE *out, unsigned target,
                               const struct xit_scan_row *rows, size_t count)
{
    size_t i;

    if (out == NULL || (rows == NULL && count != 0u)) {
        return;
    }
    (void)target;
    (void)fprintf(out, "%-7s  %-11s  %-10s  %-4s  %-10s  %-4s  %s\n",
                  "entry", "freq_hz", "lock", "agc", "acquire_ms", "svc",
                  "services / note");
    for (i = 0u; i < count; i++) {
        const struct xit_scan_row *row = &rows[i];
        const struct xit_scan_result *result = &row->result;
        char agc[8];
        char acquire[32];
        char label[16];
        char note[256];
        size_t n = 0u;
        size_t k;

        (void)snprintf(label, sizeof(label), "%s", row->label);
        if (result->have_agc != 0u) {
            (void)snprintf(agc, sizeof(agc), "0x%02x", (unsigned)result->agc);
        } else {
            (void)snprintf(agc, sizeof(agc), "-");
        }
        if (result->locked == XIT_SCAN_LOCK_LOCKED &&
            result->have_acquire_ms != 0u) {
            (void)snprintf(acquire, sizeof(acquire), "%u",
                           (unsigned)result->acquire_ms);
        } else {
            (void)snprintf(acquire, sizeof(acquire), "-");
        }
        if (result->locked == XIT_SCAN_LOCK_ERROR) {
            (void)snprintf(note, sizeof(note), "%s: %s",
                           xit_scan_error_step_name((int)result->error_step),
                           xit_status_name(result->error_status));
        } else if (result->locked == XIT_SCAN_LOCK_LOCKED) {
            for (k = 0u; k < row->service_count && n < sizeof(note); k++) {
                int written = snprintf(&note[n], sizeof(note) - n, "%s%s%s%s",
                                       (k != 0u) ? ", " : "",
                                       row->services[k].service_name[0] != '\0'
                                           ? row->services[k].service_name
                                           : "(unnamed)",
                                       row->services[k].now_title[0] != '\0'
                                           ? " ["
                                           : "",
                                       row->services[k].now_title[0] != '\0'
                                           ? row->services[k].now_title
                                           : "");
                if (written < 0) {
                    break;
                }
                n += (size_t)written;
                if (row->services[k].now_title[0] != '\0' && n + 1u < sizeof(note)) {
                    note[n++] = ']';
                    note[n] = '\0';
                }
            }
            if (row->service_count == 0u) {
                (void)snprintf(note, sizeof(note), "-");
            }
        } else {
            (void)snprintf(note, sizeof(note), "-");
        }
        (void)fprintf(out, "%-7s  %-11llu  %-10s  %-4s  %-10s  %-4zu  %s\n",
                      label, (unsigned long long)result->freq_hz,
                      xit_scan_lock_name((int)result->locked), agc, acquire,
                      row->service_count, note);
    }
}

void xit_scan_print_rows_summary(FILE *out, unsigned target,
                                 const struct xit_scan_row *rows, size_t count)
{
    size_t i;
    size_t locked = 0u;
    size_t errors = 0u;
    size_t services = 0u;

    if (out == NULL || (rows == NULL && count != 0u)) {
        return;
    }
    for (i = 0u; i < count; i++) {
        if (rows[i].result.locked == XIT_SCAN_LOCK_LOCKED) {
            locked++;
            services += rows[i].service_count;
        } else if (rows[i].result.locked == XIT_SCAN_LOCK_ERROR) {
            errors++;
        }
    }
    if (target == XIT_SCAN_TARGET_TERRESTRIAL) {
        /* The FIX3/FIX4 line, byte for byte: the existing CTest cases pin it. */
        (void)fprintf(out,
                      "scan summary      %zu channel(s): %zu locked, %zu "
                      "no_signal, %zu error\n",
                      count, locked, count - locked - errors, errors);
    } else {
        (void)fprintf(out,
                      "scan summary      %s: %zu entry(s): %zu locked, %zu "
                      "no_signal, %zu error, %zu service(s)\n",
                      xit_scan_target_name(target), count, locked,
                      count - locked - errors, errors, services);
    }
}
