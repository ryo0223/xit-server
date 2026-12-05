#!/usr/bin/env python3
"""gen_tables.py - generate the C replay tables from the committed artifacts.

Inputs (never a pcap, never tshark, standard library only):

  artifacts/xit-fw-blocks.txt         186 cmd 0x29 payloads (certified 186/186)
  artifacts/xit-init-replay.txt       preferred: 408 lines from extract_fw.py
  artifacts/xit-init-trace.txt        fallback: collapsed trace, fw burst spliced
  docs/XIT-SQR100-usb-analysis.md     8.2 terrestrial script, 9.2 satellite script
                                      and its fixed postamble (BRIEF-CCP10)
  artifacts/xit-bs-tune-trace.txt     cross-check of the 9.2 satellite script
  artifacts/ccp3-pretune-terrestrial.txt  184 pre-tune events (BRIEF-CCP3)
  artifacts/ccp3-pretune-satellite.txt    157 pre-tune events (BRIEF-CCP3)
  artifacts/ccp4-startup-app.txt      167 session-open events (BRIEF-CCP4)
  artifacts/ccp6-startup-fulldelay.txt  the same 167 events with TRUE, uncapped
                                      delays (BRIEF-CCP6-E1 amendment: verified
                                      verified extraction from the app pcap; the
                                      delays are never re-derived here)

Outputs into --out (default: src/core/generated):

  xit_generated.h       counts and extern declarations
  xit_fw_replay.c       186 xit_fw_block
  xit_init_replay.c     408 xit_init_step (captured sequence bytes and delays)
  xit_terr_tables.c     terrestrial preamble / tune / postamble
  xit_sat_tables.c      17-step satellite script + its 9-step postamble
  xit_pretune_tables.c  per-band pre-tune demod block (184 / 157 steps)
  xit_startup_tables.c  167-event session-open sequence (BRIEF-CCP4), plus the
                        full-delay variant of the same steps (BRIEF-CCP6 E1)

Every emitted file starts with a provenance comment naming the source artifact or
document section and this generator. Structural facts are asserted; a disagreement
fails the generation instead of emitting a table that contradicts the artifacts.

The generator is deterministic: same inputs, same bytes, no timestamps.
"""

import argparse
import hashlib
import os
import re
import sys

GEN_NAME = "tools/gen_tables.py"
GEN_VERSION = "1.0.0"

FW_BLOCK_COUNT = 186
INIT_STEP_COUNT = 408
TERR_PRE_STEPS = 22
TERR_TUNE_STEPS = 1
# BRIEF-CCP11: the terrestrial postamble is now capture-complete: the two
# one-byte 0xf424 XDATA toggles bracket its own 0xA9 write, so it is 12 steps
# (9 register writes + 2 XDATA + 1 discarded read) instead of 10. `_parse_steps`
# already accepts the `xdata` form (BRIEF-CCP9), so only the count moves.
TERR_POST_STEPS = 12
SAT_STEPS = 17
# BRIEF-CCP10: the fixed satellite postamble is the second fence of analysis
# 9.2, the tail both BS captures carry after the script's last step
# (0x03cc = 08 00). As of BRIEF-CCP11 it is exactly the tail of the terrestrial
# postamble, which now carries the same two XDATA toggles; it was asserted in
# the document's prose but never emitted, so the replay stopped one table early.
SAT_POST_STEPS = 9
# Per-op step counts (op 0 = write, 1 = read, 2 = xdata), asserted so a
# truncated or reordered fence fails the generation.
SAT_POST_OPS = {0: (6, "write"), 1: (1, "read"), 2: (2, "xdata")}

# BRIEF-CCP3: the pre-tune demod block. These two artifact files are the byte
# source of truth for every emitted step; nothing here is derived from a pcap.
PRETUNE_TERR_EVENTS = 184
PRETUNE_SAT_EVENTS = 157
# Per-kind event counts, asserted so a truncated or reordered artifact fails.
PRETUNE_TERR_KINDS = {"regw": 126, "regr": 18, "xdata": 40}
PRETUNE_SAT_KINDS = {"regw": 99, "regr": 18, "xdata": 40}
# xit_config.h: XIT_ARGS_MAX = 64 - 4 - 2; a 0x2b payload follows [n][addr16],
# so the largest payload a single command frame can carry is 55 bytes.
PRETUNE_MAX_PAYLOAD = 64 - 4 - 2 - 3

# BRIEF-CCP4: the session-open (startup phase) event list. One line is one
# replayed command, in artifact order; the artifact is the byte source of truth.
STARTUP_STEP_COUNT = 167
# The artifact caps every delay at 250 ms (`delay-before ms, capped 250`).
STARTUP_DELAY_MAX = 250
# Per-command event counts, asserted so a truncated or reordered artifact fails.
STARTUP_KINDS = {0x00: 66, 0x01: 39, 0x04: 48, 0x33: 7, 0x34: 3, 0x35: 2,
                 0x37: 2}
# The two 18-byte card-data deliveries to 0x4900 (CCP4-ANALYSIS 2.4 and 2.9):
# 0x01 WRITE_MEM, [n=0x12][space=0x02][addr32=0x00004900][b0 10 ...].
STARTUP_CARD_BLOCK_STEPS = (104, 163)
STARTUP_CARD_BLOCK_PREFIX = bytes.fromhex("120200004900b010")
STARTUP_CARD_BLOCK_LEN = 6 + 18
# xit_config.h: XIT_ARGS_MAX = 64 - 4 - 2.
STARTUP_MAX_ARGS = 64 - 4 - 2

# BRIEF-CCP6 E1: the full-delay (true-pacing) variant of the same 167 steps.
# Its byte source is artifacts/ccp6-startup-fulldelay.txt, verified
# true-delay extraction of the app capture (BRIEF-CCP6-E1 amendment). The delay
# is NOT recomputed here from the pcap or from the document; instead the artifact
# is cross-checked step for step against the capped one, so a truncated, reordered
# or corrupted copy fails generation rather than emitting a wrong table.
STARTUP_FULLDELAY_SOURCE = "ccp6-startup-fulldelay.txt"
# struct xit_startup_step.delay_ms is uint16_t: 65535 ms bounds one step, and the
# replay path adds no cap of its own, so a value below this bound reaches the
# transport unchanged.
STARTUP_FULLDELAY_DELAY_MAX = 65535
# The three steps the CCP-4 artifact capped at 250 ms, with their true values.
STARTUP_FULLDELAY_UNCAPPED = {1: 5009, 157: 551, 160: 631}
# The D1 -> D2 delivery window (steps 105..163) and its true total: the quantity
# the pacing experiment is about (BRIEF-CCP6-PHASE2 E1; the capped table sums
# 1,099 ms over the same window).
STARTUP_FULLDELAY_WINDOW = (105, 163)
STARTUP_FULLDELAY_WINDOW_MS = 1781
# The whole-profile true total, so a truncated or permuted artifact fails.
STARTUP_FULLDELAY_TOTAL_MS = 6898

# Certified by VERIFY-1-ADDENDUM.md: SHA-256 of the 7,754 payload bytes
# concatenated in upload order. This is a verification digest, not a load image.
EXPECTED_FW_SHA256 = (
    "d59448da987f9036026ba879a53d5c2184c461e45918a007bf4452d2f3e5735a"
)

# Frame layout constants, mirroring src/core/include/xit/xit_protocol.h.
XIT_TERR_TUNE_LEN = 18
XIT_TERR_TUNE_FREQ_OFF = 9
XIT_SAT_TUNE_LEN = 8
XIT_SAT_TUNE_FREQ_OFF = 2

# BRIEF-CCP9: the only addresses a tune script may write with the `write` form.
# A `write` line outside this set is a generator error, so the regression cannot
# recur: an XDATA write is a 0x01 WRITE_MEM (the `xdata` form), and emitting it
# as a 0x2b register write is what the CCP-8 hardware run refused with status
# 0x15 at preamble step 17. The two 0xf424 toggles were exactly that mistake.
TUNE_REGISTER_ADDRS = (0x03C0, 0x03C8, 0x03CC)
# A tune-script `xdata` line carries exactly one data byte (BRIEF-CCP9).
TUNE_XDATA_LEN = 1

