# CMake toolchain file for cross-building the XIT C core (driven by
# xit-sys/build.rs via XIT_CMAKE_TOOLCHAIN) for a 64-bit ARM target —
# Raspberry Pi OS aarch64 (PLAN-STEP2.md Q2, decided 2026-11-05).
#
# Host prerequisites (Debian/Ubuntu): gcc-aarch64-linux-gnu and
# libusb-1.0-0-dev:arm64 (multiarch). See server/README.md, "Cross".

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(CMAKE_C_COMPILER aarch64-linux-gnu-gcc)

# Both roots: the compiler sysroot, and /usr so that find_library /
# find_path reach the Debian multiarch directories
# (/usr/lib/aarch64-linux-gnu, /usr/include/libusb-1.0) where the
# libusb-1.0-0-dev:arm64 package installs. Without the /usr root the
# C build silently skips its libusb backend and gate S19 fails the
# artifact for linking no libusb.
set(CMAKE_FIND_ROOT_PATH /usr/aarch64-linux-gnu /usr)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
