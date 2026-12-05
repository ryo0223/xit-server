# src/CMakeLists.txt - core library, generated replay tables, backends, runner.

set(XIT_SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR})
set(XIT_ROOT_DIR ${CMAKE_SOURCE_DIR})
set(XIT_COMMITTED_TABLE_DIR ${XIT_SOURCE_DIR}/core/generated)
set(XIT_GENERATED_TABLE_DIR ${CMAKE_BINARY_DIR}/generated)
# BRIEF-CCP7: the tune-span conversation table has its own generator
# (tools/ccp7_extract.py) and its own generated header, and is always committed.
# Keeping it out of XIT_TABLE_NAMES means the five pre-CCP-7 tables - and
# src/core/generated/xit_generated.h - stay byte-identical in this phase.
set(XIT_TUNECONV_TABLE_DIR ${XIT_COMMITTED_TABLE_DIR}/tuneconv)
# BRIEF-CCP8: the pre-tune pacing table has its own generator
# (tools/ccp8_extract.py) and is always committed. It stays out of
# XIT_TABLE_NAMES for the same reason: the pre-CCP-8 tables and
# src/core/generated/xit_generated.h remain untouched by this phase.
set(XIT_PRETUNE_DELAY_TABLE ${XIT_COMMITTED_TABLE_DIR}/xit_pretune_delay_tables.c)

if(NOT EXISTS ${XIT_TUNECONV_TABLE_DIR}/xit_tuneconv_tables.c)
    message(FATAL_ERROR
        "Missing the BRIEF-CCP7 generated conversation table:\n"
        "  ${XIT_TUNECONV_TABLE_DIR}/xit_tuneconv_tables.c\n"
        "Regenerate it from the captures with:\n"
        "  python3 tools/ccp7_extract.py --out src/core/generated/tuneconv\n"
        "    --artifacts artifacts")
endif()

if(NOT EXISTS ${XIT_PRETUNE_DELAY_TABLE})
    message(FATAL_ERROR
        "Missing the BRIEF-CCP8 generated pre-tune delay table:\n"
        "  ${XIT_PRETUNE_DELAY_TABLE}\n"
        "Regenerate it from the captures with:\n"
        "  python3 tools/ccp8_extract.py --out src/core/generated\n"
        "    --artifacts artifacts")
endif()

# --------------------------------------------------------------------------- #
# Replay tables: use the committed ones when present, otherwise generate them
# from artifacts/ at build time. No pcap and no tshark are involved either way.
# --------------------------------------------------------------------------- #

set(XIT_TABLE_NAMES
    xit_generated.h
    xit_fw_replay.c
    xit_init_replay.c
    xit_terr_tables.c
    xit_sat_tables.c
    xit_pretune_tables.c
    xit_startup_tables.c)

set(XIT_USE_COMMITTED_TABLES FALSE)
if(EXISTS ${XIT_COMMITTED_TABLE_DIR}/xit_generated.h)
    if(XIT_GENERATE_TABLES STREQUAL "OFF" OR XIT_GENERATE_TABLES STREQUAL "AUTO")
        set(XIT_USE_COMMITTED_TABLES TRUE)
    endif()
endif()

if(XIT_USE_COMMITTED_TABLES)
    set(XIT_TABLE_SOURCES)
    foreach(name ${XIT_TABLE_NAMES})
        if(name MATCHES "\\.c$")
            list(APPEND XIT_TABLE_SOURCES ${XIT_COMMITTED_TABLE_DIR}/${name})
        endif()
    endforeach()
    set(XIT_TABLE_INCLUDE_DIR ${XIT_COMMITTED_TABLE_DIR})
    message(STATUS "Replay tables: committed copies in src/core/generated")
elseif(XIT_GENERATE_TABLES STREQUAL "OFF")
    message(FATAL_ERROR
        "XIT_GENERATE_TABLES=OFF but src/core/generated/xit_generated.h is missing.\n"
        "Either commit the tables:\n"
        "  python3 tools/gen_tables.py --out src/core/generated\n"
        "or configure with -DXIT_GENERATE_TABLES=AUTO to generate them at build time.")