CMD_BY_NAME = {
    "READ_MEM": 0x00,
    "WRITE_MEM": 0x01,
    "READ_SP1": 0x04,
    "CTRL22": 0x22,
    "CTRL23": 0x23,
    "BLOCK_WR": 0x29,
    "REG_READ": 0x2a,
    "REG_WRITE": 0x2b,
    "CARD_READ": 0x33,
    "CARD_WRITE": 0x34,
    "CTRL35": 0x35,
    "CTRL37": 0x37,
}

TRACE_RE = re.compile(
    r"^\s*([0-9]+(?:\.[0-9]+)?)\s+([0-9a-fA-F]{2})\s+([A-Z_0-9]+)\s*(.*)$")
REPLAY_RE = re.compile(
    r"^\s*([0-9]+(?:\.[0-9]+)?)\s+([0-9a-fA-F]{2})\s+([0-9a-fA-F]{2})\s+(\S*)\s*$")
WRITE_RE = re.compile(r"^write\s+0x([0-9a-fA-F]+)\s*=\s*(.+)$")
XDATA_RE = re.compile(r"^xdata\s+0x([0-9a-fA-F]+)\s*=\s*(.+)$")
READ_RE = re.compile(r"^read\s+0x([0-9a-fA-F]+)\s*$")
SAT_TRACE_RE = re.compile(
    r"^\s*[0-9]+(?:\.[0-9]+)?\s+WRITE\s+0x([0-9a-fA-F]+)\s*=\s*(.+)$")
BURST_RE = re.compile(r"fw block burst.*?from\s+t\s*=\s*([0-9.]+)")
PRETUNE_XDATA_RE = re.compile(
    r"^XDATA W ([0-9a-fA-F]{1,4}) ([0-9a-fA-F]{2})$")
PRETUNE_REGW_RE = re.compile(r"^REGW ([0-9a-fA-F]{4})<-([0-9a-fA-F]+)$")
PRETUNE_REGR_RE = re.compile(
    r"^REGR ([0-9a-fA-F]{4}) n=([0-9]+) -> ([0-9a-fA-F]+)$")


class GenError(Exception):
    pass


def fail(message):
    raise GenError(message)


# --------------------------------------------------------------------------- #
# inputs
# --------------------------------------------------------------------------- #

def read_fw_blocks(path):
    """Returns [(addr, flag, payload)] from `addr flag payload` records."""
    blocks = []
    with open(path, "r", encoding="ascii") as fh:
        for lineno, line in enumerate(fh, 1):
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.split()
            if len(parts) != 3:
                fail("%s:%d: expected `addr flag payload`" % (path, lineno))
            try:
                addr = int(parts[0], 16)
                flag = int(parts[1], 16)
                payload = bytes.fromhex(parts[2])
            except ValueError as exc:
                fail("%s:%d: %s" % (path, lineno, exc))
            if not 0 <= addr <= 0xFFFF:
                fail("%s:%d: address out of range" % (path, lineno))
            if not 0 <= flag <= 0xFF:
                fail("%s:%d: flag out of range" % (path, lineno))
            if not payload:
                fail("%s:%d: empty payload" % (path, lineno))
            blocks.append((addr, flag, payload))

    if len(blocks) != FW_BLOCK_COUNT:
        fail("%s: %d blocks, expected %d"
             % (path, len(blocks), FW_BLOCK_COUNT))
    total = sum(len(p) for _a, _f, p in blocks)
    if total != 7754:
        fail("%s: payload total %d, expected 7754" % (path, total))
    if blocks[0][0] != 0x4100 or blocks[0][1] != 0x03:
        fail("%s: first block is 0x%04x/0x%02x, expected 0x4100/0x03"
             % (path, blocks[0][0], blocks[0][1]))
    if blocks[21][0] != 0x44E1 or blocks[21][1] != 0x02:
        fail("%s: block 21 is 0x%04x/0x%02x, expected 0x44e1/0x02 "
             "(flag 0x02 is capture fact, see VERIFY-1-ADDENDUM)"
             % (path, blocks[21][0], blocks[21][1]))
    if blocks[184][0] != 0x65FC or len(blocks[184][2]) != 22:
        fail("%s: block 184 must be 0x65fc with 22 payload bytes" % path)
    if blocks[185][0] != 0x4100 or blocks[185][2] != bytes.fromhex("03024600"):
        fail("%s: block 185 must be the 4-byte 0x4100 patch 03 02 46 00" % path)

    # The certified digest of the payload-order concatenation. Checking it here
    # means the build verifies the 7,754-byte image without needing the pcap.
    digest = hashlib.sha256(b"".join(p for _a, _f, p in blocks)).hexdigest()
    if digest != EXPECTED_FW_SHA256:
        fail("%s: payload-order SHA-256 is %s, expected %s"
             % (path, digest, EXPECTED_FW_SHA256))
    return blocks


def _fw_step_args(flag, addr, payload):
    return bytes([0x03, 0x00, 0x00, flag, (addr >> 8) & 0xFF, addr & 0xFF]) + payload


def read_init_replay(path):
    """Parses `time seq cmd args` written by tools/extract_fw.py."""
    steps = []
    with open(path, "r", encoding="ascii") as fh:
        for lineno, line in enumerate(fh, 1):
            line = line.rstrip("\n")
            if not line.strip() or line.lstrip().startswith("#"):
                continue
            match = REPLAY_RE.match(line)
            if not match:
                fail("%s:%d: expected `time seq cmd args`" % (path, lineno))
            ts = float(match.group(1))
            seq = int(match.group(2), 16)
            cmd = int(match.group(3), 16)
            raw = match.group(4)
            args = b"" if raw in ("-", "") else bytes.fromhex(raw)
            steps.append((ts, seq, cmd, args))
    return steps, "pcap extract (%s)" % os.path.basename(path)


def read_init_trace(path, fw_blocks):
    """Reconstructs the 408-step stream from the collapsed trace + the fw artifact.

    The trace lists every non-firmware command with its time, sequence byte and
    argument bytes, and collapses the 186 firmware frames into one marker line at
    the moment the burst starts. The burst frames themselves are rebuilt from the
    firmware artifact in upload order. The burst timestamps are linearly
    interpolated between the burst marker and the next traced command; that is an
    estimate, and it only affects the per-step delay hint, never a byte.
    """
    steps = []
    burst_at = None
    burst_time = None
    trailing = []

    with open(path, "r", encoding="ascii") as fh:
        for lineno, raw_line in enumerate(fh, 1):
            line = raw_line.rstrip("\n")
            if not line.strip() or line.lstrip().startswith("#"):
                continue
            burst = BURST_RE.search(line)
            if burst:
                if burst_at is not None:
                    fail("%s:%d: second firmware burst marker" % (path, lineno))
                burst_at = len(steps)
                burst_time = float(burst.group(1))
                continue
            head = line.split("->", 1)[0]
            match = TRACE_RE.match(head)
            if not match:
                fail("%s:%d: unparsable trace line" % (path, lineno))
            ts = float(match.group(1))
            seq = int(match.group(2), 16)
            name = match.group(3)
            raw = match.group(4).strip()
            if name not in CMD_BY_NAME:
                fail("%s:%d: unknown command name %s" % (path, lineno, name))
            args = b"" if raw == "" else bytes.fromhex(raw)
            steps.append((ts, seq, CMD_BY_NAME[name], args))
            if burst_at is not None:
                trailing.append(len(steps) - 1)

    if burst_at is None:
        fail("%s: no firmware burst marker; cannot reconstruct the stream" % path)
    if len(steps) != INIT_STEP_COUNT - FW_BLOCK_COUNT:
        fail("%s: %d traced commands, expected %d (= 408 - 186)"
             % (path, len(steps), INIT_STEP_COUNT - FW_BLOCK_COUNT))

    next_time = None
    for index in trailing:
        if steps[index][0] > burst_time:
            next_time = steps[index][0]
            break
    if next_time is None:
        next_time = burst_time + 0.001 * FW_BLOCK_COUNT

    span = next_time - burst_time
    burst = []
    for i, (addr, flag, payload) in enumerate(fw_blocks):
        ts = burst_time + span * i / float(FW_BLOCK_COUNT)
        seq = (0x4A + i) & 0xFF
        burst.append((ts, seq, 0x29, _fw_step_args(flag, addr, payload)))

    merged = steps[:burst_at] + burst + steps[burst_at:]
    return merged, "artifacts/xit-init-trace.txt + artifacts/xit-fw-blocks.txt"


