/* test_ffi_header.c - compile-only check of the Step 2 C ABI header.
 *
 * The implementation lives in src/ffi/xit_ffi*.c and is built only when
 * XIT_BUILD_FFI=ON, but this test remains compile-only so the default Step 1
 * configuration can keep checking the header without linking the implementation
 * (REVIEW-ARCH 5.1 order 11). It proves the header compiles under
 * -std=c11 -Wall -Wextra -Werror -pedantic, that the declared types are usable
 * from C, and (G3) that every XIT_FFI_* status constant equals its core
 * xit_status counterpart.
 *
 * The only core header included here is xit/xit_config.h: it declares the
 * status enum, xit_status_name() and plain constants, and none of the four D6
 * names (xit_stream_start, xit_stream_stop, xit_card_read, xit_card_write) that
 * forced the two-translation-unit split. The FFI statuses are prefixed
 * (XIT_FFI_OK, XIT_FFI_ERR_*) exactly so that this comparison TU can include
 * both headers without a collision - the prefixed names make it safe.
 */
#include "test.h"

#include "xit_ffi.h"

#include "xit/xit_config.h"
/* [FIX4] The scan constants are asserted against their core counterparts. This
 * header forward-declares struct xit_device only and none of the four D6 names,
 * so it is safe in this comparison TU. */
#include "xit/xit_psi.h"
#include "xit/xit_scan.h"
/* [FIX8] XIT_SAT_PAGE_LEN is compared with the ABI's XIT_FFI_SAT_PAGE_LEN.
 * xit_tune.h pulls xit_device.h only (no D6 name). */
#include "xit/xit_tune.h"

TEST_CASE(abi_types)
{
    xit_ctx *ctx = NULL;
    char err[128];
    uint8_t buffer[16];
    size_t n = 0;
    int32_t (*read_fn)(xit_ctx *, uint8_t *, size_t, uint32_t) = NULL;

    (void)ctx;
    (void)err;
    (void)buffer;
    (void)n;

    /* [GUIDE-SI-KEY] ABI version 13 carries the EIT SI identity and version in
     * the guide event record. It also fixes the standing C/Rust skew: the C
     * header was at 11 while server/xit-sys advertised 12; both are now 13. */
    XIT_CHECK_INT(XIT_FFI_VERSION, 13);
    XIT_CHECK(sizeof(xit_ctx *) == sizeof(void *));
    XIT_CHECK(read_fn == NULL);
    /* int32_t is the required return type of xit_stream_read: it must hold a byte
     * count and a negative status without a sentinel. */
    XIT_CHECK(sizeof(int32_t) == 4);
    XIT_CHECK(sizeof(uint64_t) == 8);
}

TEST_CASE(status_constants_mirror_the_core)
{
    /* G3: xit_ffi.h is the sole boundary artifact, so it must carry the status
     * values itself. Each XIT_FFI_* constant is asserted against the core
     * xit_status value it mirrors; any drift in either header fails here. */
    XIT_CHECK_INT(XIT_FFI_OK, XIT_OK);

    XIT_CHECK_INT(XIT_FFI_ERR_ARG, XIT_ERR_ARG);
    XIT_CHECK_INT(XIT_FFI_ERR_SPACE, XIT_ERR_SPACE);
    XIT_CHECK_INT(XIT_FFI_ERR_IO, XIT_ERR_IO);
    XIT_CHECK_INT(XIT_FFI_ERR_TIMEOUT, XIT_ERR_TIMEOUT);
    XIT_CHECK_INT(XIT_FFI_ERR_SHORT, XIT_ERR_SHORT);
    XIT_CHECK_INT(XIT_FFI_ERR_LENGTH, XIT_ERR_LENGTH);
    XIT_CHECK_INT(XIT_FFI_ERR_CHECKSUM, XIT_ERR_CHECKSUM);
    XIT_CHECK_INT(XIT_FFI_ERR_SEQ, XIT_ERR_SEQ);
    XIT_CHECK_INT(XIT_FFI_ERR_STATUS, XIT_ERR_STATUS);
    XIT_CHECK_INT(XIT_FFI_ERR_RANGE, XIT_ERR_RANGE);
    XIT_CHECK_INT(XIT_FFI_ERR_UNSUPPORTED, XIT_ERR_UNSUPPORTED);
    XIT_CHECK_INT(XIT_FFI_ERR_CANCELLED, XIT_ERR_CANCELLED);
    XIT_CHECK_INT(XIT_FFI_ERR_DISCONNECTED, XIT_ERR_DISCONNECTED);
    XIT_CHECK_INT(XIT_FFI_ERR_BUSY, XIT_ERR_BUSY);
    XIT_CHECK_INT(XIT_FFI_ERR_NOMEM, XIT_ERR_NOMEM);
}

