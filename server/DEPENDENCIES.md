# Dependency policy — `server/`

Status: **frozen for Step 2**. Review date: **2026-11-04**.
Authority: `PLAN-STEP2.md` §3.4 (the std-only decision), §4.9 (what the FFI
layer must not do) and `docs/IMPLEMENTATION-NOTES-STEP2.md` §3–§4 (decisions
D1–D15). Superseding text: `PLAN-STEP2.md` §17 and `BRIEF-STEP2-M2.md`
amendments A2.1–A2.3.

## Decision: zero third-party Rust crates

The workspace contains exactly two local path crates, `xit-sys` and
`xit-server`. As of Step 2 there are:

- **zero crates from crates.io**, direct or transitive;
- **zero build-dependencies** — `xit-sys/build.rs` uses `std::process` only and
  drives the repository's existing CMake tree (`PLAN-STEP2.md` §3.1);
- **zero git dependencies** and zero patched/replaced sources.

`Cargo.lock` is committed and both crates are built with `--locked`, so a build
needs no network and a reviewer can see the whole dependency graph in that one
file. The only native inputs are the ones Step 1 already requires: CMake, a C11
compiler, pthreads, the committed replay tables, and optionally the system
`libusb-1.0` (`XIT_LIBUSB=ON`, the native default). They are build/link inputs
of the C tree, not new Rust dependencies.

Reason, in order (`PLAN-STEP2.md` §3.4, restated in the notes §4): the frozen
ABI is blocking by contract, so a synchronous server matches it directly and an
async runtime would need a second, weaker copy of the C layer's backpressure and
cancellation semantics; zero dependencies remove cross-compile and supply-chain
work; and the HTTP surface is deliberately a small fixed subset with JSON output
only. RAM and binary-size headroom on the 512 MB Pi 3A+ matter more than
framework convenience.

## Reversal points (pre-registered, not permissions)

The std-only decision is reversed only by a reviewed amendment, never by a
silent dependency. The two points written down in advance are:

1. **WebSocket.** If the M7 HTTP-vs-WebSocket measurement in `PLAN-STEP2.md`
   §5.8 fires its pre-registered rule, that needs one `tungstenite`-class crate.
   The dependency policy is amended in a reviewed commit with its own gate run;
   otherwise chunked HTTP stays.
2. **Structural HTTP failure.** If the hand-written HTTP/1.1 layer fails S8/S9
   in a way a reviewer judges structural rather than a bug, the fallback is a
   small sync framework of the `tiny_http` class. The HTTP module sits behind
   one interface, so the swap is contained.

## Amendment rule

Adding, removing or changing a dependency requires all of the following in one
reviewed change:

1. a plan amendment (or an owner-approved brief amendment) naming the crate,
   its version and why the std-only route is insufficient;
2. a licence check of the crate and its transitive set, compatible with this
   project's distribution;
3. a re-run of the dependency gate **S7** (`cargo tree --locked -e normal` must
   still show no non-`xit-` crates) plus the affected S-gates;
4. an updated `Cargo.lock` committed in the same change;
5. an updated review date and a note in this file.

Any non-zero S7 result, or a dependency that appears without these steps, is a
plan violation and blocks the merge — the same standing rule as a C or ABI
change without a proposal.

## Related invariants

- `unsafe` lives only in `xit-sys` (gate S6). `xit-server/src` contains none.
- Rust exports no C symbols and installs no callbacks: no `#[no_mangle]` and no
  `extern "C" fn` definitions anywhere in `server/` (gate S14 line 4).
- The bindings add no policy above the ABI: no fail-closed, single-consumer or
  fan-out behaviour (amendment A2.3). Fan-out belongs to the Rust server
  (`PLAN-STEP2.md` §17.1), not to this crate.