else()
    find_package(Python3 COMPONENTS Interpreter)
    if(NOT Python3_Interpreter_FOUND)
        message(FATAL_ERROR
            "No committed replay tables and no python3 interpreter.\n"
            "Either run:  python3 tools/gen_tables.py --out src/core/generated\n"
            "or install python3 (the generator uses the standard library only).")
    endif()

    set(XIT_TABLE_OUTPUTS)
    foreach(name ${XIT_TABLE_NAMES})
        list(APPEND XIT_TABLE_OUTPUTS ${XIT_GENERATED_TABLE_DIR}/${name})
    endforeach()

    add_custom_command(
        OUTPUT ${XIT_TABLE_OUTPUTS}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${XIT_GENERATED_TABLE_DIR}
        COMMAND ${Python3_EXECUTABLE} ${XIT_ROOT_DIR}/tools/gen_tables.py
                --out ${XIT_GENERATED_TABLE_DIR}
                --artifacts ${XIT_ROOT_DIR}/artifacts
                --docs ${XIT_ROOT_DIR}/docs
        DEPENDS
            ${XIT_ROOT_DIR}/tools/gen_tables.py
            ${XIT_ROOT_DIR}/artifacts/xit-fw-blocks.txt
            ${XIT_ROOT_DIR}/artifacts/xit-init-trace.txt
            ${XIT_ROOT_DIR}/artifacts/xit-bs-tune-trace.txt
            ${XIT_ROOT_DIR}/artifacts/ccp3-pretune-terrestrial.txt
            ${XIT_ROOT_DIR}/artifacts/ccp3-pretune-satellite.txt
            ${XIT_ROOT_DIR}/artifacts/ccp4-startup-app.txt
            ${XIT_ROOT_DIR}/artifacts/ccp6-startup-fulldelay.txt
            ${XIT_ROOT_DIR}/docs/XIT-SQR100-usb-analysis.md
        COMMENT "Generating XIT replay tables from artifacts/ (stdlib Python, no pcap)"
        VERBATIM)

    set(XIT_TABLE_SOURCES)
    foreach(path ${XIT_TABLE_OUTPUTS})
        if(path MATCHES "\\.c$")
            list(APPEND XIT_TABLE_SOURCES ${path})
        endif()
    endforeach()
    set_source_files_properties(${XIT_TABLE_OUTPUTS} PROPERTIES GENERATED TRUE)
    set(XIT_TABLE_INCLUDE_DIR ${XIT_GENERATED_TABLE_DIR})
    message(STATUS "Replay tables: generated at build time into ${XIT_GENERATED_TABLE_DIR}")
endif()

add_library(xit_tables STATIC ${XIT_TABLE_SOURCES}
    ${XIT_TUNECONV_TABLE_DIR}/xit_tuneconv_tables.c
    ${XIT_PRETUNE_DELAY_TABLE})
target_include_directories(xit_tables
    PUBLIC ${XIT_TABLE_INCLUDE_DIR}
    PUBLIC ${XIT_TUNECONV_TABLE_DIR}
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/core/include)
target_compile_options(xit_tables PRIVATE ${XIT_WARN_FLAGS})

# --------------------------------------------------------------------------- #
# The portable protocol core.
# --------------------------------------------------------------------------- #

add_library(xit_core STATIC
    core/xit_checksum.c
    core/xit_frame.c
    core/xit_commands.c
    core/xit_device.c
    core/xit_replay.c
    core/xit_tune.c
    core/xit_tune_tsid.c
    core/xit_tuneconv.c
    core/xit_scan.c
    core/xit_psi.c
    core/xit_arib.c
    core/xit_arib_table.c
    core/xit_stream.c
    core/xit_card.c
    core/xit_log.c)

target_include_directories(xit_core PUBLIC core/include)
target_compile_options(xit_core PRIVATE ${XIT_WARN_FLAGS})
# No libusb, no ESP-IDF, no OS headers: the core only sees these.
target_link_libraries(xit_core PUBLIC xit_tables)

# --------------------------------------------------------------------------- #
# Fake backend: scripted command transport + synthetic stream transport.
# Used by the tests and by `xit_runner --dry-run`; always built.
# --------------------------------------------------------------------------- #

add_library(xit_backend_fake STATIC backend/fake/xit_fake.c)
target_include_directories(xit_backend_fake PUBLIC backend/fake)
target_compile_options(xit_backend_fake PRIVATE ${XIT_WARN_FLAGS})
target_link_libraries(xit_backend_fake PUBLIC xit_core)

# --------------------------------------------------------------------------- #
# Linux libusb backend: skipped cleanly when the development headers are absent.
# --------------------------------------------------------------------------- #

set(XIT_HAVE_LIBUSB FALSE)

if(XIT_ENABLE_LIBUSB AND NOT XIT_CORE_ONLY)
    find_path(XIT_LIBUSB_INCLUDE_DIR NAMES libusb.h PATH_SUFFIXES libusb-1.0)
    find_library(XIT_LIBUSB_LIBRARY NAMES usb-1.0 libusb-1.0)

    if(XIT_LIBUSB_INCLUDE_DIR AND XIT_LIBUSB_LIBRARY)
        set(XIT_HAVE_LIBUSB TRUE)
        add_library(xit_backend_libusb STATIC backend/linux_libusb/xit_libusb.c)
        target_include_directories(xit_backend_libusb
            PUBLIC backend/linux_libusb
            PRIVATE ${XIT_LIBUSB_INCLUDE_DIR})
        target_compile_options(xit_backend_libusb PRIVATE ${XIT_WARN_FLAGS})
        target_link_libraries(xit_backend_libusb PUBLIC xit_core
                              PRIVATE ${XIT_LIBUSB_LIBRARY})

        find_package(Threads REQUIRED)
        target_link_libraries(xit_backend_libusb PRIVATE Threads::Threads)
        message(STATUS "libusb backend: enabled (${XIT_LIBUSB_LIBRARY})")
    else()
        message(STATUS
            "libusb backend: SKIPPED - libusb-1.0 development files not found.\n"
            "  Built instead: the portable core, the fake backend, the tests and\n"
            "  `xit_runner --dry-run` (scripted transport, no hardware).\n"
            "  Install libusb-1.0-0-dev to build the real backend; nothing else changes.")
    endif()
