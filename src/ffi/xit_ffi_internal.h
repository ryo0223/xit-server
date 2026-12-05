/* xit_ffi_internal.h - internal entry points of the Step 2 C ABI layer.
 *
 * This header is the seam that resolves REPORT-STEP1.md D6: four ABI names
 * collide with same-named core functions of a different signature, and C has no
 * overloading. It therefore:
 *   - declares ONLY internal names (xit_ffi_impl_*), using nothing but
 *     <stddef.h>/<stdint.h> and an opaque `struct xit_ctx`;
 *   - includes NO core header and NO ABI header, so both translation units can
 *     include it without dragging either symbol set in.
 *
 * xit_ffi.c    (ABI TU)       includes xit_ffi.h + this header, never core headers.
 * xit_ffi_ctx.c (core TU)     includes the core headers + this header, never xit_ffi.h.
 *
 * The internal names are not part of the frozen ABI and must never be exported
 * from a public header used by Rust.
 */
#ifndef XIT_FFI_INTERNAL_H
#define XIT_FFI_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XIT_FFI_LIVE_GUIDE_CAP 1024u

struct xit_ctx;

struct xit_ctx *xit_ffi_impl_open(const char *backend, const char *path,
                                  char *err, size_t err_cap);
void xit_ffi_impl_close(struct xit_ctx *ctx);

int xit_ffi_impl_init(struct xit_ctx *ctx, int exact_replay);
int xit_ffi_impl_tune(struct xit_ctx *ctx, int band, uint64_t freq_hz);
int xit_ffi_impl_lock(struct xit_ctx *ctx, uint8_t *out);
int xit_ffi_impl_lock_page(struct xit_ctx *ctx, uint8_t *out, uint8_t *page,
                           uint32_t *page_len);

int xit_ffi_impl_stream_start(struct xit_ctx *ctx, uint32_t urb_count,
                              uint32_t urb_size);
int32_t xit_ffi_impl_stream_read(struct xit_ctx *ctx, uint8_t *buf, size_t cap,
                                 uint32_t timeout_ms);
int xit_ffi_impl_stream_stop(struct xit_ctx *ctx);
int xit_ffi_impl_stream_stats(struct xit_ctx *ctx, uint64_t *buffers,
                              uint64_t *bytes, uint64_t *fixed, uint64_t *bad,
                              uint64_t *dropped);

int xit_ffi_impl_live_programs(struct xit_ctx *ctx, void *programs,
                               uint32_t cap, uint32_t *count);
int xit_ffi_impl_card_read(struct xit_ctx *ctx, uint8_t *buf, size_t cap,
                           size_t *n);
int xit_ffi_impl_card_write(struct xit_ctx *ctx, const uint8_t *buf, size_t n);

/* [FIX4] The terrestrial scan. */
int xit_ffi_impl_scan_plan(uint32_t index, uint32_t *channel,
                           uint64_t *freq_hz);
int xit_ffi_impl_scan_begin(struct xit_ctx *ctx);
int xit_ffi_impl_scan_channel(struct xit_ctx *ctx, uint32_t channel,
                              uint32_t *lock, uint32_t *agc,
                              uint32_t *acquire_ms, uint32_t *error_step,
                              int32_t *error_status,
                              uint32_t *error_device_status);

/* [FIX5] The three-target scan and service discovery. `label` is a
 * caller-owned buffer; the service array is caller-owned fixed-size records,
 * declared here as void * so this header stays free of the ABI struct. */
int xit_ffi_impl_scan_target_count(uint32_t target, uint32_t *count);
int xit_ffi_impl_scan_target_plan(uint32_t target, uint32_t index,
                                  uint32_t *channel, uint64_t *freq_hz,
                                  uint32_t *wire_field, char *label,
                                  size_t label_cap);
int xit_ffi_impl_scan_plan_tsid(uint32_t target, uint32_t index,
                                uint32_t *tsid);
int xit_ffi_impl_scan_begin_target(struct xit_ctx *ctx, uint32_t target);
int xit_ffi_impl_scan_entry(struct xit_ctx *ctx, uint32_t target,
                            uint32_t index, uint32_t *lock, uint32_t *agc,
                            uint32_t *acquire_ms, uint32_t *error_step,
                            int32_t *error_status,
                            uint32_t *error_device_status);
int xit_ffi_impl_scan_entry_page(struct xit_ctx *ctx, uint32_t target,
                                 uint32_t index, uint32_t *lock,
                                 uint32_t *agc, uint32_t *acquire_ms,
                                 uint32_t *error_step, int32_t *error_status,
                                 uint32_t *error_device_status, uint8_t *page,
                                 uint32_t *page_len);
int xit_ffi_impl_scan_capture(struct xit_ctx *ctx, void *services,
                              uint32_t cap, uint32_t *count, uint32_t *tsid,
                              uint32_t *have_tsid, uint32_t *elapsed_ms);
int xit_ffi_impl_scan_capture_guide(struct xit_ctx *ctx, void *services,
                                    uint32_t cap, uint32_t *count,
                                    uint32_t *tsid, uint32_t *have_tsid,
                                    uint32_t *elapsed_ms, void *events,
                                    uint32_t event_cap, uint32_t *event_count,
                                    uint32_t *event_seen);
int xit_ffi_impl_live_services(struct xit_ctx *ctx, void *services,
                               uint32_t cap, uint32_t *count, uint32_t *tsid,
                               uint32_t *have_tsid);
int xit_ffi_impl_live_guide(struct xit_ctx *ctx, uint32_t since, void *events,
                            uint32_t event_cap, uint32_t *event_count,
                            uint32_t *last_seq);

const char *xit_ffi_impl_last_error(struct xit_ctx *ctx);

#ifdef __cplusplus
}
#endif

#endif /* XIT_FFI_INTERNAL_H */
