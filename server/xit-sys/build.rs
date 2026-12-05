//! Build script for `xit-sys`.
//!
//! It drives the repository's existing CMake tree (PLAN-STEP2.md section 3.1)
//! with `XIT_BUILD_FFI=ON` and links the resulting static libraries. No
//! third-party build dependency is used: only `std::process`.
//!
//! Environment knobs (documented in the M2 report, none are ABI):
//!
//! * `XIT_LIBUSB` selects `-DXIT_ENABLE_LIBUSB`; unset means ON for a native
//!   build and OFF for a cross build, because a cross build needs a target
//!   libusb-1.0 and must not silently link the host one.
//! * `XIT_CMAKE_TOOLCHAIN` adds `-DCMAKE_TOOLCHAIN_FILE`, for cross builds.
//! * `CMAKE` overrides the cmake executable name.

use std::env;
use std::ffi::OsString;
use std::path::{Path, PathBuf};
use std::process::Command;

/// Libraries the C build must always produce before the Rust link line is
/// emitted.
const REQUIRED_LIBRARIES: [&str; 4] = [
    "libxit_ffi.a",
    "libxit_core.a",
    "libxit_tables.a",
    "libxit_backend_fake.a",
];

fn main() {
    let manifest_dir = PathBuf::from(required_env("CARGO_MANIFEST_DIR"));
    let repo = manifest_dir
        .parent()
        .and_then(Path::parent)
        .expect("xit-sys must live under server/ in the repository");
    let out_dir = PathBuf::from(required_env("OUT_DIR"));
    let ffi_header = repo.join("src").join("ffi").join("xit_ffi.h");
    let header_text = std::fs::read_to_string(&ffi_header).unwrap_or_else(|e| {
        panic!("failed to read {}: {e}", ffi_header.display());
    });
    let guide_max_events = parse_guide_max_events(&header_text).unwrap_or_else(|e| {
        panic!("invalid {}: {e}", ffi_header.display());
    });
    let consts_path = out_dir.join("ffi_consts.rs");
    std::fs::write(
        &consts_path,
        format!(
            "/// [GUIDE-RING] Single source of truth from `src/ffi/xit_ffi.h`.\npub const GUIDE_MAX_EVENTS: usize = {guide_max_events};\n"
        ),
    )
    .unwrap_or_else(|e| panic!("failed to write {}: {e}", consts_path.display()));
    let cmake_dir = out_dir.join("cmake");
    let cmake = env::var_os("CMAKE").unwrap_or_else(|| OsString::from("cmake"));

    rerun_if_changed(repo);
    println!("cargo:rerun-if-env-changed=CMAKE");
    println!("cargo:rerun-if-env-changed=XIT_LIBUSB");
    println!("cargo:rerun-if-env-changed=XIT_CMAKE_TOOLCHAIN");

    // V-M2-5: resolve the toolchain to an absolute path up front so a
    // relative value cannot silently resolve against the wrong directory,
    // and watch the file itself (not just the variable) for rebuilds.
    let toolchain = resolve_toolchain();
    if let Some(path) = &toolchain {
        println!("cargo:rerun-if-changed={}", path.display());
    }

    configure(repo, &cmake_dir, &cmake, toolchain.as_deref());

    let mut build = Command::new(&cmake);
    build
        .arg("--build")
        .arg(&cmake_dir)
        .arg("--target")
        .arg("xit_ffi");
    run(build, "build");

    let lib_dir = cmake_dir.join("src");
    for library in REQUIRED_LIBRARIES {
        let path = lib_dir.join(library);
        let produced = path.display();
        assert!(path.is_file(), "CMake did not produce {produced}");
    }

    // The libusb backend is optional: the C tree skips it cleanly when the
    // target has no libusb-1.0 development files, and then neither the archive
    // nor the shared dependency may appear on the Rust link line.
    //
    // V-M2-3: the archive check alone is not enough. The build directory is
    // reused across invocations, and CMake does not delete a target's archive
    // when a reconfigure disables the target — so a stale
    // libxit_backend_libusb.a from an earlier XIT_LIBUSB=ON build would be
    // linked (with host usb-1.0) after the knob flipped to OFF. The cache
    // file records what THIS configure decided, so it gates the archive.
    let cache_libusb_on = std::fs::read_to_string(cmake_dir.join("CMakeCache.txt"))
        .map(|cache| {
            cache
                .lines()
                .any(|line| line == "XIT_ENABLE_LIBUSB:BOOL=ON")
        })
        .unwrap_or(false);
    let have_libusb = cache_libusb_on && lib_dir.join("libxit_backend_libusb.a").is_file();

    // Dependents first: a static archive is resolved in one left-to-right pass.
    println!("cargo:rustc-link-search=native={}", lib_dir.display());
    println!("cargo:rustc-link-lib=static=xit_ffi");
    if have_libusb {
        println!("cargo:rustc-link-lib=static=xit_backend_libusb");
    }
    println!("cargo:rustc-link-lib=static=xit_backend_fake");
    println!("cargo:rustc-link-lib=static=xit_core");
    println!("cargo:rustc-link-lib=static=xit_tables");
    if have_libusb {
        println!("cargo:rustc-link-lib=dylib=usb-1.0");
    }
    println!("cargo:rustc-link-lib=dylib=pthread");
}