def compute_delays(steps):
    """delay_ms[i] = gap to the previous step, clamped to 0..60000."""
    delays = []
    previous = None
    for ts, _seq, _cmd, _args in steps:
        if previous is None:
            delay = int(round(ts * 1000.0))
        else:
            delay = int(round((ts - previous) * 1000.0))
        if delay < 0:
            delay = 0
        if delay > 60000:
            delay = 60000
        delays.append(delay)
        previous = ts
    return delays


def validate_init(steps):
    if len(steps) != INIT_STEP_COUNT:
        fail("init table has %d steps, expected %d"
             % (len(steps), INIT_STEP_COUNT))
    for index, (_ts, seq, _cmd, _args) in enumerate(steps):
        want = (steps[0][1] + index) & 0xFF
        if seq != want:
            fail("init step %d has sequence 0x%02x, expected 0x%02x "
                 "(sequence must be contiguous)" % (index, seq, want))
    blocks = sum(1 for _t, _s, cmd, _a in steps if cmd == 0x29)
    if blocks != FW_BLOCK_COUNT:
        fail("init table has %d block writes, expected %d"
             % (blocks, FW_BLOCK_COUNT))


# --------------------------------------------------------------------------- #
# BRIEF-CCP3 pre-tune block
# --------------------------------------------------------------------------- #

def read_pretune(path):
    """Parses one `artifacts/ccp3-pretune-<band>.txt` event list.

    One line is one replayed command:

      `XDATA W <addr> <byte>`       a 0x01 one-byte XDATA write
      `REGW <addr16><-<payload>`    a 0x2b register write
      `REGR <addr16> n=1 -> <value>` a 0x2a read; <value> is capture evidence

    The captured read value is dropped here on purpose: the implementation
    performs the read and discards the value, as the captured application does.
    """
    steps = []
    with open(path, "r", encoding="ascii") as fh:
        for lineno, raw in enumerate(fh, 1):
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            match = PRETUNE_XDATA_RE.match(line)
            if match:
                steps.append({
                    "kind": "xdata",
                    "addr": int(match.group(1), 16),
                    "len": 1,
                    "data": bytes.fromhex(match.group(2)),
                })
                continue
            match = PRETUNE_REGW_RE.match(line)
            if match:
                data = bytes.fromhex(match.group(2))
                if not data:
                    fail("%s:%d: empty register payload" % (path, lineno))
                steps.append({
                    "kind": "regw",
                    "addr": int(match.group(1), 16),
                    "len": len(data),
                    "data": data,
                })
                continue
            match = PRETUNE_REGR_RE.match(line)
            if match:
                count = int(match.group(2), 10)
                if count != 1:
                    fail("%s:%d: REGR count %d, expected 1"
                         % (path, lineno, count))
                steps.append({
                    "kind": "regr",
                    "addr": int(match.group(1), 16),
                    "len": count,
                    "data": None,
                })
                continue
            fail("%s:%d: unparsable pre-tune event %r" % (path, lineno, line))
    return steps


def _pretune_matches(step, kind, addr, payload):
    return (step["kind"] == kind and step["addr"] == addr
            and step["data"] == bytes.fromhex(payload))


def validate_pretune(steps, band, expected_events, expected_kinds,
                     c4_final, d1, d9, reg33, last_80xx):
    """Asserts the structural facts and band constants of one pre-tune block.

    Everything asserted here is a fact of the two artifacts (CCP3-ANALYSIS
    findings 2-5 and 8). A disagreement fails the generation instead of
    emitting a table that contradicts the byte source of truth.
    """
    if len(steps) != expected_events:
        fail("%s pre-tune block: %d events, expected %d"
             % (band, len(steps), expected_events))

    kinds = {"regw": 0, "regr": 0, "xdata": 0}
    for index, step in enumerate(steps):
        kinds[step["kind"]] += 1
        if not 0 <= step["addr"] <= 0xFFFF:
            fail("%s pre-tune step %d: address 0x%x does not fit the step table"
                 % (band, index, step["addr"]))
        if step["kind"] == "regr":
            if step["len"] != 1 or step["data"] is not None:
                fail("%s pre-tune step %d: a read is one byte and its captured "
                     "value is not table data" % (band, index))
            continue
        if step["len"] != len(step["data"]) or step["len"] == 0:
            fail("%s pre-tune step %d: malformed payload" % (band, index))
        if step["len"] > PRETUNE_MAX_PAYLOAD:
            fail("%s pre-tune step %d: %d-byte payload exceeds the 0x2b budget"
                 % (band, index, step["len"]))
    for kind, want in expected_kinds.items():
        if kinds[kind] != want:
            fail("%s pre-tune block: %d %s events, expected %d"
                 % (band, kinds[kind], kind, want))

    anchors = [
        (0, "xdata", 0xD8B7, "00"),  # the demod wake-up, both bands
        (1, "xdata", 0xD8BB, "01"),
        (2, "xdata", 0xD8B7, "01"),
        (3, "xdata", 0xDA5A, "1F"),
        (len(steps) - 2, "regw", 0x03C8, last_80xx),
        (len(steps) - 1, "regw", 0x03C8, "0000"),
    ]
    for index, kind, addr, payload in anchors:
        if not _pretune_matches(steps[index], kind, addr, payload):
            fail("%s pre-tune step %d: expected %s 0x%04x <- %s"
                 % (band, index, kind, addr, payload))

    # Finding 5: the band differences are a small set of constants. The final
    # 0x03c8 c4 write, d1, d9 (= d1 << 3) and register 33 are each pinned only
    # by their LAST two-byte write with that first byte; earlier two-byte
    # writes with the same prefix (e.g. the c4 progression a9 -> a1 -> a2)
    # are part of the sequence and are pinned by the byte-equality check
    # against the artifacts, not by this assertion.
    two_byte = {}
    for step in steps:
        if step["kind"] == "regw" and step["len"] == 2:
            two_byte.setdefault(step["data"][0], []).append(step["data"][1])
    for prefix, want in ((0xC4, c4_final), (0xD1, d1), (0xD9, d9),
                         (0x33, reg33)):
        if two_byte.get(prefix, [])[-1:] != [want]:
            fail("%s pre-tune block: the last two-byte write of 0x%02x is not "
                 "%02x%02x" % (band, prefix, prefix, want))
    if (d1 << 3) & 0xFF != d9:
        fail("%s pre-tune block: d9 (%02x) is not d1 (%02x) << 3"
             % (band, d9, d1))


# --------------------------------------------------------------------------- #
# BRIEF-CCP4 session-open (startup phase)
# --------------------------------------------------------------------------- #

def read_startup(path, delay_max=STARTUP_DELAY_MAX):
    """Parses one `artifacts/ccp4-startup-app.txt`-format event list.

    One line is one replayed host->device command, in artifact order:

      `<cmd hex> <args hex> <delay-before ms>`

    `args hex` is every frame byte after the four-byte header and before the
    checksum, i.e. exactly the `args` of `struct xit_startup_step`. There is no
    sequence byte: the replay reframes each command with the device's running
    sequence. Response payloads are not in the artifact and are not table data.

    `delay_max` is the per-file ceiling: 250 for the CCP-4 artifact, which was
    generated capped, and 65535 for the CCP-6 E1 full-delay artifact, which
    carries the capture's true gaps.
    """
    steps = []
    with open(path, "r", encoding="ascii") as fh:
        for lineno, raw in enumerate(fh, 1):
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.split()
            if len(parts) != 3:
                fail("%s:%d: expected `cmd args delay`" % (path, lineno))
            cmd_hex, args_hex, delay_hex = parts
            if len(cmd_hex) != 2:
                fail("%s:%d: command %r is not one hex byte" % (path, lineno,
                                                                cmd_hex))
            if not args_hex or (len(args_hex) % 2) != 0:
                fail("%s:%d: args %r are not non-empty even-length hex"
                     % (path, lineno, args_hex))
            try:
                cmd = int(cmd_hex, 16)
                args = bytes.fromhex(args_hex)
                delay = int(delay_hex, 10)
            except ValueError as exc:
                fail("%s:%d: %s" % (path, lineno, exc))
            if not 0 <= delay <= delay_max:
                fail("%s:%d: delay %d outside 0..%d"
                     % (path, lineno, delay, delay_max))
            steps.append({"cmd": cmd, "args": args, "delay_ms": delay})
    return steps


