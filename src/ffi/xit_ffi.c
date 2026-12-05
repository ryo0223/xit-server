/* xit_ffi.c - the ABI translation unit of the Step 2 C ABI layer.
 *
 * This file includes ONLY:
 *   - the frozen ABI header "xit_ffi.h" (whose symbols it exports);
 *   - the internal header "xit_ffi_internal.h" (internal names only);
 *   - C standard headers.
 *
 * It must never include a core header: four ABI entry points share a name with
 * core functions of a different signature (REPORT-STEP1.md D6), and the split
 * described in xit_ffi.h's NAME NOTE is what keeps them apart. Gate S2 checks
 * this mechanically.
 *
 * Every function below is a one-line forwarder. All work - allocation, threads,
 * the ring, and the core calls - lives in xit_ffi_ctx.c.
 */
#include "xit_ffi.h"

#include <stddef.h>
#include <stdint.h>

#include "xit_ffi_internal.h"

_Static_assert(XIT_FFI_LIVE_GUIDE_CAP == XIT_FFI_GUIDE_MAX_EVENTS,
               "XIT_FFI_LIVE_GUIDE_CAP drifted from XIT_FFI_GUIDE_MAX_EVENTS");

xit_ctx *xit_open(const char *backend, const char *path, char *err,
                  size_t err_cap)
{
    return xit_ffi_impl_open(backend, path, err, err_cap);
}

void xit_close(xit_ctx *ctx)
{
    xit_ffi_impl_close(ctx);
}

int xit_init(xit_ctx *ctx, int exact_replay)
{
    return xit_ffi_impl_init(ctx, exact_replay);
}

int xit_tune(xit_ctx *ctx, int band, uint64_t freq_hz)
{
    return xit_ffi_impl_tune(ctx, band, freq_hz);
}

int xit_lock(xit_ctx *ctx, uint8_t *out)
{
    return xit_ffi_impl_lock(ctx, out);
}

int xit_lock_page(xit_ctx *ctx, uint8_t *out, uint8_t *page,
                  uint32_t *page_len)
{
    return xit_ffi_impl_lock_page(ctx, out, page, page_len);
}

int xit_stream_start(xit_ctx *ctx, uint32_t urb_count, uint32_t urb_size)
{
    return xit_ffi_impl_stream_start(ctx, urb_count, urb_size);
}

int32_t xit_stream_read(xit_ctx *ctx, uint8_t *buf, size_t cap,
                        uint32_t timeout_ms)
{
    return xit_ffi_impl_stream_read(ctx, buf, cap, timeout_ms);
}

int xit_stream_stop(xit_ctx *ctx)
{
    return xit_ffi_impl_stream_stop(ctx);
}

int xit_stream_stats(xit_ctx *ctx, uint64_t *buffers, uint64_t *bytes,
                     uint64_t *fixed, uint64_t *bad, uint64_t *dropped)
{
    return xit_ffi_impl_stream_stats(ctx, buffers, bytes, fixed, bad, dropped);
}

int xit_live_programs(xit_ctx *ctx, struct xit_ffi_program_pids *programs,
                      uint32_t cap, uint32_t *count)
{
    return xit_ffi_impl_live_programs(ctx, programs, cap, count);
}

int xit_card_read(xit_ctx *ctx, uint8_t *buf, size_t cap, size_t *n)
{
    return xit_ffi_impl_card_read(ctx, buf, cap, n);
}

int xit_card_write(xit_ctx *ctx, const uint8_t *buf, size_t n)
{
    return xit_ffi_impl_card_write(ctx, buf, n);
}

int xit_scan_plan(uint32_t index, uint32_t *channel, uint64_t *freq_hz)
{
    return xit_ffi_impl_scan_plan(index, channel, freq_hz);
}

int xit_scan_begin(xit_ctx *ctx)
{
    return xit_ffi_impl_scan_begin(ctx);
}