fn parse_guide_max_events(header: &str) -> Result<usize, String> {
    for line in header.lines() {
        let trimmed = line.trim();
        let Some(rest) = trimmed.strip_prefix("#define") else {
            continue;
        };
        let rest = rest.trim_start();
        let Some(after_name) = rest.strip_prefix("XIT_FFI_GUIDE_MAX_EVENTS") else {
            continue;
        };
        if !after_name.starts_with(char::is_whitespace) {
            continue;
        }
        let token = after_name
            .split_whitespace()
            .next()
            .ok_or_else(|| "XIT_FFI_GUIDE_MAX_EVENTS has no value".to_string())?;
        let digits = token.strip_suffix('u').unwrap_or(token);
        let value: usize = digits
            .parse()
            .map_err(|e| format!("XIT_FFI_GUIDE_MAX_EVENTS value {token:?}: {e}"))?;
        if value == 0 {
            return Err("XIT_FFI_GUIDE_MAX_EVENTS must be > 0".to_string());
        }
        return Ok(value);
    }
    Err("missing #define XIT_FFI_GUIDE_MAX_EVENTS".to_string())
}

/// Emits the C source dependencies. `src/` covers the core, the generated tables
/// and the FFI layer; the last two entries only matter if someone turns table
/// generation back on.
fn rerun_if_changed(repo: &Path) {
    println!("cargo:rerun-if-changed=build.rs");
    let paths = [
        repo.join("CMakeLists.txt"),
        repo.join("src"),
        repo.join("tests/CMakeLists.txt"),
        repo.join("artifacts"),
        repo.join("docs/XIT-SQR100-usb-analysis.md"),
    ];
    for path in paths {
        println!("cargo:rerun-if-changed={}", path.display());
    }
}

/// Configures the same CMake tree Step 1 verified, with Step 2's FFI target on
/// and every test/runner target off so a Rust build builds only what it links.
/// Resolves XIT_CMAKE_TOOLCHAIN to an absolute path, or None when unset.
/// A relative value is canonicalized so it cannot resolve against an
/// unexpected directory; an unresolvable value fails the build loudly.
fn resolve_toolchain() -> Option<PathBuf> {
    let value = env::var_os("XIT_CMAKE_TOOLCHAIN").filter(|value| !value.is_empty())?;
    let path = PathBuf::from(value);
    match std::fs::canonicalize(&path) {
        Ok(absolute) => Some(absolute),
        Err(error) => panic!(
            "XIT_CMAKE_TOOLCHAIN points at an unresolvable path {}: {error}",
            path.display()
        ),
    }
}

fn configure(repo: &Path, cmake_dir: &Path, cmake: &OsString, toolchain: Option<&Path>) {
    let native = env::var("HOST").ok() == env::var("TARGET").ok();
    let default_libusb = if native { "ON" } else { "OFF" };
    // V-M2-4: the knob is a CMake boolean, so only CMake's boolean spellings
    // are accepted; anything else fails the build with a readable message
    // instead of producing confusing CMake behaviour.
    let libusb = match env::var("XIT_LIBUSB") {
        Ok(value) if !value.is_empty() => match value.to_ascii_lowercase().as_str() {
            "on" | "true" | "1" => "ON".to_owned(),
            "off" | "false" | "0" => "OFF".to_owned(),
            _ => panic!("XIT_LIBUSB must be ON, OFF, TRUE, FALSE, 1 or 0 (got {value:?})"),
        },
        _ => default_libusb.to_owned(),
    };

    let mut command = Command::new(cmake);
    command
        .arg("-S")
        .arg(repo)
        .arg("-B")
        .arg(cmake_dir)
        .arg("-DCMAKE_BUILD_TYPE=Release")
        .arg("-DXIT_BUILD_FFI=ON")
        .arg("-DXIT_BUILD_TESTS=OFF")
        .arg("-DXIT_BUILD_RUNNER=OFF")
        .arg("-DXIT_CORE_ONLY=OFF")
        .arg(format!("-DXIT_ENABLE_LIBUSB={libusb}"))
        .arg("-DXIT_GENERATE_TABLES=OFF");

    if let Some(toolchain) = toolchain {
        let value = format!("-DCMAKE_TOOLCHAIN_FILE={}", toolchain.display());
        command.arg(value);
    }

    run(command, "configure");
}

/// Runs one CMake invocation and fails the build with a readable message.
fn run(mut command: Command, what: &str) {
    let result = command.status();
    let status = result.unwrap_or_else(|error| panic!("failed to run cmake for {what}: {error}"));
    assert!(status.success(), "cmake {what} failed with {status}");
}

/// Reads an environment variable Cargo is contractually required to set.
fn required_env(name: &str) -> OsString {
    env::var_os(name).unwrap_or_else(|| panic!("cargo did not set {name}"))
}