def validate_startup(steps):
    """Asserts the structural facts of the BRIEF-CCP4 artifact.

    Every fact asserted here is stated in BRIEF-CCP4 section 2 (which itself
    follows CCP4-ANALYSIS section 2). A disagreement fails the generation
    instead of emitting a table that contradicts the byte source of truth.
    """
    if len(steps) != STARTUP_STEP_COUNT:
        fail("session-open table has %d events, expected %d"
             % (len(steps), STARTUP_STEP_COUNT))

    kinds = {}
    for index, step in enumerate(steps):
        kinds[step["cmd"]] = kinds.get(step["cmd"], 0) + 1
        if not step["args"]:
            fail("session-open step %d: empty args" % index)
        if len(step["args"]) > STARTUP_MAX_ARGS:
            fail("session-open step %d: %d-byte args exceed the frame budget"
                 % (index, len(step["args"])))
    for cmd, want in STARTUP_KINDS.items():
        if kinds.get(cmd, 0) != want:
            fail("session-open table: %d events for cmd 0x%02x, expected %d"
                 % (kinds.get(cmd, 0), cmd, want))
    for cmd in kinds:
        if cmd not in STARTUP_KINDS:
            fail("session-open table: unexpected cmd 0x%02x" % cmd)

    anchors = [
        (0, 0x00, "01020000496d"),        # READ_MEM 0x496d, card status
        (115, 0x01, "01020000d8c501"),    # band select d8c5 = 01
        (116, 0x01, "01020000d8c401"),    # band select d8c4 = 01
        (117, 0x01, "01020000d8c300"),    # band select d8c3 = 00
        (118, 0x01, "01020000d8b001"),    # band select d8b0 = 01
        (119, 0x01, "01020000d8b101"),    # band select d8b1 = 01
        (120, 0x01, "01020000d8af00"),    # band select d8af = 00
        (121, 0x01, "01020000d8af01"),    # band select d8af = 01
        (166, 0x01, "01020000dab000"),    # final WRITE_MEM 0xdab0 <- 00
    ]
    for index, cmd, args_hex in anchors:
        if steps[index]["cmd"] != cmd or steps[index]["args"] != \
                bytes.fromhex(args_hex):
            fail("session-open step %d: expected cmd 0x%02x args %s"
                 % (index, cmd, args_hex))

    for index in STARTUP_CARD_BLOCK_STEPS:
        step = steps[index]
        if step["cmd"] != 0x01:
            fail("session-open step %d: the 0x4900 card delivery is not a "
                 "WRITE_MEM" % index)
        if len(step["args"]) != STARTUP_CARD_BLOCK_LEN:
            fail("session-open step %d: %d-byte args, expected %d"
                 % (index, len(step["args"]), STARTUP_CARD_BLOCK_LEN))
        if not step["args"].startswith(STARTUP_CARD_BLOCK_PREFIX):
            fail("session-open step %d: not the 18-byte 0x4900 b0 10 delivery"
                 % index)


def validate_startup_fulldelay(fulldelay, capped):
    """Asserts that the full-delay artifact is the capped one, repaced.

    BRIEF-CCP6-E1 amendment: artifacts/ccp6-startup-fulldelay.txt is the verified
    true-delay extraction and the delay source of truth. It is not re-derived
    from a pcap here, so it is checked against the capped artifact instead:

      * 167 steps, and (cmd, args) byte-identical step for step (the brief's
        "every byte identical to today, one variable: pacing");
      * exactly the three previously-capped steps differ, each capped at 250 ms
        and carrying its stated true value above it;
      * the other 164 delays agree exactly (164/164 agreement);
      * the D1 -> D2 window total and the whole-profile total.

    A disagreement fails the generation instead of emitting a table that
    contradicts either artifact.
    """
    if len(fulldelay) != STARTUP_STEP_COUNT:
        fail("%s: %d events, expected %d"
             % (STARTUP_FULLDELAY_SOURCE, len(fulldelay), STARTUP_STEP_COUNT))
    if len(capped) != STARTUP_STEP_COUNT:
        fail("the capped session-open table has %d events, expected %d"
             % (len(capped), STARTUP_STEP_COUNT))

    uncapped = sorted(STARTUP_FULLDELAY_UNCAPPED.items())
    for index, (step, base) in enumerate(zip(fulldelay, capped)):
        if step["cmd"] != base["cmd"] or step["args"] != base["args"]:
            fail("%s: step %d is not the capped step's (cmd, args): the two "
                 "tables must differ in pacing only"
                 % (STARTUP_FULLDELAY_SOURCE, index))
        if step["delay_ms"] == base["delay_ms"]:
            continue
        expected = STARTUP_FULLDELAY_UNCAPPED.get(index)
        if expected is None:
            fail("%s: step %d delay is %d ms, the capped artifact has %d ms; "
                 "only steps %s may differ"
                 % (STARTUP_FULLDELAY_SOURCE, index, step["delay_ms"],
                    base["delay_ms"], [i for i, _v in uncapped]))
        if base["delay_ms"] != STARTUP_DELAY_MAX:
            fail("%s: step %d differs, but the capped artifact does not hold it "
                 "at the %d ms cap" % (STARTUP_FULLDELAY_SOURCE, index,
                                       STARTUP_DELAY_MAX))
        if step["delay_ms"] != expected:
            fail("%s: step %d delay is %d ms, expected the verified %d ms"
                 % (STARTUP_FULLDELAY_SOURCE, index, step["delay_ms"], expected))

    differing = [index for index, (step, base)
                 in enumerate(zip(fulldelay, capped))
                 if step["delay_ms"] != base["delay_ms"]]
    if differing != [index for index, _value in uncapped]:
        fail("%s: the uncapped steps are %s, expected %s"
             % (STARTUP_FULLDELAY_SOURCE, differing,
                [index for index, _value in uncapped]))

    first, last = STARTUP_FULLDELAY_WINDOW
    window = sum(step["delay_ms"] for step in fulldelay[first:last + 1])
    if window != STARTUP_FULLDELAY_WINDOW_MS:
        fail("%s: steps %d-%d sum %d ms, expected %d ms"
             % (STARTUP_FULLDELAY_SOURCE, first, last, window,
                STARTUP_FULLDELAY_WINDOW_MS))
    total = sum(step["delay_ms"] for step in fulldelay)
    if total != STARTUP_FULLDELAY_TOTAL_MS:
        fail("%s: the %d delays sum %d ms, expected %d ms"
             % (STARTUP_FULLDELAY_SOURCE, len(fulldelay), total,
                STARTUP_FULLDELAY_TOTAL_MS))


# --------------------------------------------------------------------------- #
# analysis document parsing
# --------------------------------------------------------------------------- #

def _fence_after(text, heading, nth=0):
    """Returns the body of the `nth` (0-based) code fence after `heading`.

    The satellite section carries two fences (BRIEF-CCP10): the 17-step script
    and, after it, the fixed postamble. `nth` selects which one; the default is
    the first, i.e. the pre-CCP-10 behaviour.
    """
    index = text.find(heading)
    if index < 0:
        fail("heading %r not found in the analysis document" % heading)
    pos = index
    block = None
    for _ in range(nth + 1):
        start = text.find("```", pos)
        if start < 0:
            fail("no code fence after %r" % heading)
        body_start = text.find("\n", start)
        end = text.find("```", body_start)
        if body_start < 0 or end < 0:
            fail("unterminated code fence after %r" % heading)
        block = text[body_start + 1:end]
        pos = end + 3
    return block


def _strip_comment(line):
    for marker in ("/*", "<--", "#"):
        pos = line.find(marker)
        if pos >= 0:
            line = line[:pos]
    return line.strip()


