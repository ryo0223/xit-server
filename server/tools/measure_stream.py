#!/usr/bin/env python3
"""measure_stream.py -- S16/H5 throughput and inter-read gap sampler.

Standard library only. Opens one HTTP URL with a raw socket, de-chunks the
response body so that the reported byte count is *payload* (MPEG-TS) bytes
rather than HTTP framing, timestamps every payload-bearing socket read, and
prints exactly one summary line on stdout in the shape fixed by PLAN-STEP2
section S16:

    profile=full seconds=10 bytes=37600 MBps=0.038 gaps_ms p50=9 p99=11 max=13

  profile   the profile value put on the wire (or already present in the URL)
  seconds   wall-clock duration of the run, rounded to whole seconds
  bytes     payload bytes received (de-chunked; HTTP framing excluded)
  MBps      bytes / 1e6 / unrounded elapsed seconds (decimal MB, as in the
            plan's 3.7 MB/s = 13.3 GB/h arithmetic)
  gaps_ms   inter-read interval distribution, in whole milliseconds, over the
            payload-bearing reads of the run (nearest-rank p50/p99)

Stop conditions: `--seconds` (default 10) or `--bytes` (exactly that many
payload bytes).  A stalled stream -- more than 2 seconds without any bytes --
and a non-200 status both exit non-zero with a diagnostic on stderr.

Exit codes: 0 success, 2 usage/URL error, 3 non-200 HTTP status, 4 network,
stall, truncation or protocol error.
"""

from __future__ import annotations

import argparse
import math
import socket
import sys
import time
from urllib.parse import quote, urlsplit, urlunsplit

STALL_SECONDS = 2.0
CONNECT_SECONDS = 5.0
MAX_HEADER_BYTES = 64 * 1024
MAX_FRAMING_LINE = 8 * 1024
READ_SIZE = 64 * 1024


class MeasureError(Exception):
    """A runtime failure with a CLI exit code."""

    exit_code = 4


class UsageError(MeasureError):
    exit_code = 2


class HttpStatusError(MeasureError):
    exit_code = 3

    def __init__(self, status: int, reason: str, body: str) -> None:
        self.status = status
        self.reason = reason
        self.body = body
        detail = f"HTTP {status}"
        if reason:
            detail += f" {reason}"
        detail += " (expected 200)"
        if body:
            detail += f": {body}"
        super().__init__(detail)


def recv_bytes(sock: socket.socket) -> bytes:
    """One recv, turning the stall timeout into a clear error."""
    try:
        return sock.recv(READ_SIZE)
    except socket.timeout:
        raise MeasureError(
            f"stalled stream: no bytes received for more than {STALL_SECONDS:.0f} s"
        ) from None
    except OSError as exc:
        raise MeasureError(f"socket read failed: {exc}") from None


def read_head(sock: socket.socket):
    """Read the response head; return (head bytes, leftover body bytes)."""
    buf = bytearray()
    while True:
        idx = buf.find(b"\r\n\r\n")
        if idx >= 0:
            return bytes(buf[:idx]), bytes(buf[idx + 4 :])
        if len(buf) > MAX_HEADER_BYTES:
            raise MeasureError(
                f"response headers exceed {MAX_HEADER_BYTES} bytes"
            )
        data = recv_bytes(sock)
        if not data:
            raise MeasureError(
                "connection closed before the response headers were complete"
            )
        buf.extend(data)