/* [FIX4] The scan's ABI values are the core's, one for one; the sentinel is
 * outside every real uint32 value. */
TEST_CASE(scan_constants_mirror_the_core)
{
    XIT_CHECK_INT(XIT_FFI_SCAN_CHANNELS, XIT_SCAN_TERR_CHANNEL_COUNT);
    XIT_CHECK_INT(XIT_FFI_SCAN_CHANNELS, 40);
    XIT_CHECK_INT(XIT_FFI_SCAN_NONE, UINT32_MAX);
    XIT_CHECK_INT(XIT_FFI_SCAN_LOCK_NO_SIGNAL, XIT_SCAN_LOCK_NO_SIGNAL);
    XIT_CHECK_INT(XIT_FFI_SCAN_LOCK_LOCKED, XIT_SCAN_LOCK_LOCKED);
    XIT_CHECK_INT(XIT_FFI_SCAN_LOCK_ERROR, XIT_SCAN_LOCK_ERROR);
    XIT_CHECK_INT(XIT_FFI_SCAN_STEP_NONE, XIT_SCAN_STEP_NONE);
    XIT_CHECK_INT(XIT_FFI_SCAN_STEP_TUNE, XIT_SCAN_STEP_TUNE);
    XIT_CHECK_INT(XIT_FFI_SCAN_STEP_ACQUIRE, XIT_SCAN_STEP_ACQUIRE);
    XIT_CHECK_INT(XIT_FFI_SCAN_STEP_STATUS_BLOCK, XIT_SCAN_STEP_STATUS_BLOCK);
    /* [FIX5] The three targets and the satellite plans are the core's. */
    XIT_CHECK_INT(XIT_FFI_SCAN_TARGET_TERRESTRIAL, XIT_SCAN_TARGET_TERRESTRIAL);
    XIT_CHECK_INT(XIT_FFI_SCAN_TARGET_BS, XIT_SCAN_TARGET_BS);
    XIT_CHECK_INT(XIT_FFI_SCAN_TARGET_CS, XIT_SCAN_TARGET_CS);
    XIT_CHECK_INT(XIT_FFI_SCAN_TARGET_COUNT, XIT_SCAN_TARGET_COUNT);
    XIT_CHECK_INT(XIT_FFI_SCAN_BS_COUNT, XIT_SCAN_BS_COUNT);
    XIT_CHECK_INT(XIT_FFI_SCAN_CS_COUNT, XIT_SCAN_CS_COUNT);
    XIT_CHECK_INT(XIT_FFI_SCAN_MAX_SERVICES, XIT_PSI_MAX_SERVICES);
    XIT_CHECK_INT(XIT_FFI_SCAN_SERVICE_NAME_MAX, XIT_PSI_SERVICE_NAME_MAX);
    XIT_CHECK_INT(XIT_FFI_SCAN_PROVIDER_NAME_MAX, XIT_PSI_PROVIDER_NAME_MAX);
    XIT_CHECK_INT(XIT_FFI_SCAN_TITLE_MAX, XIT_PSI_NOW_TITLE_MAX);
    /* [ENRICH2] The two description bounds travel with the ABI. */
    XIT_CHECK_INT(XIT_FFI_SCAN_DESC_MAX, XIT_PSI_NOW_DESC_MAX);
    XIT_CHECK_INT(XIT_FFI_SCAN_DESC_LONG_MAX, XIT_PSI_NOW_DESC_LONG_MAX);
    /* [ENRICH2] 226 bytes of strings + pmt_pid/video_pid/start/duration/
     * have_now + now_desc(512) + now_desc_long(1536), padded to the struct's
     * 4-byte alignment. */
    XIT_CHECK_INT(sizeof(struct xit_ffi_service), 2296u);
    /* [EPG] audio_pid sits after video_pid and consumes two of the padding
     * bytes before start_time, so the struct size is unchanged. */
    XIT_CHECK_INT(offsetof(struct xit_ffi_service, video_pid), 228u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_service, audio_pid), 230u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_service, start_time), 232u);
    /* [GHOSTDEDUP] The home identity sits after both description arrays. */
    XIT_CHECK_INT(offsetof(struct xit_ffi_service, home_tsid), 2290u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_service, original_network_id), 2292u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_service, on_this_ts), 2294u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_service, home_known), 2295u);
    /* [EPG] The guide event record: 24 fixed bytes (the 12 SI identity,
     * version and reserved fields included) + three text arrays. */
    XIT_CHECK_INT(XIT_FFI_GUIDE_MAX_EVENTS, 1024u);
    XIT_CHECK_INT(XIT_FFI_GUIDE_TITLE_MAX, XIT_PSI_EVENT_TITLE_MAX);
    XIT_CHECK_INT(XIT_FFI_GUIDE_DESC_MAX, XIT_PSI_EVENT_DESC_MAX);
    XIT_CHECK_INT(XIT_FFI_GUIDE_DESC_LONG_MAX, XIT_PSI_EVENT_DESC_LONG_MAX);
    XIT_CHECK_INT(sizeof(struct xit_ffi_guide_event), 888u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_guide_event, service_id), 0u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_guide_event, event_id), 2u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_guide_event, onid), 4u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_guide_event, tsid), 6u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_guide_event, start_time), 8u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_guide_event, duration), 12u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_guide_event, genre), 16u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_guide_event, genre_user), 17u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_guide_event, version), 18u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_guide_event, table_id), 19u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_guide_event, seq), 20u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_guide_event, title), 24u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_guide_event, desc), 120u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_guide_event, desc_long), 376u);
    /* [LATCHFIX] The live programme record is four u16 PIDs/ids. */
    XIT_CHECK_INT(sizeof(struct xit_ffi_program_pids), 8u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_program_pids, program_number), 0u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_program_pids, pmt_pid), 2u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_program_pids, video_pid), 4u);
    XIT_CHECK_INT(offsetof(struct xit_ffi_program_pids, audio_pid), 6u);
}

