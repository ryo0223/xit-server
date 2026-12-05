cmake_minimum_required(VERSION 3.16)

# XIT-SQR100 Step 1 - portable C core, fake backend, Linux libusb backend, runner.
#
# Build order and gates: REVIEW-ARCH.md section 5. Decisions: docs/IMPLEMENTATION-NOTES.md.
# A normal build needs no pcap and no tshark: the replay tables are generated from
# the committed artifacts in artifacts/ (tools/gen_tables.py, standard library only),
# or taken from src/core/generated/ when the operator has committed them.

project(xit_sqr100 VERSION 0.1.0 LANGUAGES C)

option(XIT_CORE_ONLY
       "Skip the runner and the libusb backend; build the core, the fake backend and the tests"
       OFF)
option(XIT_BUILD_TESTS "Build the offline test suite" ON)
option(XIT_BUILD_RUNNER "Build the xit_runner command line tool" ON)
option(XIT_ENABLE_LIBUSB
       "Build the Linux libusb backend when libusb-1.0 development files are present"
       ON)
option(XIT_BUILD_FFI
       "Build the C ABI layer (xit_ffi) used by the Step 2 Rust server"
       OFF)
option(XIT_BUILD_TOOLS
       "Build standalone tools when present"
       ON)
set(XIT_GENERATE_TABLES "AUTO" CACHE STRING
    "Generate the replay tables at build time: AUTO (use committed tables if present), ON, OFF")
set_property(CACHE XIT_GENERATE_TABLES PROPERTY STRINGS AUTO ON OFF)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set(XIT_WARN_FLAGS -Wall -Wextra -Werror -pedantic)
else()
    set(XIT_WARN_FLAGS "")
endif()

add_subdirectory(src)

if(XIT_BUILD_TOOLS)
    add_subdirectory(tools)
endif()

if(XIT_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

message(STATUS "XIT-SQR100 Step 1 configuration")
message(STATUS "  XIT_CORE_ONLY       = ${XIT_CORE_ONLY}")
message(STATUS "  XIT_BUILD_TESTS     = ${XIT_BUILD_TESTS}")
message(STATUS "  XIT_BUILD_RUNNER    = ${XIT_BUILD_RUNNER}")
message(STATUS "  XIT_ENABLE_LIBUSB   = ${XIT_ENABLE_LIBUSB}")
message(STATUS "  XIT_BUILD_FFI       = ${XIT_BUILD_FFI}")
message(STATUS "  XIT_GENERATE_TABLES = ${XIT_GENERATE_TABLES}")