def parse_response_head(head: bytes):
    """Return (status code, reason phrase, lower-cased header map)."""
    lines = head.split(b"\r\n")
    if not lines:
        raise MeasureError("empty HTTP response head")
    status_line = lines[0].decode("latin-1", "replace")
    parts = status_line.split(None, 2)
    if len(parts) < 2 or not parts[0].startswith("HTTP/"):
        raise MeasureError(f"malformed HTTP status line: {status_line!r}")
    try:
        status = int(parts[1])
    except ValueError:
        raise MeasureError(f"malformed HTTP status code: {parts[1]!r}") from None
    reason = parts[2] if len(parts) > 2 else ""
    headers = {}
    for raw in lines[1:]:
        if not raw:
            continue
        if b":" not in raw:
            raise MeasureError("malformed HTTP header line")
        name, value = raw.split(b":", 1)
        key = name.strip().lower().decode("latin-1", "replace")
        val = value.strip().decode("latin-1", "replace")
        headers.setdefault(key, []).append(val)
    return status, reason, headers


def choose_framing(headers):
    """Return (mode, content_length); mode is 'chunked', 'length' or 'eof'."""
    te = ",".join(headers.get("transfer-encoding", []))
    tokens = [token.strip().lower() for token in te.split(",") if token.strip()]
    if "chunked" in tokens:
        return "chunked", None
    if "content-length" in headers:
        values = {value.strip() for value in headers["content-length"]}
        if len(values) != 1:
            raise MeasureError("conflicting Content-Length headers")
        text = values.pop()
        try:
            length = int(text)
        except ValueError:
            raise MeasureError(f"malformed Content-Length: {text!r}") from None
        if length < 0:
            raise MeasureError(f"negative Content-Length: {length}")
        return "length", length
    return "eof", None


class BodyParser:
    """Incremental HTTP body decoder.

    `feed(buffer)` consumes as much of `buffer` as the current framing state
    allows and returns the number of payload bytes it removed.  It is called
    once per socket read (plus once for bytes already buffered with the
    response head), so one call corresponds to one timestamped read.
    """

    def __init__(self, mode: str, length) -> None:
        self.mode = mode
        self.state = "chunk-size" if mode == "chunked" else "payload"
        self.remaining = length
        self.chunk_remaining = 0
        # A zero-length Content-Length body is complete before any read.
        self.done = mode == "length" and length == 0

    def feed(self, buf: bytearray) -> int:
        payload = 0
        while not self.done:
            if self.mode == "chunked":
                if self.state == "chunk-size":
                    idx = buf.find(b"\r\n")
                    if idx < 0:
                        if len(buf) > MAX_FRAMING_LINE:
                            raise MeasureError("chunk-size line is too long")
                        break
                    line = bytes(buf[:idx])
                    del buf[: idx + 2]
                    text = line.split(b";", 1)[0].strip()
                    if not text:
                        raise MeasureError("empty chunk-size line")
                    try:
                        size = int(text, 16)
                    except ValueError:
                        raise MeasureError(
                            f"malformed chunk size: {text!r}"
                        ) from None
                    if size < 0:
                        raise MeasureError(f"negative chunk size: {size}")
                    if size == 0:
                        self.state = "trailer"
                    else:
                        self.chunk_remaining = size
                        self.state = "data"
                elif self.state == "trailer":
                    idx = buf.find(b"\r\n")
                    if idx < 0:
                        if len(buf) > MAX_FRAMING_LINE:
                            raise MeasureError("chunked trailer line is too long")
                        break
                    line = bytes(buf[:idx])
                    del buf[: idx + 2]
                    if not line:
                        self.done = True
                elif self.state == "data":
                    if not buf:
                        break
                    take = min(self.chunk_remaining, len(buf))
                    del buf[:take]
                    payload += take
                    self.chunk_remaining -= take
                    if self.chunk_remaining == 0:
                        self.state = "data-crlf"
                elif self.state == "data-crlf":
                    if len(buf) < 2:
                        break
                    if bytes(buf[:2]) != b"\r\n":
                        raise MeasureError(
                            "malformed chunked body: missing CRLF after chunk data"
                        )
                    del buf[:2]
                    self.state = "chunk-size"
                else:  # pragma: no cover - defensive
                    raise MeasureError(f"internal chunk parser state {self.state!r}")
            elif self.mode == "length":
                if self.remaining == 0:
                    self.done = True
                    break
                if not buf:
                    break
                take = min(self.remaining, len(buf))
                del buf[:take]
                payload += take
                self.remaining -= take
                if self.remaining == 0:
                    self.done = True
            else:  # read to EOF
                if not buf:
                    break
                payload += len(buf)
                buf.clear()
        return payload