int xit_scan_channel(xit_ctx *ctx, uint32_t channel, uint32_t *lock,
                     uint32_t *agc, uint32_t *acquire_ms,
                     uint32_t *error_step, int32_t *error_status,
                     uint32_t *error_device_status)
{
    return xit_ffi_impl_scan_channel(ctx, channel, lock, agc, acquire_ms,
                                     error_step, error_status,
                                     error_device_status);
}

int xit_scan_target_plan_count(uint32_t target, uint32_t *count)
{
    return xit_ffi_impl_scan_target_count(target, count);
}

/* The internal translation unit cannot include this header (NAME NOTE), so it
 * mirrors the service record. Pin the ABI layout here. */
/* [GHOSTDEDUP] 2292 -> 2298: home_tsid, original_network_id and the two
 * flags appended after the text fields. */
_Static_assert(sizeof(struct xit_ffi_service) == 2296u,
               "the service record layout is part of the ABI");

int xit_scan_target_plan(uint32_t target, uint32_t index, uint32_t *channel,
                         uint64_t *freq_hz, uint32_t *wire_field, char *label,
                         size_t label_cap)
{
    return xit_ffi_impl_scan_target_plan(target, index, channel, freq_hz,
                                         wire_field, label, label_cap);
}

int xit_scan_plan_tsid(uint32_t target, uint32_t index, uint32_t *tsid)
{
    return xit_ffi_impl_scan_plan_tsid(target, index, tsid);
}

int xit_scan_begin_target(xit_ctx *ctx, uint32_t target)
{
    return xit_ffi_impl_scan_begin_target(ctx, target);
}

int xit_scan_entry(xit_ctx *ctx, uint32_t target, uint32_t index,
                   uint32_t *lock, uint32_t *agc, uint32_t *acquire_ms,
                   uint32_t *error_step, int32_t *error_status,
                   uint32_t *error_device_status)
{
    return xit_ffi_impl_scan_entry(ctx, target, index, lock, agc, acquire_ms,
                                   error_step, error_status,
                                   error_device_status);
}

int xit_scan_entry_page(xit_ctx *ctx, uint32_t target, uint32_t index,
                        uint32_t *lock, uint32_t *agc, uint32_t *acquire_ms,
                        uint32_t *error_step, int32_t *error_status,
                        uint32_t *error_device_status, uint8_t *page,
                        uint32_t *page_len)
{
    return xit_ffi_impl_scan_entry_page(ctx, target, index, lock, agc,
                                        acquire_ms, error_step, error_status,
                                        error_device_status, page, page_len);
}

int xit_scan_capture(xit_ctx *ctx, struct xit_ffi_service *services,
                     uint32_t cap, uint32_t *count, uint32_t *tsid,
                     uint32_t *have_tsid, uint32_t *elapsed_ms)
{
    return xit_ffi_impl_scan_capture(ctx, services, cap, count, tsid,
                                     have_tsid, elapsed_ms);
}

int xit_scan_capture_guide(xit_ctx *ctx, struct xit_ffi_service *services,
                           uint32_t cap, uint32_t *count, uint32_t *tsid,
                           uint32_t *have_tsid, uint32_t *elapsed_ms,
                           struct xit_ffi_guide_event *events,
                           uint32_t event_cap, uint32_t *event_count,
                           uint32_t *event_seen)
{
    return xit_ffi_impl_scan_capture_guide(ctx, services, cap, count, tsid,
                                           have_tsid, elapsed_ms, events,
                                           event_cap, event_count, event_seen);
}

int xit_live_guide(xit_ctx *ctx, uint32_t since,
                   struct xit_ffi_guide_event *events, uint32_t event_cap,
                   uint32_t *event_count, uint32_t *last_seq)
{
    return xit_ffi_impl_live_guide(ctx, since, events, event_cap, event_count,
                                   last_seq);
}

int xit_live_services(xit_ctx *ctx, struct xit_ffi_service *services,
                      uint32_t cap, uint32_t *count, uint32_t *tsid,
                      uint32_t *have_tsid)
{
    return xit_ffi_impl_live_services(ctx, services, cap, count, tsid,
                                      have_tsid);
}

const char *xit_last_error(xit_ctx *ctx)
{
    return xit_ffi_impl_last_error(ctx);
}