def _parse_steps(block, heading):
    """Parses one analysis-document tune script into step dicts.

    One line is one command, in three forms (BRIEF-CCP9):

      `write 0x<addr> = <hex...>`   0x2b register write of the data bytes
      `read  0x<addr>`              0x2a register read, value discarded
      `xdata 0x<addr> = <byte>`     0x01 one-byte WRITE_MEM (space 0x02)

    `xdata` is a different command, not a different spelling: the two 0xf424
    toggles of analysis 8.2 are WRITE_MEM frames in every capture, and the
    register form of them was refused with status 0x15 on hardware (CCP8-RESULTS).
    A `write` step outside the register windows is refused here, so no future
    XDATA address can silently become a register write again.

    Steps carry `op` (0 = write, 1 = read, 2 = xdata), `addr`, `len`, `freq_off`
    and `data` (None for a read).
    """
    steps = []
    for raw in block.splitlines():
        line = _strip_comment(raw)
        if not line:
            continue
        read = READ_RE.match(line)
        if read:
            steps.append({
                "op": 1,
                "addr": int(read.group(1), 16),
                "len": 1,
                "freq_off": None,
                "data": None,
            })
            continue
        xdata = XDATA_RE.match(line)
        if xdata:
            addr = int(xdata.group(1), 16)
            tokens = xdata.group(2).split()
            if len(tokens) != TUNE_XDATA_LEN:
                fail("%r: an xdata step is exactly %d data byte, found %d"
                     % (heading, TUNE_XDATA_LEN, len(tokens)))
            try:
                value = int(tokens[0], 16)
            except ValueError:
                fail("%r: bad xdata byte %r" % (heading, tokens[0]))
            if not 0 <= value <= 0xFF:
                fail("%r: xdata byte out of range: %r" % (heading, tokens[0]))
            if not 0 <= addr <= 0xFFFF:
                fail("%r: xdata address 0x%x does not fit the step table"
                     % (heading, addr))
            steps.append({
                "op": 2,
                "addr": addr,
                "len": TUNE_XDATA_LEN,
                "freq_off": None,
                "data": bytes([value]),
            })
            continue
        write = WRITE_RE.match(line)
        if not write:
            fail("%r: unparsable script line %r" % (heading, raw))
        addr = int(write.group(1), 16)
        if addr not in TUNE_REGISTER_ADDRS:
            fail("%r: `write` to 0x%04x is not a register window "
                 "(0x03c0/0x03c8/0x03cc); an XDATA write must use the `xdata` "
                 "form" % (heading, addr))
        tokens = write.group(2).split()
        placeholders = []
        data = bytearray()
        for pos, token in enumerate(tokens):
            if token.startswith("<"):
                placeholders.append(pos)
                data.append(0x00)
                continue
            try:
                value = int(token, 16)
            except ValueError:
                fail("%r: bad data byte %r" % (heading, token))
            if not 0 <= value <= 0xFF:
                fail("%r: data byte out of range: %r" % (heading, token))
            data.append(value)
        freq_off = None
        if placeholders:
            if placeholders != list(range(placeholders[0],
                                          placeholders[0] + len(placeholders))):
                fail("%r: frequency placeholders are not contiguous" % heading)
            if len(placeholders) != 3:
                fail("%r: expected 3 frequency placeholder bytes, found %d"
                     % (heading, len(placeholders)))
            freq_off = placeholders[0]
        steps.append({
            "op": 0,
            "addr": addr,
            "len": len(data),
            "freq_off": freq_off,
            "data": bytes(data),
        })
    return steps


def parse_tune_tables(docs_path):
    with open(docs_path, "r", encoding="utf-8") as fh:
        text = fh.read()

    terr = _parse_steps(_fence_after(text, "### 8.2"), "8.2")
    tune_index = [i for i, step in enumerate(terr) if step["freq_off"] is not None]
    if len(tune_index) != 1:
        fail("8.2: expected exactly one frequency step, found %d"
             % len(tune_index))
    tune_at = tune_index[0]
    tune = [terr[tune_at]]
    preamble = terr[:tune_at]
    postamble = terr[tune_at + 1:]

    if len(preamble) != TERR_PRE_STEPS:
        fail("8.2: %d preamble steps, expected %d"
             % (len(preamble), TERR_PRE_STEPS))
    if len(postamble) != TERR_POST_STEPS:
        fail("8.2: %d postamble steps, expected %d"
             % (len(postamble), TERR_POST_STEPS))
    if tune[0]["len"] != XIT_TERR_TUNE_LEN:
        fail("8.2: tune write is %d bytes, expected %d"
             % (tune[0]["len"], XIT_TERR_TUNE_LEN))
    if tune[0]["freq_off"] != XIT_TERR_TUNE_FREQ_OFF:
        fail("8.2: tune frequency offset is %d, expected %d"
             % (tune[0]["freq_off"], XIT_TERR_TUNE_FREQ_OFF))

    sat = _parse_steps(_fence_after(text, "### 9.2"), "9.2")
    if len(sat) != SAT_STEPS:
        fail("9.2: %d satellite steps, expected %d" % (len(sat), SAT_STEPS))
    sat_freq = [i for i, step in enumerate(sat) if step["freq_off"] is not None]
    if len(sat_freq) != 1:
        fail("9.2: expected exactly one frequency step, found %d"
             % len(sat_freq))
    if sat[sat_freq[0]]["len"] != XIT_SAT_TUNE_LEN:
        fail("9.2: frequency write is %d bytes, expected %d"
             % (sat[sat_freq[0]]["len"], XIT_SAT_TUNE_LEN))
    if sat[sat_freq[0]]["freq_off"] != XIT_SAT_TUNE_FREQ_OFF:
        fail("9.2: frequency offset is %d, expected %d"
             % (sat[sat_freq[0]]["freq_off"], XIT_SAT_TUNE_FREQ_OFF))

    # BRIEF-CCP10: the second fence of 9.2 is the fixed postamble that follows
    # the 17-step script. The same step parser applies (including the `xdata`
    # form and the register-address guard); a postamble step must not carry a
    # frequency placeholder, and the op mix is asserted so a truncated fence
    # cannot be emitted as a shorter table.
    sat_post = _parse_steps(_fence_after(text, "### 9.2", 1), "9.2 postamble")
    if len(sat_post) != SAT_POST_STEPS:
        fail("9.2: %d satellite postamble steps, expected %d"
             % (len(sat_post), SAT_POST_STEPS))
    post_ops = {}
    for step in sat_post:
        post_ops[step["op"]] = post_ops.get(step["op"], 0) + 1
        if step["freq_off"] is not None:
            fail("9.2: a satellite postamble step must not carry a frequency "
                 "field")
    for op, (want, name) in SAT_POST_OPS.items():
        if post_ops.get(op, 0) != want:
            fail("9.2: the satellite postamble has %d %s steps, expected %d"
                 % (post_ops.get(op, 0), name, want))

    return preamble, tune, postamble, sat, sat_post


def cross_check_sat(sat, trace_path):
    """Compares the documented 17-step satellite script with a capture trace.

    The trace holds the real captured bytes (two identical passes). Bytes covered
    by a frequency placeholder are compared for position only, since the document
    script is frequency-agnostic.
    """
    writes = []
    with open(trace_path, "r", encoding="ascii") as fh:
        for raw in fh:
            line = _strip_comment(raw)
            if not line:
                continue
            match = SAT_TRACE_RE.match(line)
            if not match:
                continue
            writes.append((int(match.group(1), 16),
                           bytes.fromhex(match.group(2).replace(" ", ""))))

    # The trace also contains the band-select d8xx writes and the 21-byte demod
    # init block; the 17-command tuner script starts at the first
    # `0x03cc = 08 01` write.
    start = None
    for index, (addr, data) in enumerate(writes):
        if addr == 0x03CC and data == b"\x08\x01":
            start = index
            break
    if start is None:
        fail("%s: no `0x03cc = 08 01` script start" % trace_path)
    writes = writes[start:]
    if len(writes) < SAT_STEPS:
        fail("%s: %d writes after the script start, expected at least %d"
             % (trace_path, len(writes), SAT_STEPS))

    first = writes[:SAT_STEPS]
    for index, step in enumerate(sat):
        addr, data = first[index]
        if addr != step["addr"]:
            fail("satellite step %d: trace address 0x%04x, document 0x%04x"
                 % (index, addr, step["addr"]))
        if len(data) != step["len"]:
            fail("satellite step %d: trace has %d data bytes, document %d"
                 % (index, len(data), step["len"]))
        for pos in range(step["len"]):
            if step["freq_off"] is not None and \
                    step["freq_off"] <= pos < step["freq_off"] + 3:
                continue
            if data[pos] != step["data"][pos]:
                fail("satellite step %d byte %d: trace 0x%02x, document 0x%02x"
                     % (index, pos, data[pos], step["data"][pos]))
    # The captured file contains a second, verification pass that is identical to
    # the first (analysis 9.2). It is truncated in artifacts/xit-bs-tune-trace.txt,
    # so only the steps that are present are compared; the first pass is complete
    # and is the one that matters.
    second = writes[SAT_STEPS:]
    for index, (addr, data) in enumerate(second):
        if index >= SAT_STEPS:
            break
        if (addr, data) != first[index]:
            fail("satellite second pass differs at step %d" % index)


# --------------------------------------------------------------------------- #
# C emission
# --------------------------------------------------------------------------- #