def prepare_url(raw: str, profile: str):
    """Return (url with profile parameter, profile value actually used)."""
    parts = urlsplit(raw)
    if parts.scheme != "http":
        raise UsageError(
            "only http:// URLs are supported (got "
            f"{parts.scheme or 'no scheme'}); use the plain server URL"
        )
    try:
        host = parts.hostname
        port = parts.port or 80
    except ValueError as exc:
        raise UsageError(f"invalid URL authority: {exc}") from None
    if not host:
        raise UsageError("URL has no host")
    pairs = [pair for pair in parts.query.split("&") if pair]
    existing = None
    for pair in pairs:
        key, _, value = pair.partition("=")
        if key == "profile":
            existing = value
    if existing is None:
        pairs.append("profile=" + quote(profile, safe=""))
        used = profile
    else:
        used = existing
        if existing != profile:
            print(
                "measure_stream: note: URL already sets "
                f"profile={existing}; --profile={profile} not applied",
                file=sys.stderr,
            )
    query = "&".join(pairs)
    path = parts.path or "/"
    url = urlunsplit(("http", parts.netloc, path, query, ""))
    return url, used, host, port


def read_error_body(sock: socket.socket, leftover: bytes, limit: int = 512) -> str:
    data = bytearray(leftover[:limit])
    try:
        sock.settimeout(0.5)
        while len(data) < limit:
            chunk = sock.recv(limit - len(data))
            if not chunk:
                break
            data.extend(chunk)
    except (socket.timeout, OSError):
        pass
    return bytes(data).decode("utf-8", "replace").strip()


def percentile_ms(sorted_gaps, fraction: float) -> int:
    if not sorted_gaps:
        return 0
    index = math.ceil(fraction * len(sorted_gaps)) - 1
    index = min(max(index, 0), len(sorted_gaps) - 1)
    return int(round(sorted_gaps[index] * 1000.0))


