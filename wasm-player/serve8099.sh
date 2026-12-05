#!/bin/sh
# Start the WASM2 :8099 player server in the foreground.
#
#   cd /workspace/wasm-proto && ./serve8099.sh
#
# Defaults: 0.0.0.0:8099, upstream watch server 127.0.0.1:8077.
# Extra arguments are passed to serve8099.py (--bind, --upstream, --root).
set -eu
cd "$(dirname "$0")"
exec python3 serve8099.py "$@"