def c_array(name, data, indent="    "):
    lines = ["static const uint8_t %s[%d] = {" % (name, len(data))]
    for start in range(0, len(data), 12):
        chunk = data[start:start + 12]
        lines.append(indent + ", ".join("0x%02x" % byte for byte in chunk) + ",")
    lines.append("};")
    return lines


def provenance(what, source, extra=()):
    lines = [
        "/* GENERATED FILE - do not edit.",
        " * generator : %s %s" % (GEN_NAME, GEN_VERSION),
        " * table     : %s" % what,
        " * source    : %s" % source,
    ]
    lines.extend(" * %s" % line for line in extra)
    lines.append(" */")
    return lines


def emit_header(out_path, sources):
    lines = provenance("counts and extern declarations", ", ".join(sources))
    lines += [
        "#ifndef XIT_GENERATED_H",
        "#define XIT_GENERATED_H",
        "",
        "#include <stddef.h>",
        "#include <stdint.h>",
        "",
        '#include "xit/xit_replay.h"',
        '#include "xit/xit_tune.h"',
        "",
        "#define XIT_FW_BLOCK_COUNT %du" % FW_BLOCK_COUNT,
        "extern const struct xit_fw_block xit_fw_table[XIT_FW_BLOCK_COUNT];",
        "",
        "#define XIT_INIT_STEP_COUNT %du" % INIT_STEP_COUNT,
        "extern const struct xit_init_step xit_init_table[XIT_INIT_STEP_COUNT];",
        "",
        "#define XIT_TERR_PRE_STEP_COUNT %du" % TERR_PRE_STEPS,
        "extern const struct xit_tune_step "
        "xit_terr_pre_table[XIT_TERR_PRE_STEP_COUNT];",
        "",
        "#define XIT_TERR_TUNE_STEP_COUNT %du" % TERR_TUNE_STEPS,
        "extern const struct xit_tune_step "
        "xit_terr_tune_table[XIT_TERR_TUNE_STEP_COUNT];",
        "",
        "#define XIT_TERR_POST_STEP_COUNT %du" % TERR_POST_STEPS,
        "extern const struct xit_tune_step "
        "xit_terr_post_table[XIT_TERR_POST_STEP_COUNT];",
        "",
        "#define XIT_SAT_STEP_COUNT %du" % SAT_STEPS,
        "extern const struct xit_tune_step xit_sat_table[XIT_SAT_STEP_COUNT];",
        "",
        "#define XIT_SAT_POST_STEP_COUNT %du" % SAT_POST_STEPS,
        "extern const struct xit_tune_step "
        "xit_sat_post_table[XIT_SAT_POST_STEP_COUNT];",
        "",
        "/* BRIEF-CCP3: the pre-tune demod block that follows band select and",
        " * precedes the run-up. It keeps its own step type for its per-band",
        " * artifact tables and the CCP-7 insert point. As of BRIEF-CCP9 the",
        " * tune step type covers all three command forms too: 0x2b register",
        " * writes, 0x2a register reads and 0x01 one-byte XDATA writes. */",
        "enum xit_pretune_op {",
        "    XIT_PRETUNE_REGW = 0,  /* 0x2b write of len bytes at addr      */",
        "    XIT_PRETUNE_REGR = 1,  /* 0x2a read of len bytes; value dropped */",
        "    XIT_PRETUNE_XDATA = 2  /* 0x01 write of data[0] at addr         */",
        "};",
        "",
        "struct xit_pretune_step {",
        "    uint8_t op;",
        "    uint16_t addr; /* every captured XDATA address fits 16 bits */",
        "    uint8_t len;",
        "    const uint8_t *data;",
        "};",
        "",
        "#define XIT_TERR_PRETUNE_STEP_COUNT %du" % PRETUNE_TERR_EVENTS,
        "extern const struct xit_pretune_step",
        "xit_terr_pretune_table[XIT_TERR_PRETUNE_STEP_COUNT];",
        "",
        "#define XIT_SAT_PRETUNE_STEP_COUNT %du" % PRETUNE_SAT_EVENTS,
        "extern const struct xit_pretune_step",
        "xit_sat_pretune_table[XIT_SAT_PRETUNE_STEP_COUNT];",
        "",
        "/* BRIEF-CCP4: the 167-event session-open (startup phase) replayed",
        " * verbatim from artifacts/ccp4-startup-app.txt after the init replay",
        " * and before band select. There is no captured sequence byte here",
        " * (`seq` in xit_init_step): the session-open replay reframes every",
        " * command with the device's running sequence, exactly as the",
        " * xit_replay_init() running-sequence path does. `args` points at static",
        " * data and is never NULL (every captured event carries args). */",
        "struct xit_startup_step {",
        "    uint8_t cmd;",
        "    uint8_t args_len;",
        "    uint16_t delay_ms;",
        "    const uint8_t *args;",
        "};",
        "",
        "#define XIT_STARTUP_STEP_COUNT %du" % STARTUP_STEP_COUNT,
        "extern const struct xit_startup_step "
        "xit_startup_table[XIT_STARTUP_STEP_COUNT];",
        "",
        "/* BRIEF-CCP6 E1: the full-delay (uncapped) variant of the same 167",
        " * steps. (cmd, args) are the capped table's byte for byte; only",
        " * delay_ms differs, at the three steps the CCP-4 artifact capped at",
        " * 250 ms (1 = 5009 ms, 157 = 551 ms, 160 = 631 ms). Selected by",
        " * xit_replay_policy.startup_full_delays (runner flag",
        " * --startup-full-delays). The values are honoured as written: the",
        " * replay path has no 250 ms cap, so this table is the only pacing",
        " * variable in the BRIEF-CCP6-PHASE2 E1 experiment. */",
        "#define XIT_STARTUP_FULLDELAY_STEP_COUNT %du" % STARTUP_STEP_COUNT,
        "extern const struct xit_startup_step",
        "xit_startup_table_fulldelay[XIT_STARTUP_FULLDELAY_STEP_COUNT];",
        "",
        "#endif /* XIT_GENERATED_H */",
        "",
    ]
    write_lines(out_path, lines)


def emit_fw(out_path, blocks, source):
    lines = provenance(
        "186 captured cmd 0x29 firmware block writes",
        source,
        ["capture   : pcaps/xit_square_plugin.pcapng (certified 186/186 by "
         "VERIFY-1-ADDENDUM.md)",
         "note      : flag 0x02 at block index 21 is capture fact; its meaning is "
         "unknown and it is carried as data only"])
    lines.append("")
    lines.append('#include "xit_generated.h"')
    lines.append("")
    for index, (_addr, _flag, payload) in enumerate(blocks):
        lines.extend(c_array("fw_payload_%d" % index, payload))
        lines.append("")
    lines.append("const struct xit_fw_block "
                 "xit_fw_table[XIT_FW_BLOCK_COUNT] = {")
    for index, (addr, flag, payload) in enumerate(blocks):
        lines.append("    {0x%04xu, 0x%02xu, %du, fw_payload_%d},"
                     % (addr, flag, len(payload), index))
    lines.append("};")
    lines.append("")
    write_lines(out_path, lines)


def emit_init(out_path, steps, delays, source):
    lines = provenance(
        "408-step plug-in init sequence (captured sequence bytes, trace delays)",
        source,
        ["capture   : xit_square_plugin.pcapng, 408 commands, sequence 0x%02x..0x%02x"
         % (steps[0][1], steps[-1][1]),
         "note      : the firmware block frames come from the 186-block artifact; "
         "delays are milliseconds between consecutive captures"])
    lines.append("")
    lines.append('#include "xit_generated.h"')
    lines.append("")
    for index, (_ts, _seq, _cmd, args) in enumerate(steps):
        if args:
            lines.extend(c_array("init_args_%d" % index, args))
            lines.append("")
    lines.append("const struct xit_init_step "
                 "xit_init_table[XIT_INIT_STEP_COUNT] = {")
    for index, (_ts, seq, cmd, args) in enumerate(steps):
        pointer = ("init_args_%d" % index) if args else "NULL"
        lines.append("    {0x%02xu, 0x%02xu, %du, %du, %s},"
                     % (seq, cmd, len(args), delays[index], pointer))
    lines.append("};")
    lines.append("")
    write_lines(out_path, lines)


