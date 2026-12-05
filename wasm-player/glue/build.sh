#!/bin/bash
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
export PATH="$HOME/.cargo/bin:$PATH"
cd "$HERE"
nice -n 10 cargo build --target wasm32-unknown-unknown --release -j4
wasm-bindgen --target web --out-dir "$HERE/pkg" "$HERE/target/wasm32-unknown-unknown/release/wasm3_glue.wasm"
ls -lh "$HERE/pkg/"