def measure(args) -> int:
    url, profile, host, port = prepare_url(args.url, args.profile)
    parts = urlsplit(url)
    path_query = parts.path + ("?" + parts.query if parts.query else "")
    try:
        request_target = path_query.encode("ascii")
    except UnicodeEncodeError:
        raise UsageError("URL path/query must be ASCII") from None

    host_header = host if ":" not in host else f"[{host}]"
    if port != 80:
        host_header += f":{port}"
    try:
        host_header_bytes = host_header.encode("latin-1")
    except UnicodeEncodeError:
        raise UsageError("URL host must be ASCII (use an IDNA/punycode name)") from None

    request = (
        b"GET " + request_target + b" HTTP/1.1\r\n"
        b"Host: " + host_header_bytes + b"\r\n"
        b"User-Agent: xit-measure_stream/1\r\n"
        b"Accept: */*\r\n"
        b"Connection: close\r\n"
        b"\r\n"
    )

    start = time.perf_counter()
    try:
        sock = socket.create_connection((host, port), timeout=CONNECT_SECONDS)
    except OSError as exc:
        raise MeasureError(f"connect to {host}:{port} failed: {exc}") from None

    with sock:
        sock.settimeout(STALL_SECONDS)
        try:
            sock.sendall(request)
        except OSError as exc:
            raise MeasureError(f"socket write failed: {exc}") from None

        head, leftover = read_head(sock)
        status, reason, headers = parse_response_head(head)
        if status != 200:
            body = read_error_body(sock, leftover)
            raise HttpStatusError(status, reason, body)

        mode, length = choose_framing(headers)
        parser = BodyParser(mode, length)
        buf = bytearray(leftover)

        events = []  # (perf_counter timestamp, payload bytes) per payload read
        gaps = []  # seconds between consecutive payload reads
        total = 0
        limit = args.bytes
        deadline = start + args.seconds if args.seconds is not None else None

        def record(count: int, now: float) -> None:
            nonlocal total
            if count <= 0:
                return
            if limit is not None:
                count = min(count, limit - total)
            if count <= 0:
                return
            if events:
                gaps.append(now - events[-1][0])
            events.append((now, count))
            total += count

        while True:
            if limit is not None and total >= limit:
                break
            if deadline is not None and time.perf_counter() >= deadline:
                break

            if parser.done:
                break
            if buf:
                count = parser.feed(buf)
                record(count, time.perf_counter())
                if parser.done:
                    break
                # The buffered bytes may have satisfied the stop condition;
                # do not block in recv() after the measurement window closed.
                if limit is not None and total >= limit:
                    break
                if deadline is not None and time.perf_counter() >= deadline:
                    break

            data = recv_bytes(sock)
            now = time.perf_counter()
            if not data:
                if mode == "chunked" and not parser.done:
                    raise MeasureError(
                        "stream ended before the terminating chunk "
                        "(truncated chunked body)"
                    )
                if mode == "length" and parser.remaining > 0:
                    raise MeasureError(
                        "stream ended with "
                        f"{parser.remaining} Content-Length bytes missing"
                    )
                break
            buf.extend(data)
            count = parser.feed(buf)
            record(count, now)
            if parser.done:
                break

        elapsed = max(time.perf_counter() - start, 1e-9)

    if total == 0:
        print(
            "measure_stream: warning: the stream ended without payload bytes",
            file=sys.stderr,
        )

    mbps = total / 1e6 / elapsed
    gaps.sort()
    print(
        f"profile={profile} seconds={int(round(elapsed))} bytes={total} "
        f"MBps={mbps:.3f} gaps_ms p50={percentile_ms(gaps, 0.50)} "
        f"p99={percentile_ms(gaps, 0.99)} "
        f"max={percentile_ms(gaps, 1.0)}"
    )
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="measure_stream.py",
        description=(
            "S16/H5 stream measurement: payload goodput and inter-read gap "
            "distribution over one HTTP response."
        ),
        epilog=(
            "A stalled stream (more than 2 s without bytes) or a non-200 "
            "status exits non-zero. Exit codes: 0 success, 2 usage, "
            "3 non-200 HTTP, 4 network/stall/truncation."
        ),
    )
    parser.add_argument(
        "--url",
        required=True,
        help="stream URL, e.g. http://127.0.0.1:8077/stream.ts",
    )
    stop = parser.add_mutually_exclusive_group()
    stop.add_argument(
        "--seconds",
        type=float,
        metavar="N",
        help="measure for N seconds (default 10 when --bytes is absent)",
    )
    stop.add_argument(
        "--bytes",
        type=int,
        metavar="N",
        help="stop after exactly N payload bytes",
    )
    parser.add_argument(
        "--profile",
        default="full",
        metavar="P",
        help=(
            "profile query value to request (default full); not applied when "
            "the URL already carries profile="
        ),
    )
    return parser


def main(argv=None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.seconds is not None and args.seconds <= 0:
        parser.error("--seconds must be positive")
    if args.bytes is not None and args.bytes <= 0:
        parser.error("--bytes must be positive")
    if args.seconds is None and args.bytes is None:
        args.seconds = 10.0
    if not args.profile:
        parser.error("--profile must not be empty")
    try:
        return measure(args)
    except HttpStatusError as exc:
        print(f"measure_stream: error: {exc}", file=sys.stderr)
        return exc.exit_code
    except MeasureError as exc:
        print(f"measure_stream: error: {exc}", file=sys.stderr)
        return exc.exit_code


if __name__ == "__main__":
    sys.exit(main())