def _emit_tune_array(lines, prefix, steps):
    """Emits one static byte array per write/xdata step; reads point at NULL."""
    declared = []
    for index, step in enumerate(steps):
        if step["op"] != 1 and step["data"]:
            name = "%s_%d" % (prefix, index)
            lines.extend(c_array(name, step["data"]))
            lines.append("")
            declared.append(name)
        else:
            declared.append("NULL")
    return declared


def _emit_tune_table(lines, name, steps, pointers, count_macro):
    op_name = {0: "XIT_TUNE_WRITE", 1: "XIT_TUNE_READ", 2: "XIT_TUNE_XDATA"}
    lines.append("const struct xit_tune_step %s[%s] = {" % (name, count_macro))
    for step, pointer in zip(steps, pointers):
        op = op_name[step["op"]]
        freq = "0xFFu" if step["freq_off"] is None else "%du" % step["freq_off"]
        lines.append("    {%s, 0x%04xu, %du, %s, %s},"
                     % (op, step["addr"], step["len"], freq, pointer))
    lines.append("};")
    lines.append("")


def emit_terr(out_path, preamble, tune, postamble, source):
    lines = provenance(
        "terrestrial tune script (fixed preamble, parameterised tune, postamble)",
        source,
        ["document  : docs/XIT-SQR100-usb-analysis.md section 8.2",
         "note      : the analysis calls this 'the 21 commands before the tune'; the "
         "block lists 22 entries (21 writes + 1 read), replayed in order",
         "note      : the 18-byte tune write carries LE24 kHz at data offset 9"])
    lines.append("")
    lines.append('#include "xit_generated.h"')
    lines.append("")
    pre_ptrs = _emit_tune_array(lines, "terr_pre", preamble)
    tune_ptrs = _emit_tune_array(lines, "terr_tune", tune)
    post_ptrs = _emit_tune_array(lines, "terr_post", postamble)
    _emit_tune_table(lines, "xit_terr_pre_table", preamble, pre_ptrs,
                     "XIT_TERR_PRE_STEP_COUNT")
    _emit_tune_table(lines, "xit_terr_tune_table", tune, tune_ptrs,
                     "XIT_TERR_TUNE_STEP_COUNT")
    _emit_tune_table(lines, "xit_terr_post_table", postamble, post_ptrs,
                     "XIT_TERR_POST_STEP_COUNT")
    write_lines(out_path, lines)


def emit_sat(out_path, sat, sat_post, source):
    lines = provenance(
        "17-command satellite tune script",
        source,
        ["document  : docs/XIT-SQR100-usb-analysis.md section 9.2",
         "cross-check: artifacts/xit-bs-tune-trace.txt (two identical captured "
         "passes, non-frequency bytes byte-identical)",
         "note      : frequency is LE24 at data offset 2, field = "
         "(RF_kHz - 10678000) / 4"])
    lines.append("")
    lines.append('#include "xit_generated.h"')
    lines.append("")
    pointers = _emit_tune_array(lines, "sat", sat)
    _emit_tune_table(lines, "xit_sat_table", sat, pointers, "XIT_SAT_STEP_COUNT")
    lines.append("/* BRIEF-CCP10: the fixed 9-step satellite postamble that follows")
    lines.append(" * the 17-step script (the second fence of analysis 9.2): six 0x2b")
    lines.append(" * writes to 0x03c8, the two one-byte 0x01 XDATA toggles of 0xf424")
    lines.append(" * and one discarded 0x2a read. It is the tail both BS captures")
    lines.append(" * carry after the script's last step, 0x03cc = 08 00. */")
    lines.append("")
    post_pointers = _emit_tune_array(lines, "satpost", sat_post)
    _emit_tune_table(lines, "xit_sat_post_table", sat_post, post_pointers,
                     "XIT_SAT_POST_STEP_COUNT")
    write_lines(out_path, lines)


def _emit_pretune_arrays(lines, prefix, steps):
    """Emits one static byte array per write step; read steps point at NULL."""
    pointers = []
    for index, step in enumerate(steps):
        if step["data"] is None:
            pointers.append("NULL")
            continue
        name = "%s_%d" % (prefix, index)
        lines.extend(c_array(name, step["data"]))
        lines.append("")
        pointers.append(name)
    return pointers


def _emit_pretune_table(lines, name, steps, pointers, count_macro):
    op_name = {
        "regw": "XIT_PRETUNE_REGW",
        "regr": "XIT_PRETUNE_REGR",
        "xdata": "XIT_PRETUNE_XDATA",
    }
    lines.append("const struct xit_pretune_step %s[%s] = {"
                 % (name, count_macro))
    for step, pointer in zip(steps, pointers):
        lines.append("    {%s, 0x%04xu, %du, %s},"
                     % (op_name[step["kind"]], step["addr"], step["len"],
                        pointer))
    lines.append("};")
    lines.append("")


def emit_pretune(out_path, terr, sat):
    lines = provenance(
        "per-band pre-tune demod block (BRIEF-CCP3, CCP3-ANALYSIS)",
        "artifacts/ccp3-pretune-terrestrial.txt, "
        "artifacts/ccp3-pretune-satellite.txt",
        ["capture   : app 229-807, bs-capture 230-716, bs102 230-702 demod "
         "subsequence (REGW + REGR + XDATA; B-CAS and doorbell removed)",
         "note      : events are replayed in artifact order; the REGR values in "
         "the artifacts are capture evidence and are discarded at run time",
         "note      : no delays; the block runs before the run-up, on a cold "
         "tune only (retune policy out of scope)"])
    lines.append("")
    lines.append('#include "xit_generated.h"')
    lines.append("")
    terr_pointers = _emit_pretune_arrays(lines, "terr_pretune", terr)
    _emit_pretune_table(lines, "xit_terr_pretune_table", terr, terr_pointers,
                        "XIT_TERR_PRETUNE_STEP_COUNT")
    sat_pointers = _emit_pretune_arrays(lines, "sat_pretune", sat)
    _emit_pretune_table(lines, "xit_sat_pretune_table", sat, sat_pointers,
                        "XIT_SAT_PRETUNE_STEP_COUNT")
    write_lines(out_path, lines)


def emit_startup(out_path, steps, fulldelay):
    lines = provenance(
        "167-event session-open (startup phase) command sequence (BRIEF-CCP4)",
        "artifacts/ccp4-startup-app.txt",
        ["capture   : pcaps/xit_square_start_app_watch_5minutes.pcapng, OUT "
         "frames 0..166 of an app session (a session-open phase, not the plug-in "
         "init)",
         "note      : no sequence bytes; every command is reframed with the "
         "device's running sequence at replay time",
         "note      : the two 0x4900 card-data deliveries (steps 104 and 163, 24 "
         "args bytes each = 6 framing bytes + an 18-byte payload) are replayed "
         "verbatim although they are session-specific and knowingly stale; every "
         "response payload is discarded, never compared",
         "full-delay: BRIEF-CCP6 E1 - xit_startup_table_fulldelay carries the same",
         "            167 steps with the capture's true, uncapped delays from",
         "            artifacts/ccp6-startup-fulldelay.txt (verified",
         "            extraction; cross-checked here, never re-derived from a pcap).",
         "            (cmd, args) and the startup_args_N arrays are the capped",
         "            table's: only delay_ms differs, at the three steps the capped",
         "            artifact holds at 250 ms (1 = 5009 ms, 157 = 551 ms,",
         "            160 = 631 ms); the other 164 agree exactly."])
    lines.append("")
    lines.append('#include "xit_generated.h"')
    lines.append("")
    for index, step in enumerate(steps):
        lines.extend(c_array("startup_args_%d" % index, step["args"]))
        lines.append("")
    lines.append("const struct xit_startup_step "
                 "xit_startup_table[XIT_STARTUP_STEP_COUNT] = {")
    for index, step in enumerate(steps):
        lines.append("    {0x%02xu, %du, %du, startup_args_%d},"
                     % (step["cmd"], len(step["args"]), step["delay_ms"], index))
    lines.append("};")
    lines.append("")
    lines.append("/* BRIEF-CCP6 E1: the full-delay variant. The step order, the")
    lines.append(" * command byte, the argument bytes and the arg arrays are the")
    lines.append(" * capped table's (asserted equal at generation time), so the two")
    lines.append(" * tables cannot disagree on a payload byte: the experiment's one")
    lines.append(" * variable is delay_ms, and these values are honoured as written")
    lines.append(" * because the replay path adds no cap. */")
    lines.append("const struct xit_startup_step")
    lines.append("xit_startup_table_fulldelay[XIT_STARTUP_FULLDELAY_STEP_COUNT] "
                 "= {")
    for index, step in enumerate(fulldelay):
        lines.append("    {0x%02xu, %du, %du, startup_args_%d},"
                     % (step["cmd"], len(step["args"]), step["delay_ms"], index))
    lines.append("};")
    lines.append("")
    write_lines(out_path, lines)


