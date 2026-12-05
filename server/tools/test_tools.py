#!/usr/bin/env python3
"""test_tools.py -- synthetic self-tests for the M7 measurement tools.

Runs the three CLIs as subprocesses against synthetic inputs and checks their
observable behaviour.  Standard library only; no network beyond a throwaway
loopback HTTP server.

    python3 server/tools/test_tools.py

Exit code 0 means every case passed.  This is synthetic evidence only: it
proves the tools read the formats correctly, not that any device streams.
"""

from __future__ import annotations

import http.server
import re
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
CHECK_TS = TOOLS / "check_ts.py"
TS_CENSUS = TOOLS / "ts_census.py"
MEASURE = TOOLS / "measure_stream.py"
PYTHON = sys.executable

PACKET = 188
SYNC = 0x47

SUMMARY_RE = re.compile(
    r"^profile=(\S+) seconds=(\d+) bytes=(\d+) MBps=(\d+\.\d{3}) "
    r"gaps_ms p50=(\d+) p99=(\d+) max=(\d+)$"
)
CENSUS_ROW_RE = re.compile(
    r"^(0x[0-9A-F]{4})\s+(\d+)\s+([0-9.]+)\s+"
    r"(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\S+)\s*$"
)

results = []


class Failure(Exception):
    """A test assertion failed."""


def require(condition, message):
    if not condition:
        raise Failure(message)


def run_case(name, func):
    print(f"\n=== {name} ===")
    try:
        func()
    except Failure as exc:
        print(f"RESULT: FAIL -- {exc}")
        results.append((name, False, str(exc)))
    except Exception as exc:  # unexpected defect in the test harness itself
        print(f"RESULT: FAIL -- unexpected {type(exc).__name__}: {exc}")
        results.append((name, False, f"{type(exc).__name__}: {exc}"))
    else:
        print("RESULT: PASS")
        results.append((name, True, ""))


def run_tool(args, timeout=30):
    command = [PYTHON] + [str(arg) for arg in args]
    print("$ " + " ".join(str(arg) for arg in command))
    proc = subprocess.run(
        command, capture_output=True, text=True, timeout=timeout
    )
    if proc.stdout:
        print(proc.stdout.rstrip())
    if proc.stderr:
        print("stderr: " + proc.stderr.rstrip())
    print(f"exit={proc.returncode}")
    return proc


# --------------------------------------------------------------------------
# Synthetic TS construction


def build_ts():
    """Three known PIDs, planted scrambling bits, exactly one CC error.

    0x0100: 100 packets, all scrambling_control=0b11, one continuity error
            at its 10th packet (zero-based occurrence 9).
    0x0110: 60 packets, first 40 clear (0b00), last 20 with 0b10.
    0x0200: 40 packets, all clear.
    Total 200 packets / 37600 bytes.  Scrambled packets = 120.  CC errors = 1.
    """
    specs = [
        {"pid": 0x0100, "count": 100, "sc": [3] * 100, "cc_error_at": 9},
        {"pid": 0x0110, "count": 60, "sc": [0] * 40 + [2] * 20},
        {"pid": 0x0200, "count": 40, "sc": [0] * 40},
    ]
    occurrence = {spec["pid"]: 0 for spec in specs}
    counter = {spec["pid"]: 0 for spec in specs}
    packets = []
    for round_index in range(max(spec["count"] for spec in specs)):
        for spec in specs:
            pid = spec["pid"]
            index = occurrence[pid]
            if index >= spec["count"]:
                continue
            cc = counter[pid]
            if spec.get("cc_error_at") == index:
                cc = (cc + 2) & 0x0F
            header = bytes(
                [
                    SYNC,
                    (pid >> 8) & 0x1F,
                    pid & 0xFF,
                    (spec["sc"][index] << 6) | (0x01 << 4) | cc,
                ]
            )
            packets.append(header + bytes([0xAA]) * (PACKET - 4))
            counter[pid] = (cc + 1) & 0x0F
            occurrence[pid] += 1
    return b"".join(packets)


def parse_census_summary(stdout):
    lines = [line for line in stdout.splitlines() if line.strip()]
    require(lines, "ts_census produced no output")
    first = lines[0]
    fields = {}
    for key in ("packets", "sync_errors", "scrambled_packets", "cc_errors"):
        match = re.search(rf"\b{key}=(\d+)\b", first)
        require(match is not None, f"missing {key}= in ts_census summary: {first!r}")
        fields[key] = int(match.group(1))
    return first, fields, lines


# --------------------------------------------------------------------------
# Throwaway loopback HTTP server for measure_stream


class StreamHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):  # keep the self-test transcript clean
        pass

    def do_GET(self):
        config = self.server.config  # type: ignore[attr-defined]
        if self.path.startswith("/bad"):
            body = (
                b'{"error":"stream_not_started",'
                b'"message":"the stream is not running"}'
            )
            self.send_response(409)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(body)
            return

        payload = config["payload"]
        self.send_response(200)
        self.send_header("Content-Type", "video/mp2t")
        self.send_header("Transfer-Encoding", "chunked")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.flush()

        if self.path.startswith("/stall"):
            time.sleep(config["stall_seconds"])
            try:
                self.wfile.write(b"1\r\nX\r\n0\r\n\r\n")
                self.wfile.flush()
            except OSError:
                pass
            return

        chunk = config["chunk"]
        delay = config["delay"]
        try:
            for offset in range(0, len(payload), chunk):
                piece = payload[offset : offset + chunk]
                self.wfile.write(f"{len(piece):x}\r\n".encode("ascii"))
                self.wfile.write(piece)
                self.wfile.write(b"\r\n")
                self.wfile.flush()
                time.sleep(delay)
            self.wfile.write(b"0\r\n\r\n")
            self.wfile.flush()
        except OSError:
            # The measured client is allowed to stop at --bytes and close.
            pass