TEST_CASE(prototypes_are_reachable)
{
    /* sizeof of a pointer-to-function is a compile-time constant and evaluates no
     * address, so the header is checked without linking against an implementation
     * that does not exist yet. (sizeof of a function designator itself is not
     * valid C.) */
    XIT_CHECK(sizeof(&xit_open) == sizeof(void (*)(void)));
    XIT_CHECK(sizeof(&xit_close) == sizeof(void (*)(void)));
    XIT_CHECK(sizeof(&xit_init) == sizeof(void (*)(void)));
    XIT_CHECK(sizeof(&xit_tune) == sizeof(void (*)(void)));
    XIT_CHECK(sizeof(&xit_lock) == sizeof(void (*)(void)));
    XIT_CHECK(sizeof(&xit_stream_read) == sizeof(void (*)(void)));
    /* CCP-1 (approved): the additive stats accessor is part of ABI version 2;
     * FIX4's scan accessors are ABI version 3. */
    XIT_CHECK(sizeof(&xit_stream_stats) == sizeof(void (*)(void)));
    XIT_CHECK(sizeof(&xit_card_read) == sizeof(void (*)(void)));
    XIT_CHECK(sizeof(&xit_card_write) == sizeof(void (*)(void)));
    /* [FIX4] ABI version 3's scan entry points. */
    XIT_CHECK(sizeof(&xit_scan_plan) == sizeof(void (*)(void)));
    XIT_CHECK(sizeof(&xit_scan_begin) == sizeof(void (*)(void)));
    XIT_CHECK(sizeof(&xit_scan_channel) == sizeof(void (*)(void)));
    XIT_CHECK(sizeof(&xit_scan_target_plan_count) == sizeof(void (*)(void)));
    XIT_CHECK(sizeof(&xit_scan_target_plan) == sizeof(void (*)(void)));
    XIT_CHECK(sizeof(&xit_scan_begin_target) == sizeof(void (*)(void)));
    XIT_CHECK(sizeof(&xit_scan_entry) == sizeof(void (*)(void)));
    XIT_CHECK(sizeof(&xit_scan_capture) == sizeof(void (*)(void)));
    XIT_CHECK(sizeof(&xit_live_programs) == sizeof(void (*)(void)));
    /* [FIX8] ABI version 5's satellite page accessors (additive). */
    XIT_CHECK(sizeof(&xit_lock_page) == sizeof(void (*)(void)));
    XIT_CHECK(sizeof(&xit_scan_entry_page) == sizeof(void (*)(void)));
    XIT_CHECK_INT(XIT_FFI_SAT_PAGE_LEN, XIT_SAT_PAGE_LEN);
    XIT_CHECK(sizeof(&xit_last_error) == sizeof(void (*)(void)));
}

TEST_MAIN_BEGIN()
    RUN(abi_types);
    RUN(status_constants_mirror_the_core);
    RUN(scan_constants_mirror_the_core);
    RUN(prototypes_are_reachable);
TEST_MAIN_END()
