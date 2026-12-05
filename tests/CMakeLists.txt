# tests/CMakeLists.txt - one executable per test file, driven by CTest.
#
# Exit code 77 means "fixture not present, skipped" (CTest SKIP_RETURN_CODE):
# only tests/test_pcap_frames.c uses it, because its vector file is produced by
# tools/verify_pcap.py --write-vectors.

set(XIT_TEST_SOURCES
    test_checksum
    test_frame
    test_parser
    test_commands
    test_tables
    test_tune
    test_replay
    test_startup
    test_tune_conv
    test_pretune_delay
    test_device
    test_stream
    test_psi
    test_psi_guide
    test_arib
    test_card
    test_ffi_header
    test_pcap_frames)

foreach(name ${XIT_TEST_SOURCES})
    add_executable(${name} ${name}.c)
    target_include_directories(${name} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/src/ffi)
    target_compile_options(${name} PRIVATE ${XIT_WARN_FLAGS})
    target_link_libraries(${name} PRIVATE xit_core xit_backend_fake)
    target_compile_definitions(${name} PRIVATE
        XIT_VECTOR_DIR="${CMAKE_CURRENT_SOURCE_DIR}/vectors"
        XIT_PCAP_VECTORS="${CMAKE_CURRENT_SOURCE_DIR}/vectors/pcap_commands.bin")
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES SKIP_RETURN_CODE 77)
endforeach()

if(EXISTS "${CMAKE_SOURCE_DIR}/tools/ts_recv.c")
    add_executable(test_ts_recv
        test_ts_recv.c
        ${CMAKE_SOURCE_DIR}/tools/ts_recv.c)
    target_include_directories(test_ts_recv PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/tools)
    target_compile_options(test_ts_recv PRIVATE ${XIT_WARN_FLAGS})
    add_test(NAME test_ts_recv COMMAND test_ts_recv)
    set_tests_properties(test_ts_recv PROPERTIES SKIP_RETURN_CODE 77)
endif()

# [PROBE-READS] The runner's probe module is compiled into the test as well, so
# the watch state machine (transitions, interval 0, the poll cap) and the core
# hook placement can be driven directly. It lives in src/runner because it needs
# the monotonic clock; the core has no time source.
add_executable(test_probe_reads
    test_probe_reads.c
    ${CMAKE_SOURCE_DIR}/src/runner/probe_reads.c
    ${CMAKE_SOURCE_DIR}/src/runner/probe_stream.c
    ${CMAKE_SOURCE_DIR}/src/runner/posix_time.c)
target_include_directories(test_probe_reads PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src/runner)
target_compile_options(test_probe_reads PRIVATE ${XIT_WARN_FLAGS})
target_link_libraries(test_probe_reads PRIVATE xit_core xit_backend_fake)
add_test(NAME test_probe_reads COMMAND test_probe_reads)
set_tests_properties(test_probe_reads PROPERTIES SKIP_RETURN_CODE 77)

# [FIX3] The terrestrial channel scan. The module lives in src/runner because
# the wall-clock acquisition bound needs posix_time; the test compiles it in so
# the 40-channel composition can be driven against the fake backend, and pins
# the channel->Hz table, the JSON bytes and the human-readable table.
add_executable(test_scan
    test_scan.c
    ${CMAKE_SOURCE_DIR}/src/runner/scan.c
    ${CMAKE_SOURCE_DIR}/src/runner/stream_ring.c
    ${CMAKE_SOURCE_DIR}/src/runner/posix_time.c)
target_include_directories(test_scan PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src/runner)
target_compile_options(test_scan PRIVATE ${XIT_WARN_FLAGS})
target_compile_definitions(test_scan PRIVATE
    XIT_VECTOR_DIR="${CMAKE_CURRENT_SOURCE_DIR}/vectors")
target_link_libraries(test_scan PRIVATE xit_core xit_backend_fake)
add_test(NAME test_scan COMMAND test_scan)
set_tests_properties(test_scan PROPERTIES SKIP_RETURN_CODE 77)

# [CCP-24] The C ABI suite (tests/test_ffi.c) exists only when XIT_BUILD_FFI is
# ON, as PLAN-STEP2 section 3.4 specifies. Registering it here closes the
# pre-existing gap that kept it out of CTest; with FFI OFF the Step 1 test list
# and count are unchanged.
if(TARGET xit_ffi)
    add_executable(test_ffi test_ffi.c)
    target_include_directories(test_ffi PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/src/ffi)
    target_compile_options(test_ffi PRIVATE ${XIT_WARN_FLAGS})
    target_link_libraries(test_ffi PRIVATE xit_ffi xit_backend_fake)
    add_test(NAME test_ffi COMMAND test_ffi)
    set_tests_properties(test_ffi PROPERTIES SKIP_RETURN_CODE 77)

    # [FIX4] The scan FFI path: plan, begin, one channel per call, the scripted
    # fake `lockpat` result and the `scanfail` robustness case.
    # The FFI stream-read path from a raw, mid-packet 0x17 sample: the ring
    # must see repaired 0x47 packets.
    add_executable(test_ffi_stream_raw test_ffi_stream_raw.c)
    target_include_directories(test_ffi_stream_raw PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/src/ffi)
    target_compile_options(test_ffi_stream_raw PRIVATE ${XIT_WARN_FLAGS})
    target_link_libraries(test_ffi_stream_raw PRIVATE xit_ffi xit_backend_fake)
    add_test(NAME test_ffi_stream_raw COMMAND test_ffi_stream_raw)
    set_tests_properties(test_ffi_stream_raw PROPERTIES SKIP_RETURN_CODE 77)

    add_executable(test_ffi_scan test_ffi_scan.c)
    target_include_directories(test_ffi_scan PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/src/ffi)
    target_compile_options(test_ffi_scan PRIVATE ${XIT_WARN_FLAGS})
    target_link_libraries(test_ffi_scan PRIVATE xit_ffi xit_backend_fake)
    add_test(NAME test_ffi_scan COMMAND test_ffi_scan)
    set_tests_properties(test_ffi_scan PROPERTIES SKIP_RETURN_CODE 77)
endif()