class QuietServer(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def handle_error(self, request, client_address):
        pass


def start_server(payload):
    server = QuietServer(("127.0.0.1", 0), StreamHandler)
    server.config = {  # type: ignore[attr-defined]
        "payload": payload,
        "chunk": 376,
        "delay": 0.01,
        "stall_seconds": 2.5,
    }
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    return server, f"http://127.0.0.1:{server.server_address[1]}"


# --------------------------------------------------------------------------
# Cases


def test_valid_ts_check_and_census(directory):
    path = Path(directory) / "valid.ts"
    data = build_ts()
    path.write_bytes(data)
    require(len(data) == 200 * PACKET, "synthetic TS size is not 200 packets")

    proc = run_tool([CHECK_TS, path])
    require(proc.returncode == 0, f"check_ts exit {proc.returncode}, expected 0")
    require(
        f"packets={200}" in proc.stdout,
        f"check_ts packet count missing: {proc.stdout!r}",
    )
    require(
        "sync=0x47 OK" in proc.stdout,
        f"check_ts did not print sync=0x47 OK: {proc.stdout!r}",
    )

    proc = run_tool([TS_CENSUS, path])
    require(proc.returncode == 0, f"ts_census exit {proc.returncode}, expected 0")
    first, summary, lines = parse_census_summary(proc.stdout)
    require(summary["packets"] == 200, f"census packets={summary['packets']}, want 200")
    require(
        summary["scrambled_packets"] == 120,
        f"census scrambled_packets={summary['scrambled_packets']}, want 120",
    )
    require(summary["cc_errors"] == 1, f"census cc_errors={summary['cc_errors']}, want 1")
    require(
        summary["sync_errors"] == 0,
        f"census sync_errors={summary['sync_errors']}, want 0",
    )

    rows = []
    for line in lines[1:]:
        match = CENSUS_ROW_RE.match(line)
        if match:
            rows.append(
                (
                    match.group(1),
                    int(match.group(2)),
                    float(match.group(3)),
                    [int(match.group(4 + index)) for index in range(4)],
                    match.group(8),
                )
            )
    expected = [
        ("0x0100", 100, 50.00, [0, 0, 0, 100], "1"),
        ("0x0110", 60, 30.00, [40, 0, 20, 0], "0"),
        ("0x0200", 40, 20.00, [40, 0, 0, 0], "0"),
    ]
    require(len(rows) == 3, f"census printed {len(rows)} PID rows, want 3")
    for got, want in zip(rows, expected):
        require(
            got[0] == want[0],
            f"PID row order: got {got[0]}, want {want[0]} (count desc, PID asc)",
        )
        require(got[1] == want[1], f"{want[0]} packets: got {got[1]}, want {want[1]}")
        require(
            abs(got[2] - want[2]) <= 0.005,
            f"{want[0]} share: got {got[2]}, want {want[2]}",
        )
        require(
            got[3] == want[3],
            f"{want[0]} scrambling distribution: got {got[3]}, want {want[3]}",
        )
        require(
            got[4] == want[4],
            f"{want[0]} cc_errors: got {got[4]}, want {want[4]}",
        )
    require(
        re.search(r"^total\s+200\s+100\.00\b", proc.stdout, re.MULTILINE) is not None,
        "census total row is missing or wrong",
    )


def test_misaligned_ts(directory):
    valid = build_ts()
    drop_at = PACKET * 37 + 50  # inside packet 37's payload
    broken = valid[:drop_at] + valid[drop_at + 1 :]
    expected_bad = PACKET * 38  # first boundary after the dropped byte
    require(
        valid[expected_bad + 1] != SYNC,
        "synthetic layout would not expose a first-bad boundary cleanly",
    )

    path = Path(directory) / "broken.ts"
    path.write_bytes(broken)
    proc = run_tool([CHECK_TS, path])
    require(proc.returncode != 0, "check_ts accepted a misaligned file")
    require("sync=0x47 FAIL" in proc.stdout, "check_ts did not report FAIL")
    require(
        re.search(rf"\bfirst_bad_offset={expected_bad}\b", proc.stdout) is not None,
        f"check_ts did not name first_bad_offset={expected_bad}: {proc.stdout!r}",
    )

    # Same one-byte drop, padded back to a 188 multiple: the boundary failure
    # must still be found independently of size % 188.
    padded = Path(directory) / "broken-padded.ts"
    padded_data = broken + b"\x00"
    require(len(padded_data) % PACKET == 0, "padded fixture is not packet-aligned")
    padded.write_bytes(padded_data)
    proc = run_tool([CHECK_TS, padded])
    require(proc.returncode != 0, "check_ts accepted a padded-but-misaligned file")
    require(
        re.search(rf"\bfirst_bad_offset={expected_bad}\b", proc.stdout) is not None,
        f"padded case did not name first_bad_offset={expected_bad}: {proc.stdout!r}",
    )


def test_measure_stream(base_url, payload):
    url = base_url + "/stream.ts"
    proc = run_tool([MEASURE, "--url", url, "--seconds", "10", "--profile", "full"])
    require(proc.returncode == 0, f"measure_stream exit {proc.returncode}, expected 0")
    lines = proc.stdout.splitlines()
    require(len(lines) == 1, f"expected exactly one stdout line, got {len(lines)}")
    match = SUMMARY_RE.match(lines[0])
    require(match is not None, f"summary does not match the S16 shape: {lines[0]!r}")
    profile, seconds, byte_count, mbps, p50, p99, maximum = match.groups()
    require(profile == "full", f"profile field is {profile!r}, want 'full'")
    require(int(byte_count) == len(payload), (
        f"reported bytes={byte_count}, served payload={len(payload)}"
    ))
    mbps_value = float(mbps)
    require(
        0.005 <= mbps_value <= 0.5,
        f"MBps={mbps_value} is outside the sane throttled band 0.005..0.5",
    )
    p50, p99, maximum = int(p50), int(p99), int(maximum)
    require(p99 >= p50, f"p99={p99} < p50={p50}")
    require(maximum >= p99, f"max={maximum} < p99={p99}")
    require(int(seconds) >= 0, "seconds is negative")

    # --bytes is an exact payload stop condition (keep the fixture limit
    # packet-aligned so it is a realistic TS prefix).
    limit = (len(payload) // 2) // PACKET * PACKET
    proc = run_tool([MEASURE, "--url", url, "--bytes", str(limit)])
    require(proc.returncode == 0, f"--bytes run exit {proc.returncode}, expected 0")
    lines = proc.stdout.splitlines()
    require(len(lines) == 1, f"--bytes: expected one stdout line, got {len(lines)}")
    match = SUMMARY_RE.match(lines[0])
    require(match is not None, f"--bytes summary shape: {lines[0]!r}")
    require(
        int(match.group(3)) == limit,
        f"--bytes reported {match.group(3)} bytes, want exactly {limit}",
    )


def test_measure_stream_non_200(base_url):
    proc = run_tool([MEASURE, "--url", base_url + "/bad.ts", "--seconds", "2"])
    require(proc.returncode == 3, f"non-200 exit {proc.returncode}, expected 3")
    require(proc.stdout == "", f"non-200 wrote to stdout: {proc.stdout!r}")
    require("HTTP 409" in proc.stderr, f"non-200 stderr lacks status: {proc.stderr!r}")
    require(
        "stream_not_started" in proc.stderr,
        f"non-200 stderr lacks server body: {proc.stderr!r}",
    )


def test_measure_stream_stall(base_url):
    started = time.perf_counter()
    proc = run_tool([MEASURE, "--url", base_url + "/stall.ts", "--seconds", "5"])
    elapsed = time.perf_counter() - started
    require(proc.returncode == 4, f"stall exit {proc.returncode}, expected 4")
    require("stalled stream" in proc.stderr, f"stall stderr: {proc.stderr!r}")
    require(proc.stdout == "", f"stall wrote to stdout: {proc.stdout!r}")
    require(elapsed < 5.0, f"stall detection took {elapsed:.1f}s, expected about 2s")


def main():
    print(f"python={sys.version.split()[0]} tools={TOOLS}")
    payload = build_ts()
    server, base_url = start_server(payload)
    print(f"loopback server={base_url} payload={len(payload)} bytes")
    try:
        with tempfile.TemporaryDirectory(prefix="m7-tools-") as directory:
            run_case("valid TS: check_ts + ts_census planted counts", lambda: test_valid_ts_check_and_census(directory))
            run_case("misaligned TS: check_ts names first bad offset", lambda: test_misaligned_ts(directory))
            run_case("measure_stream: exact bytes, MBps band, gap stats", lambda: test_measure_stream(base_url, payload))
            run_case("measure_stream: non-200 exits non-zero", lambda: test_measure_stream_non_200(base_url))
            run_case("measure_stream: stalled stream exits non-zero", lambda: test_measure_stream_stall(base_url))
    finally:
        server.shutdown()
        server.server_close()

    passed = sum(1 for _, ok, _ in results if ok)
    print(f"\nSELF-TEST RESULT: {'PASS' if passed == len(results) else 'FAIL'} "
          f"({passed}/{len(results)} cases)")
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