def write_lines(path, lines):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("\n".join(lines))
        if not lines or lines[-1] != "":
            fh.write("\n")


def write_sha256sums(path, files):
    """Writes `sha256  path` lines for the generated tables and the inputs."""
    lines = [
        "# SHA-256 manifest for the generated replay tables and their inputs.",
        "# Written by %s %s. Regenerate with:" % (GEN_NAME, GEN_VERSION),
        "#   python3 tools/gen_tables.py --out src/core/generated "
        "--sha256sums artifacts/SHA256SUMS",
        "# Verify with: sha256sum -c artifacts/SHA256SUMS",
    ]
    for label, file_path in files:
        try:
            with open(file_path, "rb") as fh:
                digest = hashlib.sha256(fh.read()).hexdigest()
        except OSError as exc:
            fail("cannot hash %s: %s" % (file_path, exc))
        lines.append("%s  %s" % (digest, label))
    write_lines(path, lines)


# --------------------------------------------------------------------------- #
# main
# --------------------------------------------------------------------------- #

def main(argv=None):
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--out", default="src/core/generated",
                        help="output directory (default: src/core/generated)")
    parser.add_argument("--artifacts", default="artifacts",
                        help="artifacts directory (default: artifacts)")
    parser.add_argument("--docs", default="docs",
                        help="docs directory (default: docs)")
    parser.add_argument("--check", action="store_true",
                        help="validate the inputs only, emit nothing")
    parser.add_argument("--sha256sums", default=None,
                        help="also write a sha256sum(1) manifest of the generated "
                             "tables and their inputs to this path")
    args = parser.parse_args(argv)

    try:
        fw_blocks = read_fw_blocks(
            os.path.join(args.artifacts, "xit-fw-blocks.txt"))

        replay_path = os.path.join(args.artifacts, "xit-init-replay.txt")
        if os.path.exists(replay_path):
            steps, init_source = read_init_replay(replay_path)
        else:
            steps, init_source = read_init_trace(
                os.path.join(args.artifacts, "xit-init-trace.txt"), fw_blocks)
        validate_init(steps)
        delays = compute_delays(steps)

        preamble, tune, postamble, sat, sat_post = parse_tune_tables(
            os.path.join(args.docs, "XIT-SQR100-usb-analysis.md"))
        cross_check_sat(sat, os.path.join(args.artifacts,
                                          "xit-bs-tune-trace.txt"))

        # BRIEF-CCP3: the two artifacts are the byte source of truth.
        terr_pretune = read_pretune(
            os.path.join(args.artifacts, "ccp3-pretune-terrestrial.txt"))
        sat_pretune = read_pretune(
            os.path.join(args.artifacts, "ccp3-pretune-satellite.txt"))
        validate_pretune(terr_pretune, "terrestrial", PRETUNE_TERR_EVENTS,
                         PRETUNE_TERR_KINDS, 0xA2, 0x02, 0x10, 0x00, "8028")
        validate_pretune(sat_pretune, "satellite", PRETUNE_SAT_EVENTS,
                         PRETUNE_SAT_KINDS, 0xA1, 0x01, 0x08, 0x01, "8030")

        # BRIEF-CCP4: the session-open artifact is the byte source of truth.
        startup = read_startup(
            os.path.join(args.artifacts, "ccp4-startup-app.txt"))
        validate_startup(startup)

        # BRIEF-CCP6 E1: the true-delay variant. Its artifact is the delay source
        # of truth (verified extraction); the (cmd, args) bytes must be the capped
        # table's, so this check is what makes the experiment single-variable.
        fulldelay = read_startup(
            os.path.join(args.artifacts, STARTUP_FULLDELAY_SOURCE),
            STARTUP_FULLDELAY_DELAY_MAX)
        validate_startup_fulldelay(fulldelay, startup)
    except GenError as exc:
        print("gen_tables: FAIL: %s" % exc, file=sys.stderr)
        return 1

    print("firmware blocks : %d (7754 payload bytes, artifact assertions and the "
          "certified SHA-256 passed)" % len(fw_blocks))
    print("init sequence   : %d steps, sequence 0x%02x..0x%02x, source: %s"
          % (len(steps), steps[0][1], steps[-1][1], init_source))
    print("terrestrial     : %d preamble + %d tune + %d postamble steps"
          % (len(preamble), len(tune), len(postamble)))
    print("satellite       : %d steps (cross-checked against the BS trace) + "
          "%d postamble steps" % (len(sat), len(sat_post)))
    print("pre-tune blocks : %d terrestrial + %d satellite events "
          "(artifact byte-exact, read values discarded)"
          % (len(terr_pretune), len(sat_pretune)))
    print("session open    : %d events (artifact order, running sequence, "
          "response payloads discarded)" % len(startup))
    print("session open fd : %d events, true delays (%s), steps %d-%d sum %d ms, "
          "total %d ms"
          % (len(fulldelay),
             ", ".join("%d=%d ms" % (index, value)
                       for index, value in sorted(
                           STARTUP_FULLDELAY_UNCAPPED.items())),
             STARTUP_FULLDELAY_WINDOW[0], STARTUP_FULLDELAY_WINDOW[1],
             STARTUP_FULLDELAY_WINDOW_MS, STARTUP_FULLDELAY_TOTAL_MS))

    if args.check:
        print("check only: no files written")
        return 0

    sources = ["artifacts/xit-fw-blocks.txt", init_source,
               "docs/XIT-SQR100-usb-analysis.md 8.2/9.2",
               "artifacts/ccp3-pretune-terrestrial.txt + "
               "artifacts/ccp3-pretune-satellite.txt",
               "artifacts/ccp4-startup-app.txt + "
               "artifacts/ccp6-startup-fulldelay.txt"]
    emit_header(os.path.join(args.out, "xit_generated.h"), sources)
    emit_fw(os.path.join(args.out, "xit_fw_replay.c"), fw_blocks,
            "artifacts/xit-fw-blocks.txt")
    emit_init(os.path.join(args.out, "xit_init_replay.c"), steps, delays,
              init_source)
    emit_terr(os.path.join(args.out, "xit_terr_tables.c"), preamble, tune,
              postamble, "docs/XIT-SQR100-usb-analysis.md 8.2")
    emit_sat(os.path.join(args.out, "xit_sat_tables.c"), sat, sat_post,
             "docs/XIT-SQR100-usb-analysis.md 9.2")
    emit_pretune(os.path.join(args.out, "xit_pretune_tables.c"), terr_pretune,
                 sat_pretune)
    emit_startup(os.path.join(args.out, "xit_startup_tables.c"), startup,
                 fulldelay)

    print("wrote xit_generated.h, xit_fw_replay.c, xit_init_replay.c, "
          "xit_terr_tables.c, xit_sat_tables.c, xit_pretune_tables.c, "
          "xit_startup_tables.c to %s"
          % args.out)

    if args.sha256sums:
        # The manifest intentionally stays the Step-1 set: artifacts/SHA256SUMS
        # is outside the CCP-3/CCP-4 scope fence, and the added tables are
        # covered by the byte-equality checks against their artifacts instead.
        files = []
        for name in ("xit_generated.h", "xit_fw_replay.c", "xit_init_replay.c",
                     "xit_terr_tables.c", "xit_sat_tables.c"):
            files.append((os.path.join(args.out, name),
                          os.path.join(args.out, name)))
        files.append(("artifacts/xit-fw-blocks.txt",
                      os.path.join(args.artifacts, "xit-fw-blocks.txt")))
        trace = os.path.join(args.artifacts, "xit-init-trace.txt")
        if os.path.exists(trace):
            files.append(("artifacts/xit-init-trace.txt", trace))
        replay = os.path.join(args.artifacts, "xit-init-replay.txt")
        if os.path.exists(replay):
            files.append(("artifacts/xit-init-replay.txt", replay))
        files.append(("docs/XIT-SQR100-usb-analysis.md",
                      os.path.join(args.docs, "XIT-SQR100-usb-analysis.md")))
        write_sha256sums(args.sha256sums, files)
        print("wrote %s" % args.sha256sums)
    return 0


if __name__ == "__main__":
    sys.exit(main())
