#!/usr/bin/env python3
"""ts_census.py -- MPEG-TS PID and scrambling_control census (H3b evidence).

Usage: ts_census.py <file.ts>

Reads whole 188-byte TS packets and reports, per PID:

  * packet count and share of the censused (sync-valid) packets,
  * the distribution of the two scrambling_control bits (TS header byte 3,
    bits 6-7: 0b00 clear, 0b01 reserved, 0b10/0b11 scrambled),
  * continuity_counter errors.

Also reports total packets, packets with scrambling_control != 0, total
continuity errors, sync-byte errors and any trailing partial packet.

Continuity rule: for a PID, consecutive packets that carry a payload
(adaptation_field_control 0b01 or 0b11) must increment the 4-bit
continuity_counter by one modulo 16.  A packet whose counter is anything else
is counted as one continuity error, and its counter becomes the new baseline.
Adaptation-field-only packets (0b10) do not increment the counter and are not
checked.  PID 0x1FFF (null packets) is exempt from the check because its
continuity_counter carries no stream meaning; the row shows "-" instead.

Output is a stable human-readable table, sorted by packet count descending and
then PID ascending.  Exit codes: 0 report produced, 2 usage or I/O error.
"""

from __future__ import annotations

import argparse
import os
import sys

PACKET = 188
SYNC = 0x47
NULL_PID = 0x1FFF
BLOCK_PACKETS = 4096
BLOCK = PACKET * BLOCK_PACKETS


class PidStats:
    __slots__ = ("packets", "sc", "cc_errors", "last_cc")

    def __init__(self) -> None:
        self.packets = 0
        self.sc = [0, 0, 0, 0]
        self.cc_errors = 0
        self.last_cc = None


def census(path: str) -> int:
    try:
        status = os.stat(path)
    except OSError as exc:
        print(f"ts_census: error: {path}: {exc}", file=sys.stderr)
        return 2
    if not os.path.isfile(path):
        print(f"ts_census: error: {path}: not a regular file", file=sys.stderr)
        return 2

    size = status.st_size
    full = size - (size % PACKET)
    trailing = size % PACKET
    packets = size // PACKET
    stats = {}
    sync_errors = 0
    scrambled = 0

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
                        sync_errors += 1
                        continue
                    pid = ((block[index + 1] & 0x1F) << 8) | block[index + 2]
                    header3 = block[index + 3]
                    sc = (header3 >> 6) & 0x03
                    afc = (header3 >> 4) & 0x03
                    cc = header3 & 0x0F

                    entry = stats.get(pid)
                    if entry is None:
                        entry = PidStats()
                        stats[pid] = entry
                    entry.packets += 1
                    entry.sc[sc] += 1
                    if sc != 0:
                        scrambled += 1

                    if afc in (1, 3) and pid != NULL_PID:
                        if entry.last_cc is None:
                            entry.last_cc = cc
                        else:
                            if cc != ((entry.last_cc + 1) & 0x0F):
                                entry.cc_errors += 1
                            entry.last_cc = cc
                offset += want
    except OSError as exc:
        print(f"ts_census: error: {path}: {exc}", file=sys.stderr)
        return 2

    cc_total = sum(entry.cc_errors for pid, entry in stats.items() if pid != NULL_PID)
    # `packets` is every complete 188-byte block; `census_packets` excludes the
    # blocks whose sync byte was bad and therefore have no trustworthy PID.
    census_packets = packets - sync_errors
    suffix = f" trailing_bytes={trailing}" if trailing else ""
    print(
        f"ts_census file={path} size={size} packets={packets} "
        f"sync_errors={sync_errors} scrambled_packets={scrambled} "
        f"cc_errors={cc_total}{suffix}"
    )

    rows = sorted(stats.items(), key=lambda item: (-item[1].packets, item[0]))
    header = (
        f"{'pid':<8} {'packets':>8} {'share%':>7} "
        f"{'sc0':>6} {'sc1':>6} {'sc2':>6} {'sc3':>6} {'cc_errors':>10}"
    )
    print(header)
    print("-" * len(header))
    for pid, entry in rows:
        share = (100.0 * entry.packets / census_packets) if census_packets else 0.0
        cc_text = "-" if pid == NULL_PID else str(entry.cc_errors)
        print(
            f"{f'0x{pid:04X}':<8} {entry.packets:>8} {share:>7.2f} "
            f"{entry.sc[0]:>6} {entry.sc[1]:>6} {entry.sc[2]:>6} "
            f"{entry.sc[3]:>6} {cc_text:>10}"
        )

    total_sc = [0, 0, 0, 0]
    for entry in stats.values():
        for index in range(4):
            total_sc[index] += entry.sc[index]
    total_share = 100.0 if census_packets else 0.0
    print(
        f"{'total':<8} {census_packets:>8} {total_share:>7.2f} "
        f"{total_sc[0]:>6} {total_sc[1]:>6} {total_sc[2]:>6} "
        f"{total_sc[3]:>6} {cc_total:>10}"
    )

    if NULL_PID in stats:
        print("note: continuity_counter is not evaluated for the null PID 0x1FFF")
    if sync_errors:
        print(
            f"note: {sync_errors} packet(s) did not start with 0x47 and were "
            "excluded from the PID census"
        )
    if trailing:
        print(f"note: {trailing} trailing byte(s) do not form a whole TS packet")
    return 0


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(
        prog="ts_census.py",
        description=(
            "Per-PID packet counts, scrambling_control distribution and "
            "continuity_counter errors in a TS file."
        ),
        epilog=(
            "The two scrambling_control bits are TS header byte 3 bits 6-7; "
            "a rising cc_errors count on video PIDs is H3b scrambling "
            "evidence, not a server property. Exit codes: 0 report produced, "
            "2 usage or I/O error."
        ),
    )
    parser.add_argument("file", metavar="file.ts", help="TS file to census")
    args = parser.parse_args(argv)
    return census(args.file)


if __name__ == "__main__":
    sys.exit(main())
