#!/usr/bin/env python3
"""check_ts.py -- MPEG-TS 188-byte alignment and sync-byte verifier.

Usage: check_ts.py <file.ts>

Checks the two structural invariants of a server-produced TS capture:

  * file size is a whole multiple of 188 bytes, and
  * byte 0x47 (the TS sync byte) sits at every 188-byte boundary.

The device quirk that some raw stick buffers begin with 0x17 is deliberately
*not* accepted here: this tool reads server output or files, which must be
clean 0x47-aligned TS.  A 0x17 at offset 0 is a failure, not a tolerated
variant.

Prints one verdict line:

    file=<path> size=<n> packets=<n> sync=0x47 OK
    file=<path> size=<n> packets=<n> sync=0x47 FAIL first_bad_offset=<n> ...
    file=<path> size=<n> packets=<n> sync=0x47 FAIL reason=empty ...

Exit codes: 0 fully aligned, 1 alignment failure, 2 usage or I/O error.
"""

from __future__ import annotations

import argparse
import os
import sys

PACKET = 188
SYNC = 0x47
BLOCK_PACKETS = 4096
BLOCK = PACKET * BLOCK_PACKETS


def check(path: str) -> int:
    try:
        status = os.stat(path)
    except OSError as exc:
        print(f"check_ts: error: {path}: {exc}", file=sys.stderr)
        return 2
    if not os.path.isfile(path):
        print(f"check_ts: error: {path}: not a regular file", file=sys.stderr)
        return 2

    size = status.st_size
    packets = size // PACKET

    if size == 0:
        print(
            f"file={path} size=0 packets=0 sync=0x47 FAIL "
            "reason=empty size_mod_188=0"
        )
        return 1

    full = size - (size % PACKET)
    first_bad = None
    reason = None

    try:
        with open(path, "rb") as fh:
            offset = 0
            while offset < full:
                want = min(BLOCK, full - offset)
                block = fh.read(want)
                if len(block) != want:
                    raise OSError(
                        f"short read at offset {offset}: wanted {want}, "
                        f"got {len(block)}"
                    )
                for index in range(0, want, PACKET):
                    if block[index] != SYNC:
                        first_bad = offset + index
                        reason = "sync"
                        break
                if first_bad is not None:
                    break
                offset += want
    except OSError as exc:
        print(f"check_ts: error: {path}: {exc}", file=sys.stderr)
        return 2

    # A truncated tail is itself a misalignment: the first incomplete packet
    # starts at `full`, unless an earlier sync-byte failure was already found.
    if first_bad is None and size % PACKET:
        first_bad = full
        reason = "trailing_partial_packet"

    if first_bad is None:
        print(f"file={path} size={size} packets={packets} sync=0x47 OK")
        return 0

    print(
        f"file={path} size={size} packets={packets} sync=0x47 FAIL "
        f"first_bad_offset={first_bad} size_mod_188={size % PACKET} "
        f"reason={reason}"
    )
    return 1


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(
        prog="check_ts.py",
        description=(
            "Verify that a file is whole 188-byte packets with 0x47 at every "
            "packet boundary."
        ),
        epilog=(
            "Exit codes: 0 fully aligned, 1 alignment failure, 2 usage or "
            "I/O error. The 0x17 raw-stick quirk is not accepted: this tool "
            "checks clean server output/files."
        ),
    )
    parser.add_argument("file", metavar="file.ts", help="TS file to check")
    args = parser.parse_args(argv)
    return check(args.file)


if __name__ == "__main__":
    sys.exit(main())