endif()

# --------------------------------------------------------------------------- #
# Runner: CLI + --dry-run. The real path only exists with libusb.
# --------------------------------------------------------------------------- #

if(XIT_BUILD_RUNNER AND NOT XIT_CORE_ONLY)
    add_executable(xit_runner
        runner/main.c
        runner/probe_reads.c
        runner/probe_stream.c
        runner/scan.c
        runner/stream_ring.c
        runner/posix_time.c
        runner/log_stderr.c)
    target_include_directories(xit_runner PRIVATE runner)
    target_compile_options(xit_runner PRIVATE ${XIT_WARN_FLAGS})
    target_link_libraries(xit_runner PRIVATE xit_core xit_backend_fake)

    if(XIT_HAVE_LIBUSB)
        target_compile_definitions(xit_runner PRIVATE XIT_HAVE_LIBUSB=1)
        target_link_libraries(xit_runner PRIVATE xit_backend_libusb)
    endif()

    # [SATPROBE] The candidate-1 bench tool, a sibling executable over the same
    # core. It is built only when the runner is, and the libusb backend is
    # linked exactly as for the runner. The target name is the delivered
    # binary name; no existing target is touched.
    add_executable(xit_runner-satprobe
        runner/satprobe.c
        runner/posix_time.c)
    target_include_directories(xit_runner-satprobe PRIVATE runner)
    target_compile_options(xit_runner-satprobe PRIVATE ${XIT_WARN_FLAGS})
    target_link_libraries(xit_runner-satprobe PRIVATE xit_core)
    if(XIT_HAVE_LIBUSB)
        target_compile_definitions(xit_runner-satprobe PRIVATE XIT_HAVE_LIBUSB=1)
        target_link_libraries(xit_runner-satprobe PRIVATE xit_backend_libusb)
    endif()
endif()

# --------------------------------------------------------------------------- #
# Step 2 C ABI layer (PLAN-STEP2.md M1). Additive and OFF by default so every
# Step 1 gate sees the same tree and the documented CTest count of 12.
# Needs pthreads; links the fake backend always (offline tests and --backend
# fake) and the libusb backend only when it was built.
# --------------------------------------------------------------------------- #

if(XIT_BUILD_FFI)
    find_package(Threads REQUIRED)

    # D6 at link level: the two-TU split keeps colliding declarations apart,
    # while libxit_core.a and libxit_ffi.a still define four identical global
    # symbols (xit_stream_start, xit_stream_stop, xit_card_read,
    # xit_card_write), so an executable linking both would fail with "multiple
    # definition". The FFI layer compiles private copies of the two core
    # sources defining those names with the four symbols renamed, and compiles
    # ffi/xit_ffi_ctx.c with the same renames so its calls bind to the private
    # copies. Any future core-side caller of the four names above must either
    # live in ffi/xit_ffi_ctx.c or not be linked with xit_ffi.
    set(XIT_FFI_PRIV_RENAMES
        xit_stream_start=xit_core_priv_stream_start
        xit_stream_stop=xit_core_priv_stream_stop
        xit_card_read=xit_core_priv_card_read
        xit_card_write=xit_core_priv_card_write)
    add_library(xit_core_ffi_priv OBJECT core/xit_stream.c core/xit_card.c)
    target_include_directories(xit_core_ffi_priv PRIVATE core/include)
    target_compile_options(xit_core_ffi_priv PRIVATE ${XIT_WARN_FLAGS})
    target_compile_definitions(xit_core_ffi_priv PRIVATE ${XIT_FFI_PRIV_RENAMES})
    target_link_libraries(xit_core_ffi_priv PRIVATE xit_tables)

    add_library(xit_ffi STATIC
        ffi/xit_ffi.c
        ffi/xit_ffi_ctx.c
        ffi/xit_ffi_ring.c)
    target_include_directories(xit_ffi PUBLIC ffi)
    target_compile_options(xit_ffi PRIVATE ${XIT_WARN_FLAGS})
    set_source_files_properties(ffi/xit_ffi_ctx.c PROPERTIES
        COMPILE_DEFINITIONS "${XIT_FFI_PRIV_RENAMES}")
    target_link_libraries(xit_ffi
        PUBLIC xit_core
        PRIVATE xit_core_ffi_priv xit_backend_fake Threads::Threads)

    if(XIT_HAVE_LIBUSB)
        target_compile_definitions(xit_ffi PRIVATE XIT_HAVE_LIBUSB=1)
        target_link_libraries(xit_ffi PRIVATE xit_backend_libusb)
    endif()

    message(STATUS "C ABI layer: xit_ffi enabled (XIT_FFI_VERSION 13)")
endif()