# [CCP-5] Runner-level wiring of the preamble policy (BRIEF-CCP5 section 4).
# Both are dry runs against the fake backend: no hardware, no libusb, no
# privilege. `--stream-buffers 0` keeps the synthetic TS out of the captured
# output; the summary line is the assertion: the tune reports the number of
# band-select writes it actually emitted (observed from the fake's recording),
# so "skipped, 0" and "emitted, 7" fail if the flag is wired to the wrong state.
if(TARGET xit_runner)
    add_test(NAME runner_tune_preamble_default
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --stream-buffers 0)
    set_tests_properties(runner_tune_preamble_default PROPERTIES
        PASS_REGULAR_EXPRESSION "tune preamble.*emitted, 7 band-select writes"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    add_test(NAME runner_tune_preamble_session_open
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --stream-buffers 0)
    set_tests_properties(runner_tune_preamble_session_open PROPERTIES
        PASS_REGULAR_EXPRESSION "tune preamble.*skipped, 0 band-select writes"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # [CCP-6] The session-open response probe (BRIEF-CCP6 section 3). The runner
    # prints one `startup step ...` line per completed step to stderr; CTest keeps
    # stderr, so the last step's line pins the exact format and proves the replay
    # ran to step 166. tests/test_startup.c counts all 167 and checks the hex.
    add_test(NAME runner_session_open_response_log
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --log-startup-responses --stream-buffers 0)
    set_tests_properties(runner_session_open_response_log PROPERTIES
        PASS_REGULAR_EXPRESSION "startup step 166 cmd 0x01 resp 03"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # Without the flag the probe line must not appear at all; the rest of the run
    # is the pre-CCP-6 output.
    add_test(NAME runner_session_open_without_response_log
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --stream-buffers 0)
    set_tests_properties(runner_session_open_without_response_log PROPERTIES
        PASS_REGULAR_EXPRESSION "session open.*167 commands, 0 errors"
        FAIL_REGULAR_EXPRESSION
            "startup step |failed|cannot open|finished with error")

    # [CCP-6 E1] The full-delay pacing profile (BRIEF-CCP6-E1 section 1.2/1.3).
    # The summary line is summed over the full-delay table itself and printed only
    # when the flag is in effect, so 167 steps / 6,898 ms fails if the runner wires
    # the flag to the wrong table (the capped profile sums 1,457 ms).
    add_test(NAME runner_startup_full_delays
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --startup-full-delays --stream-buffers 0)
    set_tests_properties(runner_startup_full_delays PROPERTIES
        PASS_REGULAR_EXPRESSION
            "startup delays.*full-delay profile, 167 steps, 6898 ms"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # With the probe log on, the same run must still complete all 167 steps: the
    # last step's line proves the replay reached step 166 with the true pacing
    # selected (a selection that emptied the table would abort before it).
    add_test(NAME runner_startup_full_delays_response_log
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --startup-full-delays --log-startup-responses
                     --stream-buffers 0)
    set_tests_properties(runner_startup_full_delays_response_log PROPERTIES
        PASS_REGULAR_EXPRESSION "startup step 166 cmd 0x01 resp 03"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # Without --session-open the flag is accepted and inert: no pacing line, no
    # probe line, and the tune preamble is still emitted (nothing else moved).
    add_test(NAME runner_startup_full_delays_inert_without_session_open
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --startup-full-delays
                     --stream-buffers 0)
    set_tests_properties(runner_startup_full_delays_inert_without_session_open
        PROPERTIES
        PASS_REGULAR_EXPRESSION "tune preamble.*emitted, 7 band-select writes"
        FAIL_REGULAR_EXPRESSION
            "startup delays|startup step |failed|cannot open|finished with error")

    # [CCP-6 E1b] The plaintext APDU substitution (BRIEF-CCP6-E1B section
    # "Implementation constraints"). The summary line is printed only when the flag
    # is in effect, so its exact bytes pin the flag -> policy wiring; the frame-level
    # check - exactly one changed OUT frame, step 133's payload becoming
    # 05 90 30 00 00 00 - lives in tests/test_startup.c, where frames can be read.
    add_test(NAME runner_e1b_apdu
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --e1b-apdu --stream-buffers 0)
    set_tests_properties(runner_e1b_apdu PROPERTIES
        PASS_REGULAR_EXPRESSION
            "startup apdu.*first 0x34 card write-in carries 90 30 00 00 00"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # With the probe log on, the substituted replay must still complete all 167
    # steps: the substitution is a payload swap, not a change of flow, so the
    # measurement region (step 133 onwards) is logged in full.
    add_test(NAME runner_e1b_apdu_response_log
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --e1b-apdu --log-startup-responses --stream-buffers 0)
    set_tests_properties(runner_e1b_apdu_response_log PROPERTIES
        PASS_REGULAR_EXPRESSION "startup step 166 cmd 0x01 resp 03"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # Without --session-open the flag is accepted and inert: no substitution line,
    # no probe line, and the tune preamble is still emitted (nothing else moved).
    add_test(NAME runner_e1b_apdu_inert_without_session_open
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --e1b-apdu
                     --stream-buffers 0)
    set_tests_properties(runner_e1b_apdu_inert_without_session_open PROPERTIES
        PASS_REGULAR_EXPRESSION "tune preamble.*emitted, 7 band-select writes"
        FAIL_REGULAR_EXPRESSION
            "startup apdu|startup step |failed|cannot open|finished with error")

    # [CCP-6 E3a] The T=1 block substitution (BRIEF-CCP6-E3a section "The
    # substitution"). The summary line is printed only when the flag is in effect,
    # so its exact bytes pin the flag -> policy wiring; the frame-level check -
    # exactly one changed OUT frame, step 139's 10-byte argument block becoming
    # 09 00 00 05 90 30 00 00 00 a5, with the 5-byte slot untouched - lives in
    # tests/test_startup.c, where recorded frames can be read.
    add_test(NAME runner_e3_apdu_t1
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --e3-apdu-t1 --stream-buffers 0)
    set_tests_properties(runner_e3_apdu_t1 PROPERTIES
        PASS_REGULAR_EXPRESSION
            "startup apdu t1.*first 9-byte 0x34 card write-in carries 09 00 00 05 90 30 00 00 00 a5"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # With the probe log on, the substituted replay must still complete all 167
    # steps: the substitution is a payload swap, not a change of flow, so the
    # measurement region (steps 139-156) is logged in full.
    add_test(NAME runner_e3_apdu_t1_response_log
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --e3-apdu-t1 --log-startup-responses --stream-buffers 0)
    set_tests_properties(runner_e3_apdu_t1_response_log PROPERTIES
        PASS_REGULAR_EXPRESSION "startup step 166 cmd 0x01 resp 03"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # Without --session-open the flag is accepted and inert: no substitution line,
    # no probe line, and the tune preamble is still emitted (nothing else moved).
    add_test(NAME runner_e3_apdu_t1_inert_without_session_open
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --e3-apdu-t1
                     --stream-buffers 0)
    set_tests_properties(runner_e3_apdu_t1_inert_without_session_open PROPERTIES
        PASS_REGULAR_EXPRESSION "tune preamble.*emitted, 7 band-select writes"
        FAIL_REGULAR_EXPRESSION
            "startup apdu|startup step |failed|cannot open|finished with error")

    # [CCP-6 E2X] The D1 transplant (BRIEF-CCP6-E2X section "Implementation
    # constraints"). The summary line is printed only when the flag is in effect,
    # so its exact bytes pin the flag -> policy wiring; the frame-level check -
    # exactly one changed OUT frame, step 104's 16 data bytes becoming the bs D1
    # while the header and the second delivery stay - lives in tests/test_startup.c,
    # where recorded frames can be read.
    add_test(NAME runner_e2x_d1_bs
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --e2x-d1-bs --stream-buffers 0)
    set_tests_properties(runner_e2x_d1_bs PROPERTIES
        PASS_REGULAR_EXPRESSION
            "startup d1 bs.*first 0x4900 delivery carries the bs session's D1 b89424a3565363eba2c7c06a83a28aa8"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # With the probe log on, the transplanted replay must still complete all 167
    # steps: the transplant is a payload swap, not a change of flow, so the whole
    # conversation (D1, the counters, all seven card read-outs) is logged in full
    # and stays diffable against the CCP-6 probe baseline.
    add_test(NAME runner_e2x_d1_bs_response_log
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --e2x-d1-bs --log-startup-responses --stream-buffers 0)
    set_tests_properties(runner_e2x_d1_bs_response_log PROPERTIES
        PASS_REGULAR_EXPRESSION "startup step 166 cmd 0x01 resp 03"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # Without --session-open the flag is accepted and inert: no transplant line,
    # no probe line, and the tune preamble is still emitted (nothing else moved).
    add_test(NAME runner_e2x_d1_bs_inert_without_session_open
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --e2x-d1-bs
                     --stream-buffers 0)
    set_tests_properties(runner_e2x_d1_bs_inert_without_session_open PROPERTIES
        PASS_REGULAR_EXPRESSION "tune preamble.*emitted, 7 band-select writes"
        FAIL_REGULAR_EXPRESSION
            "startup d1 bs|startup step |failed|cannot open|finished with error")

    # [CCP-7] The tune-span card conversation (BRIEF-CCP7 S3/S4). The summary
    # line is printed only when the flag is actually in effect (flag given *and*
    # --session-open given) and its numbers are read back from the generated
    # table, so "terrestrial, 53 frames, ... step 79" fails if the flag is wired
    # to the wrong band, the wrong table or the wrong policy state. The
    # frame-level check - the segment at the insert position, byte for byte,
    # against the generated rows - lives in tests/test_tune_conv.c, where the
    # recorded frames can be read.
    add_test(NAME runner_tune_conv
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --tune-conv --stream-buffers 0)
    set_tests_properties(runner_tune_conv PROPERTIES
        PASS_REGULAR_EXPRESSION
            "tune conversation  terrestrial, 53 frames, inserted after pre-tune step 79"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # The probe log gains one `tune conv step` line per conversation frame, with
    # the same fields as the `startup step` lines. Step 22 is the conversation's
    # last read-out (the 20-byte one), so its line proves the APDU exchange ran
    # to its captured end and the ten trailing poll blocks still follow it.
    add_test(NAME runner_tune_conv_response_log
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --tune-conv --log-startup-responses --stream-buffers 0)
    set_tests_properties(runner_tune_conv_response_log PROPERTIES
        PASS_REGULAR_EXPRESSION "tune conv step 22 cmd 0x33 resp "
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # Without --session-open the flag is accepted and inert: no conversation
    # line, no conversation frame, and the tune preamble is still emitted.
    add_test(NAME runner_tune_conv_inert_without_session_open
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --tune-conv
                     --stream-buffers 0)
    set_tests_properties(runner_tune_conv_inert_without_session_open PROPERTIES
        PASS_REGULAR_EXPRESSION "tune preamble.*emitted, 7 band-select writes"
        FAIL_REGULAR_EXPRESSION
            "tune conversation|tune conv step |failed|cannot open|finished with error")

    # The satellite conversation, band-matched: the bs capture's 35 frames.
    add_test(NAME runner_tune_conv_bs
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --band isdbs --tune-conv-bs --stream-buffers 0)
    set_tests_properties(runner_tune_conv_bs PROPERTIES
        PASS_REGULAR_EXPRESSION
            "tune conversation  satellite, 35 frames, inserted after pre-tune step 79"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # Band mismatch is a usage error, refused at parse time (BRIEF-CCP7 S3). The
    # case passes on the message - CTest ignores the exit status when
    # PASS_REGULAR_EXPRESSION is set - and the same run must never reach the
    # device: the message is printed before anything is opened.
    add_test(NAME runner_tune_conv_band_mismatch
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --band isdbs --tune-conv --stream-buffers 0)
    set_tests_properties(runner_tune_conv_band_mismatch PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --tune-conv is band-matched to --band isdbt")

    # [CCP-8] The pre-tune pacing profile (BRIEF-CCP8 S3/S4). The summary line is
    # printed only when the flag is in effect and its numbers are summed over the
    # generated table itself, so "terrestrial, 67 ms total across 10 waits" fails
    # if the flag is wired to the wrong band, the wrong table or the wrong policy
    # state. The frame identity and the wait indices are pinned in
    # tests/test_pretune_delay.c, where the recorded frames can be read.
    add_test(NAME runner_pretune_delays
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --pretune-delays --stream-buffers 0)
    set_tests_properties(runner_pretune_delays PROPERTIES
        PASS_REGULAR_EXPRESSION
            "pretune delays.*terrestrial, 67 ms total across 10 waits"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # The satellite band selects the satellite profile automatically: 8 waits,
    # 64 ms, no separate per-band flag.
    add_test(NAME runner_pretune_delays_bs
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --band isdbs --pretune-delays --stream-buffers 0)
    set_tests_properties(runner_pretune_delays_bs PROPERTIES
        PASS_REGULAR_EXPRESSION
            "pretune delays.*satellite, 64 ms total across 8 waits"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # Without --session-open the flag is accepted and inert: no pacing line, no
    # waits, and the tune preamble is still emitted (nothing else moved).
    add_test(NAME runner_pretune_delays_inert_without_session_open
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --pretune-delays
                     --stream-buffers 0)
    set_tests_properties(runner_pretune_delays_inert_without_session_open
        PROPERTIES
        PASS_REGULAR_EXPRESSION "tune preamble.*emitted, 7 band-select writes"
        FAIL_REGULAR_EXPRESSION
            "pretune delays     |failed|cannot open|finished with error")

    # Independent of the CCP-7 conversation: both flags in one run, both lines,
    # same tune. (The frame-for-frame equality with the conversation-only run is
    # a unit case in tests/test_pretune_delay.c.)
    add_test(NAME runner_pretune_delays_with_tune_conv
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --pretune-delays --tune-conv --stream-buffers 0)
    set_tests_properties(runner_pretune_delays_with_tune_conv PROPERTIES
        PASS_REGULAR_EXPRESSION
            "pretune delays.*terrestrial, 67 ms total across 10 waits"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    add_test(NAME runner_pretune_delays_with_tune_conv_bs
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --band isdbs --pretune-delays --tune-conv-bs
                     --stream-buffers 0)
    set_tests_properties(runner_pretune_delays_with_tune_conv_bs PROPERTIES
        PASS_REGULAR_EXPRESSION
            "tune conversation  satellite, 35 frames, inserted after pre-tune step 79"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # [MINITUNE] The quiet mode's central property: during the whole wait the
    # runner must issue ZERO device commands (the fake records zero OUT frames,
    # and the device's command/sequence counters stay unchanged), then exactly one
    # status block prints a labelled lock byte and AGC byte. The wait is 1 s so
    # the suite stays quick; the default is 6 s.
    add_test(NAME runner_quiet_tune_zero_transfers
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --quiet-tune
                     --quiet-wait 1 --stream-buffers 0)
    set_tests_properties(runner_quiet_tune_zero_transfers PROPERTIES
        PASS_REGULAR_EXPRESSION
            "quiet property    PASS \\(0 device commands, sequence delta 0, 0 fake frames\\)"
        FAIL_REGULAR_EXPRESSION "FAIL|failed|cannot open|finished with error")

    # The same run must print both required labels. --quiet-wait 0 keeps this
    # case instant; the zero-transfer case above proves the wait itself.
    add_test(NAME runner_quiet_tune_status_labels
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --quiet-tune
                     --quiet-wait 0 --stream-buffers 0)
    set_tests_properties(runner_quiet_tune_status_labels PROPERTIES
        PASS_REGULAR_EXPRESSION "lock byte         0x03.*agc byte          0x03"
        FAIL_REGULAR_EXPRESSION "FAIL|failed|cannot open|finished with error")

    # The control mode must poll (its 5-frame cycles produce ~5 commands per
    # 10 ms tick) and must NOT claim the quiet property.
    add_test(NAME runner_control_tune_polls
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --control-tune
                     --quiet-wait 1 --stream-buffers 0 --lock-marker 0)
    set_tests_properties(runner_control_tune_polls PROPERTIES
        PASS_REGULAR_EXPRESSION "control poll      [1-9][0-9]* poll"
        FAIL_REGULAR_EXPRESSION
            "quiet property|FAIL|failed|cannot open|finished with error")

    # Usage guards: the experiment is narrow by construction.
    add_test(NAME runner_quiet_tune_requires_full_init
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --quiet-tune --no-init)
    set_tests_properties(runner_quiet_tune_requires_full_init PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --quiet-tune/--control-tune require the full cold init")

    add_test(NAME runner_quiet_tune_terrestrial_only
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --quiet-tune
                     --band isdbs)
    set_tests_properties(runner_quiet_tune_terrestrial_only PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --quiet-tune/--control-tune are terrestrial-only")

    add_test(NAME runner_quiet_tune_exclusive_with_control
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --quiet-tune
                     --control-tune)
    set_tests_properties(runner_quiet_tune_exclusive_with_control PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --quiet-tune and --control-tune are mutually exclusive")

    add_test(NAME runner_quiet_wait_bounds
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --quiet-tune
                     --quiet-wait 3601)
    set_tests_properties(runner_quiet_wait_bounds PROPERTIES
        PASS_REGULAR_EXPRESSION "usage error: --quiet-wait takes 0..3600 seconds")

    # [PROBE-READS] The diagnostic mode's wire order. The interval-0 line is the
    # decisive one: it is printed only by the after-write hook, it names the
    # interval that contains the 18-byte 0x03c0 write, and it can only exist if
    # both bracketing 0xF424 reads were issued. The command composition matches
    # the brief's bench command (--session-open --pretune-delays), with --dry-run
    # in place of --real: no hardware is contacted.
    add_test(NAME runner_probe_reads_interval0
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --band isdbt
                     --freq-hz 473142000 --session-open --pretune-delays
                     --probe-reads --stream-buffers 0)
    set_tests_properties(runner_probe_reads_interval0 PROPERTIES
        PASS_REGULAR_EXPRESSION
            "F424-WATCH interval 0  t=\\+[0-9]+\\.[0-9]+ ms\\.\\.\\+[0-9]+\\.[0-9]+ ms  value 0x03 -> 0x03  contains-block-write=YES"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # All five labels are required, and the run must end PASS. Each label is a
    # separate test because CTest's PASS_REGULAR_EXPRESSION is a list of
    # alternatives, not a conjunction.
    add_test(NAME runner_probe_reads_post_init_label
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --probe-reads --stream-buffers 0)
    set_tests_properties(runner_probe_reads_post_init_label PROPERTIES
        PASS_REGULAR_EXPRESSION "PROBE POST-INIT   0x4979 = 0x03  in ")

    add_test(NAME runner_probe_reads_pre_post_labels
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --probe-reads --stream-buffers 0)
    set_tests_properties(runner_probe_reads_pre_post_labels PROPERTIES
        PASS_REGULAR_EXPRESSION "PROBE PRE-TUNE    0xF424 = 0x03  in ")

    add_test(NAME runner_probe_reads_final_label
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --probe-reads --stream-buffers 0)
    set_tests_properties(runner_probe_reads_final_label PROPERTIES
        PASS_REGULAR_EXPRESSION "PROBE FINAL       0x49E8 = 0x03  in ")

    add_test(NAME runner_probe_reads_result
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --probe-reads --stream-buffers 0)
    set_tests_properties(runner_probe_reads_result PROPERTIES
        PASS_REGULAR_EXPRESSION "result            PASS \\(probe reads\\)"
        FAIL_REGULAR_EXPRESSION "FAIL")

    # The flag is what turns the probe on: without it, none of its lines exist
    # and the run is the pre-existing default output (which the earlier tests
    # already pin byte for byte at the summary level).
    add_test(NAME runner_probe_reads_absent_by_default
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --stream-buffers 0)
    set_tests_properties(runner_probe_reads_absent_by_default PROPERTIES
        PASS_REGULAR_EXPRESSION "tune preamble.*skipped, 0 band-select writes"
        FAIL_REGULAR_EXPRESSION
            "PROBE |F424-WATCH|failed|cannot open|finished with error")

    # Usage guards: the probe needs the full cold init, the terrestrial block,
    # and must not be mixed with the quiet experiment.
    add_test(NAME runner_probe_reads_requires_full_init
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads --no-init)
    set_tests_properties(runner_probe_reads_requires_full_init PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --probe-reads requires the full cold init")

    add_test(NAME runner_probe_reads_terrestrial_only
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --band isdbs)
    set_tests_properties(runner_probe_reads_terrestrial_only PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --probe-reads is terrestrial-only")

    add_test(NAME runner_probe_reads_exclusive_with_quiet
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --quiet-tune)
    set_tests_properties(runner_probe_reads_exclusive_with_quiet PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --probe-reads cannot be combined with --quiet-tune")

    # [PROBE2] The extended watch. --watch-secs 0.5 keeps the gate short while
    # still crossing the 250 ms status cadence: sample 1 is taken at t~0 and
    # sample 2 at ~250 ms, and the scripted fake returns 0x03 for every read, so
    # the whole status line is deterministic (lock 0x03 locked, AGC 0x03,
    # page 03 03 03 03 03). A second gate pins the end line's span to the
    # requested 500 ms instead of the v1 300 ms.
    add_test(NAME runner_probe2_status_watch_lines
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --probe-reads --watch-secs 0.5 --stream-buffers 0)
    set_tests_properties(runner_probe2_status_watch_lines PROPERTIES
        PASS_REGULAR_EXPRESSION
            "STATUS-WATCH 2  t=\\+[0-9]+\\.[0-9]+ ms  lock 0x03 locked  agc 0x03  page 03 03 03 03 03"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    add_test(NAME runner_probe2_watch_secs_duration
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --probe-reads --watch-secs 0.5 --stream-buffers 0)
    set_tests_properties(runner_probe2_watch_secs_duration PROPERTIES
        PASS_REGULAR_EXPRESSION "F424-WATCH end  .* 5[0-9][0-9]\\.[0-9]+ ms, "
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # The neutral-address control: the watch moves to 0x1234 (labelled
    # XDATA-WATCH and carrying the address), while PRE-TUNE/POST-TUNE/FINAL stay
    # on 0xF424. Two gates because PASS_REGULAR_EXPRESSION is a list of
    # alternatives, not a conjunction.
    add_test(NAME runner_probe2_watch_addr_control
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --probe-reads --watch-secs 0.4 --watch-addr 0x1234
                     --stream-buffers 0)
    set_tests_properties(runner_probe2_watch_addr_control PROPERTIES
        PASS_REGULAR_EXPRESSION
            "XDATA-WATCH poll 1  addr 0x1234  t=\\+[0-9]+\\.[0-9]+ ms  value 0x03"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    add_test(NAME runner_probe2_watch_addr_keeps_f424_bracket
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --session-open
                     --probe-reads --watch-secs 0.4 --watch-addr 0x1234
                     --stream-buffers 0)
    set_tests_properties(runner_probe2_watch_addr_keeps_f424_bracket PROPERTIES
        PASS_REGULAR_EXPRESSION
            "PROBE PRE-TUNE    0xF424 = 0x03  in "
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # Range guards: both flags refuse out-of-range values before the device is
    # opened. 0.1 s and 31 s are outside 0.3..30; 0x10000 is not a 16-bit XDATA
    # address.
    add_test(NAME runner_probe2_watch_secs_min
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.1)
    set_tests_properties(runner_probe2_watch_secs_min PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --watch-secs takes 0.3..30 seconds")

    add_test(NAME runner_probe2_watch_secs_max
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 31)
    set_tests_properties(runner_probe2_watch_secs_max PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --watch-secs takes 0.3..30 seconds")

    add_test(NAME runner_probe2_watch_addr_range
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-addr 0x10000)
    set_tests_properties(runner_probe2_watch_addr_range PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --watch-addr takes a 16-bit XDATA address")

    # Both new flags are accepted and inert without --probe-reads, matching the
    # tree's convention for mode-specific flags: no probe line, no watch line,
    # and the ordinary run still passes.
    add_test(NAME runner_probe2_flags_inert_without_probe
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --watch-secs 2
                     --watch-addr 0x1234 --stream-buffers 0)
    set_tests_properties(runner_probe2_flags_inert_without_probe PROPERTIES
        PASS_REGULAR_EXPRESSION "result            PASS"
        FAIL_REGULAR_EXPRESSION
            "PROBE |WATCH|failed|cannot open|finished with error")

    # [PROBE3] The three scheduling controls. Each gate pins one property; CTest's
    # PASS_REGULAR_EXPRESSION is a list of alternatives, not a conjunction, so
    # properties that must hold together are split across tests.
    #
    # Endpoint-only: no STATUS-WATCH during the watch, and the end-line counters
    # show zero samples and zero inserts. The FINAL status block still prints.
    add_test(NAME runner_probe3_endpoint_only
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.5 --status-interval-ms 0
                     --stream-buffers 0)
    set_tests_properties(runner_probe3_endpoint_only PROPERTIES
        PASS_REGULAR_EXPRESSION
            "status-samples=0, status-inserts=0, watch-status-blocks=0"
        FAIL_REGULAR_EXPRESSION
            "STATUS-WATCH|STATUS-INSERT|failed|cannot open|finished with error")

    add_test(NAME runner_probe3_endpoint_only_context
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.5 --status-interval-ms 0
                     --stream-buffers 0)
    set_tests_properties(runner_probe3_endpoint_only_context PROPERTIES
        PASS_REGULAR_EXPRESSION
            "status page off \\(endpoint-only\\)"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # The endpoint-only arm keeps exactly one FINAL status block.
    add_test(NAME runner_probe3_endpoint_only_final_status
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.5 --status-interval-ms 0
                     --stream-buffers 0)
    set_tests_properties(runner_probe3_endpoint_only_final_status PROPERTIES
        PASS_REGULAR_EXPRESSION
            "probe schedule    0 status sample\\(s\\) during watch, 0 insert\\(s\\), 1 status block\\(s\\) total"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # One insert at the first 10 ms slot at/after +21 ms: exactly one
    # STATUS-INSERT line, with its timestamp, lock, AGC and page; no scheduled
    # STATUS-WATCH (endpoint-only). Slot 3 is t=+30 ms.
    add_test(NAME runner_probe3_insert_once
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.5 --status-interval-ms 0
                     --insert-status-at-ms 21 --stream-buffers 0)
    set_tests_properties(runner_probe3_insert_once PROPERTIES
        PASS_REGULAR_EXPRESSION
            "STATUS-INSERT 1  t=\\+3[0-9]\\.[0-9]+ ms  lock 0x03 locked  agc 0x03  page 03 03 03 03 03"
        FAIL_REGULAR_EXPRESSION
            "STATUS-WATCH|failed|cannot open|finished with error")

    add_test(NAME runner_probe3_insert_counters
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.5 --status-interval-ms 0
                     --insert-status-at-ms 21 --stream-buffers 0)
    set_tests_properties(runner_probe3_insert_counters PROPERTIES
        PASS_REGULAR_EXPRESSION
            "status-samples=0, status-inserts=1, watch-status-blocks=1"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # Silence at +100 ms: the poll count stops at 10 (slots 0..90 ms) and the
    # WATCH-SILENCE line carries the boundary timestamp and that count. The
    # fake-transport OUT-frame evidence for the same property is the
    # probe_silence_stops_polls unit case.
    add_test(NAME runner_probe3_silence
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.5 --status-interval-ms 0
                     --silent-after-ms 100 --stream-buffers 0)
    set_tests_properties(runner_probe3_silence PROPERTIES
        PASS_REGULAR_EXPRESSION
            "WATCH-SILENCE  t=\\+[0-9]+\\.[0-9]+ ms  poll\\(s\\) 10"
        FAIL_REGULAR_EXPRESSION
            "STATUS-WATCH|failed|cannot open|finished with error")

    add_test(NAME runner_probe3_silence_end_line
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.5 --status-interval-ms 0
                     --silent-after-ms 100 --stream-buffers 0)
    set_tests_properties(runner_probe3_silence_end_line PROPERTIES
        PASS_REGULAR_EXPRESSION "F424-WATCH end  10 poll\\(s\\), 11 interval\\(s\\)"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # Silence at +0 ms: not even the first poll is issued.
    add_test(NAME runner_probe3_silence_at_zero
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.5 --status-interval-ms 0
                     --silent-after-ms 0 --stream-buffers 0)
    set_tests_properties(runner_probe3_silence_at_zero PROPERTIES
        PASS_REGULAR_EXPRESSION
            "WATCH-SILENCE  t=\\+[0-9]+\\.[0-9]+ ms  poll\\(s\\) 0"
        FAIL_REGULAR_EXPRESSION
            "F424-WATCH poll|failed|cannot open|finished with error")

    # A non-zero interval still samples on schedule: 500 ms at 100 ms is
    # t=0,100,200,300,400 (five samples) and the end-line counter agrees.
    add_test(NAME runner_probe3_status_interval
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.5 --status-interval-ms 100
                     --stream-buffers 0)
    set_tests_properties(runner_probe3_status_interval PROPERTIES
        PASS_REGULAR_EXPRESSION
            "status-samples=5, status-inserts=0, watch-status-blocks=5"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # Invalid ranges and the insert/silence conflict are usage errors before the
    # device is opened.
    add_test(NAME runner_probe3_status_interval_range
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --status-interval-ms 10001)
    set_tests_properties(runner_probe3_status_interval_range PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --status-interval-ms takes 0..10000 milliseconds")

    add_test(NAME runner_probe3_insert_range
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 1 --insert-status-at-ms 1001)
    set_tests_properties(runner_probe3_insert_range PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --insert-status-at-ms 1001 is outside 0..1000 ms")

    add_test(NAME runner_probe3_silence_range
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 1 --silent-after-ms 1001)
    set_tests_properties(runner_probe3_silence_range PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --silent-after-ms 1001 is outside 0..1000 ms")

    add_test(NAME runner_probe3_insert_silence_conflict
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 1 --insert-status-at-ms 500
                     --silent-after-ms 500)
    set_tests_properties(runner_probe3_insert_silence_conflict PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --insert-status-at-ms must be earlier than --silent-after-ms")

    # All three flags are accepted and inert without --probe-reads.
    add_test(NAME runner_probe3_flags_inert_without_probe
             COMMAND $<TARGET_FILE:xit_runner> --dry-run
                     --status-interval-ms 0 --insert-status-at-ms 21
                     --silent-after-ms 100 --stream-buffers 0)
    set_tests_properties(runner_probe3_flags_inert_without_probe PROPERTIES
        PASS_REGULAR_EXPRESSION "result            PASS"
        FAIL_REGULAR_EXPRESSION
            "WATCH|STATUS-|probe schedule|failed|cannot open|finished with error")

    # With the flags absent the end line and the context block stay exactly the
    # v2 form: no WATCH-CONFIG, no scheduling counters.
    # [PROBE4] --stream-after-watch: the TS observation replaces FINAL. The
    # schedule proof is the runner's own command-frame delta across the stream
    # start (it must be 0); the unit case probe_stream_no_command_between_watch_and_start
    # asserts the same thing on the fake transport's recorded frame sequence.
    add_test(NAME runner_probe4_stream_schedule_proof
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.4 --status-interval-ms 0 --silent-after-ms 0
                     --stream-after-watch --stream-secs 1 --stream-buffers 0)
    set_tests_properties(runner_probe4_stream_schedule_proof PROPERTIES
        PASS_REGULAR_EXPRESSION
            "0 command frame\\(s\\) between watch end and stream start"
        FAIL_REGULAR_EXPRESSION
            "PROBE FINAL|FINAL-STATUS|failed|cannot open|finished with error")

    add_test(NAME runner_probe4_stream_verdict
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.4 --status-interval-ms 0 --silent-after-ms 0
                     --stream-after-watch --stream-secs 1 --stream-buffers 0)
    set_tests_properties(runner_probe4_stream_verdict PROPERTIES
        PASS_REGULAR_EXPRESSION "stream verdict    STREAM-FLOWING"
        FAIL_REGULAR_EXPRESSION
            "PROBE FINAL|FINAL-STATUS|failed|cannot open|finished with error")

    # The scripted stream marks every 188-byte grid position 0x17, so the
    # fractions are exact: 0x47 is 0.000000 and 0x17 is 1.000000.
    add_test(NAME runner_probe4_stream_sync_fractions
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.4 --status-interval-ms 0 --silent-after-ms 0
                     --stream-after-watch --stream-secs 1 --stream-buffers 0)
    set_tests_properties(runner_probe4_stream_sync_fractions PROPERTIES
        PASS_REGULAR_EXPRESSION
            "0x47 0 \\(0\\.000000\\), 0x17 [0-9]+ \\(1\\.000000\\)"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    add_test(NAME runner_probe4_stream_result
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.4 --status-interval-ms 0 --silent-after-ms 0
                     --stream-after-watch --stream-secs 1 --stream-buffers 0)
    set_tests_properties(runner_probe4_stream_result PROPERTIES
        PASS_REGULAR_EXPRESSION
            "result            PASS \\(probe reads, stream-after-watch\\)"
        FAIL_REGULAR_EXPRESSION "FAIL")

    # The default --stream-secs is 5 s; the context line is printed before the
    # watch, so the gate pins the default without guessing at the byte count.
    add_test(NAME runner_probe4_stream_default_secs
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.3 --status-interval-ms 0 --silent-after-ms 0
                     --stream-after-watch --stream-buffers 0)
    set_tests_properties(runner_probe4_stream_default_secs PROPERTIES
        PASS_REGULAR_EXPRESSION
            "probe stream      STREAM-AFTER-WATCH 5 s; no status block read and no FINAL register reads after the watch"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # --endpoint-double-read: two FINAL-STATUS lines, 100 ms apart, with the
    # agreement line. The unit case counts exactly two blocks.
    add_test(NAME runner_probe4_double_read_first
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.3 --status-interval-ms 0
                     --endpoint-double-read --stream-buffers 0)
    set_tests_properties(runner_probe4_double_read_first PROPERTIES
        PASS_REGULAR_EXPRESSION
            "FINAL-STATUS-1  t=\\+[0-9]+\\.[0-9]+ ms  lock 0x03 locked  agc 0x03  page 03 03 03 03 03"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    add_test(NAME runner_probe4_double_read_second
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.3 --status-interval-ms 0
                     --endpoint-double-read --stream-buffers 0)
    set_tests_properties(runner_probe4_double_read_second PROPERTIES
        PASS_REGULAR_EXPRESSION
            "FINAL-STATUS-2  t=\\+[0-9]+\\.[0-9]+ ms  lock 0x03 locked  agc 0x03  page 03 03 03 03 03"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    add_test(NAME runner_probe4_double_read_agree
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.3 --status-interval-ms 0
                     --endpoint-double-read --stream-buffers 0)
    set_tests_properties(runner_probe4_double_read_agree PROPERTIES
        PASS_REGULAR_EXPRESSION "FINAL-STATUS-AGREE  yes"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # Both flags: --stream-after-watch wins, says so, and no FINAL status line
    # exists.
    add_test(NAME runner_probe4_stream_wins_over_double
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.4 --status-interval-ms 0 --silent-after-ms 0
                     --stream-after-watch --stream-secs 1 --endpoint-double-read
                     --stream-buffers 0)
    set_tests_properties(runner_probe4_stream_wins_over_double PROPERTIES
        PASS_REGULAR_EXPRESSION
            "probe double      --endpoint-double-read ignored \\(--stream-after-watch wins: FINAL is skipped\\)"
        FAIL_REGULAR_EXPRESSION
            "FINAL-STATUS|PROBE FINAL|failed|cannot open|finished with error")

    # --stream-secs range: 1 and 60 parse (the run then refuses --no-init), 0,
    # 61 and non-numeric text are usage errors.
    add_test(NAME runner_probe4_stream_secs_min
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --stream-secs 1 --no-init)
    set_tests_properties(runner_probe4_stream_secs_min PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --probe-reads requires the full cold init")

    add_test(NAME runner_probe4_stream_secs_max
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --stream-secs 60 --no-init)
    set_tests_properties(runner_probe4_stream_secs_max PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --probe-reads requires the full cold init")

    add_test(NAME runner_probe4_stream_secs_zero
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --stream-secs 0)
    set_tests_properties(runner_probe4_stream_secs_zero PROPERTIES
        PASS_REGULAR_EXPRESSION "usage error: --stream-secs takes 1..60 seconds")

    add_test(NAME runner_probe4_stream_secs_over
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --stream-secs 61)
    set_tests_properties(runner_probe4_stream_secs_over PROPERTIES
        PASS_REGULAR_EXPRESSION "usage error: --stream-secs takes 1..60 seconds")

    add_test(NAME runner_probe4_stream_secs_nonnumeric
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --stream-secs abc)
    set_tests_properties(runner_probe4_stream_secs_nonnumeric PROPERTIES
        PASS_REGULAR_EXPRESSION "usage error: --stream-secs takes 1..60 seconds")

    # Both flags are accepted and inert without --probe-reads.
    add_test(NAME runner_probe4_flags_inert_without_probe
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --stream-after-watch
                     --stream-secs 1 --endpoint-double-read --stream-buffers 0)
    set_tests_properties(runner_probe4_flags_inert_without_probe PROPERTIES
        PASS_REGULAR_EXPRESSION "result            PASS"
        FAIL_REGULAR_EXPRESSION
            "STREAM-AFTER-WATCH|FINAL-STATUS|probe stream|probe double|failed|cannot open|finished with error")

    # No PROBE4 flag: the FINAL path is the single status block it always was.
    add_test(NAME runner_probe4_default_final_unchanged
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.5 --stream-buffers 0)
    set_tests_properties(runner_probe4_default_final_unchanged PROPERTIES
        PASS_REGULAR_EXPRESSION "lock byte +0x03  locked"
        FAIL_REGULAR_EXPRESSION
            "FINAL-STATUS|STREAM-AFTER-WATCH|probe stream|probe double|failed|cannot open|finished with error")

    # [TAKEOVER] The handover mode. Every case is a dry run against the fake
    # backend: no hardware, no libusb, no privilege.
    #
    # The safety guards: every flag that requests init/session behaviour is a
    # usage error, and the message names the offending flags. One case per
    # family, so a regression in the conflict list is visible by name.
    add_test(NAME runner_takeover_conflict_session_open
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --session-open)
    set_tests_properties(runner_takeover_conflict_session_open PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --takeover cannot be combined with --session-open")

    add_test(NAME runner_takeover_conflict_init_only
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --init-only)
    set_tests_properties(runner_takeover_conflict_init_only PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --takeover cannot be combined with --init-only")

    add_test(NAME runner_takeover_conflict_firmware_only
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --firmware-only)
    set_tests_properties(runner_takeover_conflict_firmware_only PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --takeover cannot be combined with --firmware-only")

    add_test(NAME runner_takeover_conflict_tune_conv
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --tune-conv)
    set_tests_properties(runner_takeover_conflict_tune_conv PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --takeover cannot be combined with --tune-conv")

    add_test(NAME runner_takeover_conflict_startup_live
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --startup-live-conv)
    set_tests_properties(runner_takeover_conflict_startup_live PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --takeover cannot be combined with --startup-live-conv")

    add_test(NAME runner_takeover_conflict_quiet
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --quiet-tune)
    set_tests_properties(runner_takeover_conflict_quiet PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --takeover cannot be combined with --quiet-tune")

    # The mode line and the already-initialised warning are printed before the
    # first frame, so a bench log names the mode even if the tune fails.
    add_test(NAME runner_takeover_mode_line
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --probe-reads --watch-secs 0.3 --status-interval-ms 0
                     --stream-buffers 0)
    set_tests_properties(runner_takeover_mode_line PROPERTIES
        PASS_REGULAR_EXPRESSION
            "mode              DRY RUN \\(scripted transport, no hardware\\), TAKEOVER")

    add_test(NAME runner_takeover_warning
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --probe-reads --watch-secs 0.3 --status-interval-ms 0
                     --stream-buffers 0)
    set_tests_properties(runner_takeover_warning PROPERTIES
        PASS_REGULAR_EXPRESSION
            "takeover          WARNING: device assumed ALREADY INITIALISED")

    # The schedule proof is the brief's decisive assertion: the fake
    # transport's recorded pre-tune frames are EXACTLY the four probe reads,
    # with zero firmware-upload (0x29) frames and zero non-probe frames. The
    # runner aborts the run if this is not true, so the PASS line is a
    # computed result, not a claim.
    add_test(NAME runner_takeover_schedule_proof
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --probe-reads --watch-secs 0.3 --status-interval-ms 0
                     --stream-buffers 0)
    set_tests_properties(runner_takeover_schedule_proof PROPERTIES
        PASS_REGULAR_EXPRESSION
            "takeover proof    pre-tune frames 4 \\(expected 4 probe reads\\), non-probe frames 0, firmware upload \\(0x29\\) frames 0: PASS"
        FAIL_REGULAR_EXPRESSION
            "FAIL|failed|cannot open|finished with error")

    # No init replay and no session-open line: both say they were skipped.
    add_test(NAME runner_takeover_no_init_frames
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --probe-reads --watch-secs 0.3 --status-interval-ms 0
                     --stream-buffers 0)
    set_tests_properties(runner_takeover_no_init_frames PROPERTIES
        PASS_REGULAR_EXPRESSION
            "init replay       skipped \\(TAKEOVER: no init replay, no firmware upload\\)"
        FAIL_REGULAR_EXPRESSION
            "init replay       408|session open      167|failed|cannot open|finished with error")

    # POST-TAKEOVER labelling: the four read lines and the summary line.
    add_test(NAME runner_takeover_post_takeover_label
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --probe-reads --watch-secs 0.3 --status-interval-ms 0
                     --stream-buffers 0)
    set_tests_properties(runner_takeover_post_takeover_label PROPERTIES
        PASS_REGULAR_EXPRESSION "PROBE POST-TAKEOVER 0x4979 = 0x03  in "
        FAIL_REGULAR_EXPRESSION
            "PROBE POST-INIT|failed|cannot open|finished with error")

    add_test(NAME runner_takeover_summary_label
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --probe-reads --watch-secs 0.3 --status-interval-ms 0
                     --stream-buffers 0)
    set_tests_properties(runner_takeover_summary_label PROPERTIES
        PASS_REGULAR_EXPRESSION "probe summary     POST-TAKEOVER 0x4979=0x03"
        FAIL_REGULAR_EXPRESSION
            "probe summary     POST-INIT|failed|cannot open|finished with error")

    # Exit/verdict semantics unchanged: the probe PASS criterion is still the
    # same, and --no-init (redundant under takeover) is accepted.
    add_test(NAME runner_takeover_probe_result
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --probe-reads --watch-secs 0.3 --status-interval-ms 0
                     --stream-buffers 0)
    set_tests_properties(runner_takeover_probe_result PROPERTIES
        PASS_REGULAR_EXPRESSION "result            PASS \\(probe reads\\)"
        FAIL_REGULAR_EXPRESSION "FAIL")

    add_test(NAME runner_takeover_probe_accepts_no_init
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --probe-reads --no-init --watch-secs 0.3
                     --status-interval-ms 0 --stream-buffers 0)
    set_tests_properties(runner_takeover_probe_accepts_no_init PROPERTIES
        PASS_REGULAR_EXPRESSION
            "takeover proof    pre-tune frames 4 \\(expected 4 probe reads\\)"
        FAIL_REGULAR_EXPRESSION "usage error|failed|cannot open|finished with error")

    # The handover without --probe-reads: zero pre-tune frames, so the very
    # first device command is the tune.
    add_test(NAME runner_takeover_without_probe
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --stream-buffers 0)
    set_tests_properties(runner_takeover_without_probe PROPERTIES
        PASS_REGULAR_EXPRESSION
            "takeover proof    pre-tune frames 0 \\(expected 0 probe reads\\), non-probe frames 0, firmware upload \\(0x29\\) frames 0: PASS"
        FAIL_REGULAR_EXPRESSION
            "init replay       408|failed|cannot open|finished with error")

    # Composition with --stream-after-watch: the existing PROBE4 proof must
    # still hold, i.e. zero command frames between watch end and stream start.
    add_test(NAME runner_takeover_stream_composition
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --probe-reads --watch-secs 0.4 --status-interval-ms 0
                     --silent-after-ms 0 --stream-after-watch --stream-secs 1
                     --stream-buffers 0)
    set_tests_properties(runner_takeover_stream_composition PROPERTIES
        PASS_REGULAR_EXPRESSION
            "0 command frame\\(s\\) between watch end and stream start"
        FAIL_REGULAR_EXPRESSION
            "STATUS-WATCH|PROBE FINAL|FINAL-STATUS|failed|cannot open|finished with error")

    add_test(NAME runner_takeover_stream_verdict
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --probe-reads --watch-secs 0.4 --status-interval-ms 0
                     --silent-after-ms 0 --stream-after-watch --stream-secs 1
                     --stream-buffers 0)
    set_tests_properties(runner_takeover_stream_verdict PROPERTIES
        PASS_REGULAR_EXPRESSION "stream verdict    STREAM-FLOWING"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # Composition with --endpoint-double-read (the H2 arm shape, shortened).
    add_test(NAME runner_takeover_double_read
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --takeover
                     --probe-reads --watch-secs 0.3 --status-interval-ms 0
                     --endpoint-double-read --stream-buffers 0)
    set_tests_properties(runner_takeover_double_read PROPERTIES
        PASS_REGULAR_EXPRESSION "FINAL-STATUS-AGREE  yes"
        FAIL_REGULAR_EXPRESSION
            "PROBE POST-INIT|failed|cannot open|finished with error")

    # [FIX1/FIX2B] The three RETUNE-ANALYSIS candidate flags. Every arm is the
    # baseline bench flag set with --dry-run in place of --real; the probe-only
    # flags are accepted and inert without --probe-reads, so these exercise the
    # normal poll/stream path the bench baseline uses. FIX2B makes the settle
    # (candidate 1) the default, so the default arm now permits (and
    # runner_fix2b_default_settle asserts) the settle line while still
    # forbidding the two opt-in lines. Each flag arm asserts its own line and,
    # for the retune, the second poll after the warm composition.
    # [FIX2C] The vendor retune and the shared stream heartbeat are now the
    # default, so the old "no new lines" pin is inverted: the default arm must
    # show both and still finish PASS. --no-retune-after-lock restores the
    # retune-free arm in the next gate.
    add_test(NAME runner_fix1_default_no_new_lines
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --band isdbt
                     --freq-hz 473142000 --session-open --pretune-delays
                     --watch-secs 10 --status-interval-ms 0
                     --stream-after-watch --stream-secs 5 --stream-buffers 0)
    set_tests_properties(runner_fix1_default_no_new_lines PROPERTIES
        PASS_REGULAR_EXPRESSION
            "retune-after-lock  lock 0x03 after 1 poll\\(s\\)|stream triple     0xD8E9 <- 0x01|result            PASS \\(offline chain complete\\)"
        FAIL_REGULAR_EXPRESSION
            "failed|cannot open|finished with error")

    add_test(NAME runner_fix1_postamble_delay
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --band isdbt
                     --freq-hz 473142000 --session-open --pretune-delays
                     --watch-secs 10 --status-interval-ms 0
                     --stream-after-watch --stream-secs 5
                     --postamble-delay-ms 55 --stream-buffers 0)
    set_tests_properties(runner_fix1_postamble_delay PROPERTIES
        PASS_REGULAR_EXPRESSION
            "postamble delay   55 ms between the 18-byte tune write and the postamble"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    add_test(NAME runner_fix1_retune_after_lock
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --band isdbt
                     --freq-hz 473142000 --session-open --pretune-delays
                     --watch-secs 10 --status-interval-ms 0
                     --stream-after-watch --stream-secs 5
                     --retune-after-lock --stream-buffers 0)
    set_tests_properties(runner_fix1_retune_after_lock PROPERTIES
        PASS_REGULAR_EXPRESSION
            "retune-after-lock  lock 0x03 after 1 poll\\(s\\), sending one warm retune \\(pretune delays OFF\\)"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    add_test(NAME runner_fix1_retune_second_poll
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --band isdbt
                     --freq-hz 473142000 --session-open --pretune-delays
                     --watch-secs 10 --status-interval-ms 0
                     --stream-after-watch --stream-secs 5
                     --retune-after-lock --stream-buffers 0)
    set_tests_properties(runner_fix1_retune_second_poll PROPERTIES
        PASS_REGULAR_EXPRESSION
            "lock              locked \\(0x03\\) after 2 poll\\(s\\)"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    add_test(NAME runner_fix1_stream_triple_frames
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --band isdbt
                     --freq-hz 473142000 --session-open --pretune-delays
                     --watch-secs 10 --status-interval-ms 0
                     --stream-after-watch --stream-secs 5
                     --stream-triple --stream-buffers 0)
    set_tests_properties(runner_fix1_stream_triple_frames PROPERTIES
        PASS_REGULAR_EXPRESSION "stream triple     0xD8E9 <- 0x01"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    add_test(NAME runner_fix1_stream_triple_read
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --band isdbt
                     --freq-hz 473142000 --session-open --pretune-delays
                     --watch-secs 10 --status-interval-ms 0
                     --stream-after-watch --stream-secs 5
                     --stream-triple --stream-buffers 0)
    set_tests_properties(runner_fix1_stream_triple_read PROPERTIES
        PASS_REGULAR_EXPRESSION "stream triple     0xD8E6 -> 0x03"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # In probe stream mode the triple is the last command traffic before the
    # stream start, so the PROBE4 delta line counts its three frames; without
    # the flag the same line stays 0 (the existing PROBE4 gate).
    add_test(NAME runner_fix1_probe_triple_delta
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --probe-reads
                     --watch-secs 0.4 --status-interval-ms 0
                     --silent-after-ms 0 --stream-after-watch --stream-secs 1
                     --stream-triple --stream-buffers 0)
    set_tests_properties(runner_fix1_probe_triple_delta PROPERTIES
        PASS_REGULAR_EXPRESSION
            "3 command frame\\(s\\) between watch end and stream start"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # --retune-after-lock replays the warm TERRESTRIAL composition; the
    # satellite band has no warm body in this build and is refused before the
    # device is opened.
    add_test(NAME runner_fix1_retune_rejects_satellite
             COMMAND sh -c "$<TARGET_FILE:xit_runner> --dry-run --band isdbs --retune-after-lock --stream-buffers 0 2>&1 | grep -q 'usage error: --retune-after-lock is terrestrial-only'")

    # [FIX2/FIX2B] A device that only ever answers 0x10 must NOT end the
    # acquisition on the first poll: the five-frame loop spends the 3 s window
    # at the vendor's 10 ms cadence and reports the last state. The default
    # --lock-tries 300 is the hard cap, so the run reports exactly 300 polls
    # (the window/interval+1 = 301 bound is not reached first). The old loop
    # stopped after one poll and reported the same 0x10, which is the bug the
    # bench saw.
    add_test(NAME runner_fix2_no_signal_spends_the_window
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --band isdbt
                     --freq-hz 539142000 --session-open --pretune-delays
                     --lock-marker 16 --stream-buffers 0)
    set_tests_properties(runner_fix2_no_signal_spends_the_window PROPERTIES
        PASS_REGULAR_EXPRESSION
            "lock              no signal \\(0x10\\) after 300 poll\\(s\\)"
        FAIL_REGULAR_EXPRESSION
            "after 1 poll|after ([1-9][0-9]?|2[0-9][0-9]) poll|failed|cannot open|finished with error")

    # [FIX2B] The vendor settle is the default: the 55 ms line appears without
    # --postamble-delay-ms, and it is the only tune-timing change (no frame).
    add_test(NAME runner_fix2b_default_settle
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --band isdbt
                     --freq-hz 539142000 --session-open --pretune-delays
                     --stream-buffers 0)
    set_tests_properties(runner_fix2b_default_settle PROPERTIES
        PASS_REGULAR_EXPRESSION
            "postamble delay   55 ms \\(default; vendor 51-52 ms\\) between the 18-byte tune write and the postamble"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # [FIX2C] The default post-lock sequence: one warm retune after the first
    # 0x03, a fresh 3 s acquisition, then the shared stream heartbeat. The
    # second poll is the re-acquisition (the fake locks immediately in both).
    # CTest's PASS regex is an alternation, so each required line is its own
    # gate rather than one "|"-joined expression.
    add_test(NAME runner_fix2c_default_retune
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --band isdbt
                     --freq-hz 473142000 --session-open --pretune-delays
                     --stream-buffers 0)
    set_tests_properties(runner_fix2c_default_retune PROPERTIES
        PASS_REGULAR_EXPRESSION
            "retune-after-lock  lock 0x03 after 1 poll\\(s\\), sending one warm retune \\(pretune delays OFF\\)"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    add_test(NAME runner_fix2c_default_heartbeat
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --band isdbt
                     --freq-hz 473142000 --session-open --pretune-delays
                     --stream-buffers 0)
    set_tests_properties(runner_fix2c_default_heartbeat PROPERTIES
        PASS_REGULAR_EXPRESSION "stream triple     0xD8E6 -> 0x03"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    add_test(NAME runner_fix2c_default_second_poll
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --band isdbt
                     --freq-hz 473142000 --session-open --pretune-delays
                     --stream-buffers 0)
    set_tests_properties(runner_fix2c_default_second_poll PROPERTIES
        PASS_REGULAR_EXPRESSION
            "lock              locked \\(0x03\\) after 2 poll\\(s\\)"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # [FIX2C] --no-retune-after-lock is the explicit opt-out: the acquisition
    # stops at the first 0x03 and the shared heartbeat is still sent.
    add_test(NAME runner_fix2c_no_retune
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --band isdbt
                     --freq-hz 473142000 --session-open --pretune-delays
                     --no-retune-after-lock --stream-buffers 0)
    set_tests_properties(runner_fix2c_no_retune PROPERTIES
        PASS_REGULAR_EXPRESSION
            "stream triple     0xD8E9 <- 0x01|lock              locked \\(0x03\\) after 1 poll\\(s\\)"
        FAIL_REGULAR_EXPRESSION
            "retune-after-lock|failed|cannot open|finished with error")

    # [FIX2C] The satellite band has no captured post-lock retune, so the auto
    # default must not invent one; the explicit flag is still refused.
    add_test(NAME runner_fix2c_satellite_skips_retune
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --band isdbs
                     --freq-hz 11996000000 --session-open --pretune-delays
                     --stream-buffers 0)
    set_tests_properties(runner_fix2c_satellite_skips_retune PROPERTIES
        PASS_REGULAR_EXPRESSION
            "lock              locked \\(0x03\\) after 1 poll\\(s\\)"
        FAIL_REGULAR_EXPRESSION
            "retune-after-lock|failed|cannot open|finished with error")

    # [FIX2B] --postamble-delay-ms 0 is the documented A/B escape hatch: it
    # restores the pre-FIX1 zero-gap timing and says so.
    add_test(NAME runner_fix2b_zero_settle_is_explicit
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --band isdbt
                     --freq-hz 539142000 --session-open --pretune-delays
                     --postamble-delay-ms 0 --stream-buffers 0)
    set_tests_properties(runner_fix2b_zero_settle_is_explicit PROPERTIES
        PASS_REGULAR_EXPRESSION
            "postamble delay   0 ms \\(explicit; pre-FIX1 zero-gap timing\\) between the 18-byte tune write and the postamble"
        FAIL_REGULAR_EXPRESSION "failed|cannot open|finished with error")

    # [FIX3] The terrestrial channel scan, end to end on the fake backend. The
    # summary line is the assertion: 40 rows, and the locked/no-signal split
    # follows --lock-marker (the fake's scripted status byte). Each case writes
    # its own JSON file so a parallel ctest run cannot interleave them.
    add_test(NAME runner_scan_terrestrial_locked
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --scan-terrestrial
                     --lock-marker 0x03
                     --scan-out ${CMAKE_CURRENT_BINARY_DIR}/scan-locked.json)
    set_tests_properties(runner_scan_terrestrial_locked PROPERTIES
        PASS_REGULAR_EXPRESSION
            "scan summary      40 channel\\(s\\): 40 locked, 0 no_signal"
        FAIL_REGULAR_EXPRESSION
            "failed|cannot open|finished with error")

    add_test(NAME runner_scan_terrestrial_empty
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --scan-terrestrial
                     --lock-marker 0x10
                     --scan-out ${CMAKE_CURRENT_BINARY_DIR}/scan-empty.json)
    set_tests_properties(runner_scan_terrestrial_empty PROPERTIES
        PASS_REGULAR_EXPRESSION
            "scan summary      40 channel\\(s\\): 0 locked, 40 no_signal"
        FAIL_REGULAR_EXPRESSION
            "failed|cannot open|finished with error")

    # [FIX3B] A no-signal channel must not send the status block: its progress
    # line carries agc "-" (the old unconditional block would print a byte).
    add_test(NAME runner_scan_terrestrial_empty_no_agc
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --scan-terrestrial
                     --lock-marker 0x10
                     --scan-out ${CMAKE_CURRENT_BINARY_DIR}/scan-empty-noagc.json)
    set_tests_properties(runner_scan_terrestrial_empty_no_agc PROPERTIES
        PASS_REGULAR_EXPRESSION
            "scan ch 13/52  473142000 Hz  no_signal  agc -"
        FAIL_REGULAR_EXPRESSION
            "failed|cannot open|finished with error")

    # The scan is one session and one formula: the header lines pin both, and
    # the first channel's 473142000 Hz proves the table starts where it says.
    add_test(NAME runner_scan_terrestrial_formula
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --scan-terrestrial
                     --lock-marker 0x03
                     --scan-out ${CMAKE_CURRENT_BINARY_DIR}/scan-formula.json)
    set_tests_properties(runner_scan_terrestrial_formula PROPERTIES
        PASS_REGULAR_EXPRESSION
            "scan formula      473142 kHz \\+ \\(ch-13\\) \\* 6000 kHz"
        FAIL_REGULAR_EXPRESSION
            "failed|cannot open|finished with error")

    # Usage guards: terrestrial only, and the full cold init is the sequence
    # the brief specifies.
    add_test(NAME runner_scan_terrestrial_band
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --scan-terrestrial
                     --band isdbs)
    set_tests_properties(runner_scan_terrestrial_band PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --scan-terrestrial is terrestrial-only")

    add_test(NAME runner_scan_terrestrial_requires_init
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --scan-terrestrial
                     --no-init)
    set_tests_properties(runner_scan_terrestrial_requires_init PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --scan-terrestrial requires the full cold init")

    # [FIX5] The satellite plans, end to end on the fake backend. BS-01's row
    # is the brief's cross-check; the generated PSI multiplex gives every locked
    # entry two services.
    add_test(NAME runner_scan_satellite_bs_locked
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --scan-satellite bs
                     --lock-marker 0x03
                     --scan-out ${CMAKE_CURRENT_BINARY_DIR}/scan-bs.json)
    set_tests_properties(runner_scan_satellite_bs_locked PROPERTIES
        PASS_REGULAR_EXPRESSION
            "scan summary      bs: 12 entry\\(s\\): 12 locked, 0 no_signal, 0 error, 24 service\\(s\\)"
        FAIL_REGULAR_EXPRESSION
            "failed|cannot open|finished with error")

    add_test(NAME runner_scan_satellite_bs01_row
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --scan-satellite bs
                     --lock-marker 0x03
                     --scan-out ${CMAKE_CURRENT_BINARY_DIR}/scan-bs01.json)
    set_tests_properties(runner_scan_satellite_bs01_row PROPERTIES
        PASS_REGULAR_EXPRESSION
            "scan BS-01  1/12  11727480000 Hz  locked"
        FAIL_REGULAR_EXPRESSION
            "failed|cannot open|finished with error")

    add_test(NAME runner_scan_satellite_cs_empty
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --scan-satellite cs
                     --lock-marker 0x10
                     --scan-out ${CMAKE_CURRENT_BINARY_DIR}/scan-cs.json)
    set_tests_properties(runner_scan_satellite_cs_empty PROPERTIES
        PASS_REGULAR_EXPRESSION
            "scan summary      cs: 12 entry\\(s\\): 0 locked, 12 no_signal, 0 error"
        FAIL_REGULAR_EXPRESSION
            "failed|cannot open|finished with error")

    add_test(NAME runner_scan_all_three
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --scan-all
                     --lock-marker 0x03
                     --scan-out ${CMAKE_CURRENT_BINARY_DIR}/scan-all.json)
    set_tests_properties(runner_scan_all_three PROPERTIES
        PASS_REGULAR_EXPRESSION
            "result            PASS \\(all-target scan complete\\)"
        FAIL_REGULAR_EXPRESSION
            "failed|cannot open|finished with error")

    add_test(NAME runner_scan_satellite_requires_init
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --scan-satellite
                     --no-init)
    set_tests_properties(runner_scan_satellite_requires_init PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --scan-satellite requires the full cold init")

    add_test(NAME runner_scan_satellite_bad_scope
             COMMAND $<TARGET_FILE:xit_runner> --dry-run --scan-satellite=xx)
    set_tests_properties(runner_scan_satellite_bad_scope PROPERTIES
        PASS_REGULAR_EXPRESSION
            "usage error: --scan-satellite takes bs, cs or all")

endif()
