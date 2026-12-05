#!/bin/sh
# Start the WASM3 :8100 MT player server in the foreground with COOP/COEP/CORP
# headers enabled (required for SharedArrayBuffer / pthreads).
#
#   ./serve8100.sh [--upstream 127.0.0.1:8077]
#
# Defaults: 0.0.0.0:8100, upstream watch server 127.0.0.1:8077, default page /index-mt.html.
set -eu
cd "$(dirname "$0")"
if [ -n "${WASM3_LIBRARY_UPSTREAM:-}" ]; then
  set -- --library-upstream "$WASM3_LIBRARY_UPSTREAM" "$@"
fi
exec python3 serve8099.py \
  --bind "${WASM3_BIND:-0.0.0.0:8100}" \
  --upstream "${WASM3_UPSTREAM:-127.0.0.1:8077}" \
  --coop-coep \
  --default-page /index-mt.html \
  "$@"
