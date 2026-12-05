#!/usr/bin/env python3
"""serve8099.py -- same-origin host for the WASM2 live player.

The page is a viewer only.  This server:

  * serves the static player files from this directory (index.html, app.js,
    worker.js, mpegts.js, vendor/..., demo.ts, ...);
  * proxies GET /stream.ts to the watch server as a chunked stream, copying
    bytes as they arrive (no whole-response buffering, no caching, any number
    of concurrent clients);
  * proxies GET /api/status, /api/live, /api/scan, /api/guide and
    /api/recordings so the page can show the current station, the programme
    title, the 番組表 grid and the recording list;
  * proxies POST/DELETE /api/recordings (reserve/cancel) and streams
    /recordings/<id>.ts|.mp4 for playback;
  * when --library-upstream HOST:PORT (or WASM2_LIBRARY_UPSTREAM) is set,
    proxies GET/HEAD /api/library/recordings, DELETE /api/library/recordings?id=,
    POST /api/library/recordings/<id>/retry, and serves GET /api/library/info
    (never proxying MP4 bytes);
  * answers everything else with 404.

It never calls a control endpoint (no tune/scan/stream start-stop), never
retunes the tuner, and cannot write to the watch server.

Defaults: bind 0.0.0.0:8099, upstream 127.0.0.1:8077, root = this directory.
Overrides: WASM2_BIND / WASM2_UPSTREAM / WASM2_LIBRARY_UPSTREAM / WASM2_ROOT
environment variables, or --bind / --upstream / --library-upstream / --root.
Example for a non-default test instance:

    python3 serve8099.py --bind 127.0.0.1:18099 \
        --upstream 172.19.0.1:8077
"""

import argparse
import http.client
import json
import os
import re
import ssl
import posixpath
import socket
import sys
import threading
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))

# 64 KiB is large enough to keep the syscall count low at 30 Mbit/s and small
# enough that a client sees the first picture without waiting for a big block.
STREAM_CHUNK = 64 * 1024
STATIC_CHUNK = 256 * 1024
API_BODY_LIMIT = 4 * 1024 * 1024
CONNECT_TIMEOUT = 5.0
STREAM_READ_TIMEOUT = 20.0
API_TIMEOUT = 10.0

MIME = {
    ".html": "text/html; charset=utf-8",
    ".htm": "text/html; charset=utf-8",
    ".js": "text/javascript; charset=utf-8",
    ".mjs": "text/javascript; charset=utf-8",
    ".css": "text/css; charset=utf-8",
    ".json": "application/json; charset=utf-8",
    ".wasm": "application/wasm",
    ".ts": "video/mp2t",
    ".png": "image/png",
    ".webmanifest": "application/manifest+json; charset=utf-8",
    ".jpg": "image/jpeg",
    ".svg": "image/svg+xml",
    ".md": "text/plain; charset=utf-8",
    ".txt": "text/plain; charset=utf-8",
}


def parse_hostport(text, default_port):
    text = text.strip()
    if text.startswith("["):
        host, _, rest = text[1:].partition("]")
        port = rest[1:] if rest.startswith(":") else ""
    elif ":" in text:
        host, _, port = text.rpartition(":")
    else:
        host, port = text, ""
    return host, int(port) if port else default_port


class Config:
    def __init__(self, bind, upstream, root, coop_coep=False, default_page="/index.html",
                 captions_upstream="127.0.0.1:18090", library_upstream=""):
        self.bind_host, self.bind_port = parse_hostport(bind, 8099)
        self.up_host, self.up_port = parse_hostport(upstream, 8077)
        self.cap_host, self.cap_port = parse_hostport(captions_upstream, 18090)
        lib = (library_upstream or "").strip()
        if lib:
            self.lib_host, self.lib_port = parse_hostport(lib, 8077)
            self.lib_play_base = "http://%s:%d" % (self.lib_host, self.lib_port)
        else:
            self.lib_host = None
            self.lib_port = 0
            self.lib_play_base = ""
        self.root = os.path.realpath(root)
        self.coop_coep = coop_coep
        self.default_page = default_page


LIB_ID_RE = re.compile(r"^[A-Za-z0-9._-]{1,120}$")


def valid_library_id(rec_id):
    return bool(rec_id and rec_id not in (".", "..") and LIB_ID_RE.match(rec_id))


CFG = None
CLIENTS_LOCK = threading.Lock()
CLIENTS = 0


def log(msg):
    sys.stderr.write("%s %s\n" % (time.strftime("%H:%M:%S"), msg))
    sys.stderr.flush()


# ----------------------------------------------------------- TS stream trimmer
NULL_PID = 0x1FFF
DATA_STREAM_TYPES = frozenset((0x0A, 0x0B, 0x0C, 0x0D))
KEEP_STREAM_TYPES = frozenset((0x01, 0x02, 0x03, 0x04, 0x0F, 0x11, 0x1B, 0x24))
CAPTION_COMPONENT_IDS = frozenset((0x0007, 0x0008))
DATA_DESCRIPTOR_TAGS = frozenset((0x13, 0x14, 0x66))


class TsTrimmer:
    """Drop null packets (PID 8191) and PMT-announced data-broadcast PIDs."""

    def __init__(self):
        self.rem = bytearray()
        self.pmt_pids = set()
        self.sections = {}
        self.keep_pids = set()
        self.data_pids = set()
        self.drop_pids = {NULL_PID}
        self.raw_bytes = 0
        self.kept_bytes = 0
        self.packets_seen = 0
        self.logged_initial = False

    def _update_drop_set(self):
        new_drop = (self.data_pids - self.keep_pids) | {NULL_PID}
        if new_drop != self.drop_pids:
            self.drop_pids = new_drop
            if self.logged_initial:
                pct = 100.0 * (1.0 - self.kept_bytes / self.raw_bytes) if self.raw_bytes else 0.0
                log("stream: trim=1 updated drop_pids=%s (saved %.1f%% so far)" %
                    (sorted(self.drop_pids), pct))

    def _parse_pat(self, sec):
        if len(sec) < 12 or sec[0] != 0x00:
            return
        sec_len = ((sec[1] & 0x0F) << 8) | sec[2]
        end = min(len(sec), 3 + sec_len - 4)
        i = 8
        while i + 4 <= end:
            prog_num = (sec[i] << 8) | sec[i + 1]
            pid = ((sec[i + 2] & 0x1F) << 8) | sec[i + 3]
            if prog_num != 0 and pid not in self.pmt_pids:
                self.pmt_pids.add(pid)
            i += 4

    def _parse_pmt(self, sec):
        if len(sec) < 16 or sec[0] != 0x02:
            return
        sec_len = ((sec[1] & 0x0F) << 8) | sec[2]
        end = min(len(sec), 3 + sec_len - 4)
        prog_info_len = ((sec[10] & 0x0F) << 8) | sec[11]
        pos = 12 + prog_info_len
        while pos + 5 <= end:
            stype = sec[pos]
            elem_pid = ((sec[pos + 1] & 0x1F) << 8) | sec[pos + 2]
            es_info_len = ((sec[pos + 3] & 0x0F) << 8) | sec[pos + 4]
            d_pos = pos + 5
            d_end = min(d_pos + es_info_len, end)
            if stype in KEEP_STREAM_TYPES:
                self.keep_pids.add(elem_pid)
            elif stype in DATA_STREAM_TYPES:
                self.data_pids.add(elem_pid)
            elif stype in (0x05, 0x06):
                while d_pos + 2 <= d_end:
                    tag = sec[d_pos]
                    dlen = sec[d_pos + 1]
                    payload_start = d_pos + 2
                    payload_end = min(payload_start + dlen, d_end)
                    if tag == 0xFD and payload_end - payload_start >= 2:
                        comp_id = (sec[payload_start] << 8) | sec[payload_start + 1]
                        if comp_id in CAPTION_COMPONENT_IDS:
                            self.keep_pids.add(elem_pid)
                        else:
                            self.data_pids.add(elem_pid)
                    elif tag in DATA_DESCRIPTOR_TAGS:
                        self.data_pids.add(elem_pid)
                    d_pos = payload_end
            pos = d_end
        self._update_drop_set()

    def _feed_psi(self, pid, pkt):
        afc = (pkt[3] >> 4) & 3
        if afc == 0 or afc == 2:
            return
        off = 4 if afc == 1 else 5 + pkt[4]
        if off >= 188:
            return
        pusi = (pkt[1] & 0x40) != 0
        if pusi:
            ptr = pkt[off]
            off += 1
            if off + ptr > 188:
                return
            if ptr > 0 and pid in self.sections:
                self.sections[pid].extend(pkt[off:off + ptr])
                self._try_parse_section(pid)
            self.sections[pid] = bytearray(pkt[off + ptr:])
        elif pid in self.sections:
            self.sections[pid].extend(pkt[off:])
        self._try_parse_section(pid)

    def _try_parse_section(self, pid):
        sec = self.sections.get(pid)
        if not sec or len(sec) < 3 or sec[0] == 0xFF:
            return
        sec_len = ((sec[1] & 0x0F) << 8) | sec[2]
        total = 3 + sec_len
        if len(sec) < total:
            return
        if pid == 0:
            self._parse_pat(sec[:total])
        elif pid in self.pmt_pids:
            self._parse_pmt(sec[:total])
        self.sections.pop(pid, None)

    def feed(self, data):
        if not data:
            return b""
        self.raw_bytes += len(data)
        self.rem.extend(data)
        out = bytearray()
        off = 0
        n = len(self.rem)
        while off + 188 <= n:
            if self.rem[off] != 0x47:
                found = -1
                for k in range(off + 1, n - 188 + 1):
                    if self.rem[k] == 0x47 and (k + 188 >= n or self.rem[k + 188] == 0x47):
                        found = k
                        break
                if found < 0:
                    off = n
                    break
                off = found
                continue
            pkt = self.rem[off:off + 188]
            pid = ((pkt[1] & 0x1F) << 8) | pkt[2]
            self.packets_seen += 1
            if pid == 0 or pid in self.pmt_pids:
                self._feed_psi(pid, pkt)
            if pid not in self.drop_pids:
                out.extend(pkt)
            off += 188
        if off > 0:
            del self.rem[:off]
        self.kept_bytes += len(out)
        if not self.logged_initial and (len(self.drop_pids) > 1 or self.packets_seen >= 2000):
            self.logged_initial = True
            pct = 100.0 * (1.0 - self.kept_bytes / self.raw_bytes) if self.raw_bytes else 0.0
            log("stream: trim=1 drop_pids=%s (raw=%d B, kept=%d B, saved %.1f%%)" %
                (sorted(self.drop_pids), self.raw_bytes, self.kept_bytes, pct))
        return bytes(out)


def open_http(host, port, path, timeout, ua="wasm2-8099-proxy/1.0"):
    """Open one GET against an upstream HTTP server.  Returns (connection, response)."""
    conn = http.client.HTTPConnection(host, port, timeout=timeout)
    conn.connect()
    try:
        conn.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    except OSError:
        pass
    conn.request("GET", path, headers={
        "Host": "%s:%d" % (host, port),
        "Accept": "*/*",
        "Accept-Encoding": "identity",
        "User-Agent": ua,
        "Connection": "close",
    })
    return conn, conn.getresponse()


def open_upstream(path, timeout):
    """Open one GET against the watch server.  Returns (connection, response)."""
    return open_http(CFG.up_host, CFG.up_port, path, timeout)


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "wasm2-8099/1.0"
    timeout = 120

    # ---------------------------------------------------------------- helpers
    def _send_isolation_headers(self):
        if CFG.coop_coep:
            self.send_header("Cross-Origin-Opener-Policy", "same-origin")
            self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
            self.send_header("Cross-Origin-Resource-Policy", "same-origin")

    def _plain(self, code, text, extra=None):
        body = (text + "\n").encode("utf-8", "replace")
        self.send_response(code)
        self.send_header("Content-Type", "text/plain; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self._send_isolation_headers()
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        if self.command != "HEAD":
            try:
                self.wfile.write(body)
            except (BrokenPipeError, ConnectionResetError):
                pass

    def _not_found(self):
        self._plain(404, "404 not found")

    def _set_nodelay(self):
        try:
            self.connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except OSError:
            pass

    def log_message(self, fmt, *args):
        log("%s %s" % (self.address_string(), fmt % args))

    # ---------------------------------------------------------------- routing
    def do_GET(self):
        parsed = urllib.parse.urlsplit(self.path)
        path = parsed.path
        if path == "/stream.ts":
            qs = urllib.parse.parse_qs(parsed.query)
            trim = qs.get("trim", ["0"])[0] in ("1", "true", "yes")
            self._stream(trim=trim)
        elif path in ("/api/status", "/api/live", "/api/scan", "/api/guide",
                      "/api/recordings"):
            self._api(self.path)
        elif path == "/api/library/info":
            self._library_info()
        elif path == "/api/library/recordings":
            self._library_get()
        elif path.startswith("/api/library/"):
            if CFG.lib_host is None:
                self._send_json(404, {"error": "library_disabled"})
            else:
                self._not_found()
        elif path.startswith("/recordings/"):
            # [EPG] One recorded file (TS or MP4). Streamed, never buffered:
            # a saved programme can be gigabytes.
            self._file(self.path)
        elif path.startswith("/thumbs/"):
            rel = posixpath.normpath(urllib.parse.unquote(path))
            name = rel[len("/thumbs/"):] if rel.startswith("/thumbs/") else ""
            if name and "/" not in name and name not in (".", "..") and name.endswith(".jpg"):
                self._api(path)
            else:
                self._not_found()
        elif path == "/captions" or path.startswith("/captions/"):
            sub = path[len("/captions"):] or "/"
            sub_qs = "%s?%s" % (sub, parsed.query) if parsed.query else sub
            self._captions(sub_qs, stream_path=sub)
        else:
            self._static(path)

    def do_HEAD(self):
        parsed = urllib.parse.urlsplit(self.path)
        path = parsed.path
        if path == "/api/library/info":
            self._library_info()
        elif path == "/api/library/recordings":
            self._library_get()
        elif path.startswith("/api/library/"):
            if CFG.lib_host is None:
                self._send_json(404, {"error": "library_disabled"})
            else:
                self._not_found()
        elif (path in ("/stream.ts", "/api/status", "/api/live", "/api/scan",
                       "/api/guide", "/api/recordings", "/captions")
              or path.startswith(("/recordings/", "/thumbs/", "/captions/"))):
            self._not_found()
        else:
            self._static(path)

    def do_POST(self):
        parsed = urllib.parse.urlsplit(self.path)
        if parsed.path in ("/api/tune", "/api/stream", "/api/recordings"):
            self._proxy_post(self.path)
        elif (parsed.path.startswith("/api/library/recordings/")
              and parsed.path.endswith("/retry")):
            self._library_retry(parsed.path)
        else:
            self._not_found()

    def do_PUT(self):
        self._not_found()

    def do_DELETE(self):
        parsed = urllib.parse.urlsplit(self.path)
        if parsed.path == "/api/recordings":
            self._proxy_delete(self.path)
        elif parsed.path == "/api/library/recordings":
            self._library_delete(parsed.query)
        elif parsed.path.startswith("/api/library/"):
            if CFG.lib_host is None:
                self._send_json(404, {"error": "library_disabled"})
            else:
                self._not_found()
        else:
            self._not_found()

    def do_OPTIONS(self):
        self._not_found()

    # ------------------------------------------------------------------ files
    def _static(self, path):
        if path == "/" or path == "":
            path = CFG.default_page
        rel = urllib.parse.unquote(path)
        rel = posixpath.normpath(rel).lstrip("/")
        if not rel or rel == "." or rel.startswith("../"):
            self._not_found()
            return
        full = os.path.realpath(os.path.join(CFG.root, rel))
        if full != CFG.root and not full.startswith(CFG.root + os.sep):
            self._not_found()
            return
        if not os.path.isfile(full):
            self._not_found()
            return
        try:
            size = os.path.getsize(full)
            f = open(full, "rb")
        except OSError:
            self._not_found()
            return
        ext = os.path.splitext(full)[1].lower()
        ctype = MIME.get(ext, "application/octet-stream")
        try:
            self.send_response(200)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(size))
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            self._send_isolation_headers()
            self.end_headers()
            if self.command != "HEAD":
                while True:
                    block = f.read(STATIC_CHUNK)
                    if not block:
                        break
                    self.wfile.write(block)
        except (BrokenPipeError, ConnectionResetError):
            pass
        finally:
            f.close()

    # ------------------------------------------------------------- APIs
    def _api(self, path):
        try:
            conn, resp = open_upstream(path, API_TIMEOUT)
        except (OSError, http.client.HTTPException) as e:
            log("upstream %s failed: %s" % (path, e))
            self._plain(502, "502 upstream watch server unreachable")
            return
        try:
            body = resp.read(API_BODY_LIMIT)
            code = resp.status if 100 <= resp.status <= 599 else 502
            ctype = resp.getheader("Content-Type") or "application/json; charset=utf-8"
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            self._send_isolation_headers()
            self.end_headers()
            if self.command != "HEAD":
                self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except (OSError, http.client.HTTPException) as e:
            log("upstream %s body failed: %s" % (path, e))
        finally:
            conn.close()

    def _file(self, path):
        """[EPG] Forward one recorded file, copying the body as it arrives."""
        headers = {"Host": "%s:%d" % (CFG.up_host, CFG.up_port),
                   "Accept": "*/*", "Connection": "close"}
        if self.headers.get("Range"):
            headers["Range"] = self.headers.get("Range")
        conn = http.client.HTTPConnection(CFG.up_host, CFG.up_port,
                                          timeout=STREAM_READ_TIMEOUT)
        try:
            conn.connect()
            conn.request("GET", path, headers=headers)
            resp = conn.getresponse()
            code = resp.status if 100 <= resp.status <= 599 else 502
            ctype = resp.getheader("Content-Type") or "application/octet-stream"
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            for name in ("Content-Length", "Content-Range", "Accept-Ranges"):
                value = resp.getheader(name)
                if value:
                    self.send_header(name, value)
            self._send_isolation_headers()
            self.end_headers()
            if self.command != "HEAD":
                while True:
                    block = resp.read1(64 * 1024)
                    if not block:
                        break
                    self.wfile.write(block)
                    self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            pass
        except (OSError, http.client.HTTPException) as e:
            log("upstream file %s failed: %s" % (path, e))
            try:
                self._plain(502, "502 upstream watch server unreachable")
            except (BrokenPipeError, ConnectionResetError):
                pass
        finally:
            conn.close()

    def _proxy_delete(self, path):
        conn = http.client.HTTPConnection(CFG.up_host, CFG.up_port, timeout=API_TIMEOUT)
        try:
            conn.connect()
            conn.request("DELETE", path,
                         headers={"Host": "%s:%d" % (CFG.up_host, CFG.up_port),
                                  "Accept": "*/*", "Content-Length": "0",
                                  "Connection": "close"})
            resp = conn.getresponse()
            body = resp.read(API_BODY_LIMIT)
            code = resp.status if 100 <= resp.status <= 599 else 502
            ctype = resp.getheader("Content-Type") or "application/json; charset=utf-8"
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            self._send_isolation_headers()
            self.end_headers()
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except (OSError, http.client.HTTPException) as e:
            log("upstream DELETE %s failed: %s" % (path, e))
            self._plain(502, "502 upstream watch server unreachable")
        finally:
            conn.close()

    def _send_json(self, code, payload):
        body = json.dumps(payload, separators=(",", ":")).encode("utf-8")
        try:
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            self._send_isolation_headers()
            self.end_headers()
            if self.command != "HEAD":
                self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _library_info(self):
        if CFG.lib_host is None:
            self._send_json(200, {"enabled": False})
        else:
            self._send_json(200, {"enabled": True, "play_base": CFG.lib_play_base})

    def _library_get(self):
        if CFG.lib_host is None:
            self._send_json(404, {"error": "library_disabled"})
            return
        conn = http.client.HTTPConnection(CFG.lib_host, CFG.lib_port, timeout=API_TIMEOUT)
        try:
            conn.connect()
            conn.request("GET", "/api/recordings",
                         headers={"Host": "%s:%d" % (CFG.lib_host, CFG.lib_port),
                                  "Accept": "application/json", "Connection": "close"})
            resp = conn.getresponse()
            body = resp.read(API_BODY_LIMIT)
            code = resp.status if 100 <= resp.status <= 599 else 502
            ctype = resp.getheader("Content-Type") or "application/json; charset=utf-8"
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            self._send_isolation_headers()
            self.end_headers()
            if self.command != "HEAD":
                self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except (OSError, http.client.HTTPException) as e:
            log("library GET /api/recordings failed: %s" % e)
            self._send_json(502, {"error": "library_unreachable"})
        finally:
            conn.close()

    def _library_delete(self, query):
        if CFG.lib_host is None:
            self._send_json(404, {"error": "library_disabled"})
            return
        qs = urllib.parse.parse_qs(query, keep_blank_values=True)
        rec_id = (qs.get("id") or [""])[0]
        if not valid_library_id(rec_id):
            self._send_json(400, {"error": "invalid_id"})
            return
        conn = http.client.HTTPConnection(CFG.lib_host, CFG.lib_port, timeout=API_TIMEOUT)
        try:
            conn.connect()
            target = "/api/recordings?id=" + urllib.parse.quote(rec_id, safe="")
            conn.request("DELETE", target,
                         headers={"Host": "%s:%d" % (CFG.lib_host, CFG.lib_port),
                                  "Accept": "*/*", "Content-Length": "0",
                                  "Connection": "close"})
            resp = conn.getresponse()
            body = resp.read(API_BODY_LIMIT)
            code = resp.status if 100 <= resp.status <= 599 else 502
            ctype = resp.getheader("Content-Type") or "application/json; charset=utf-8"
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            self._send_isolation_headers()
            self.end_headers()
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except (OSError, http.client.HTTPException) as e:
            log("library DELETE %s failed: %s" % (rec_id, e))
            self._send_json(502, {"error": "library_unreachable"})
        finally:
            conn.close()

    def _library_retry(self, path):
        prefix = "/api/library/recordings/"
        suffix = "/retry"
        middle = path[len(prefix):len(path) - len(suffix)]
        if not middle or "/" in middle:
            self.close_connection = True
            self._send_json(400, {"error": "invalid_id"})
            return
        rec_id = urllib.parse.unquote(middle)
        if not valid_library_id(rec_id):
            self.close_connection = True
            self._send_json(400, {"error": "invalid_id"})
            return
        if CFG.lib_host is None:
            self.close_connection = True
            self._send_json(404, {"error": "library_disabled"})
            return
        try:
            clen = int(self.headers.get("Content-Length") or "0")
        except ValueError:
            clen = 0
        if clen < 0 or clen > API_BODY_LIMIT:
            self.close_connection = True
            self._plain(413, "413 payload too large")
            return
        req_body = self.rfile.read(clen) if clen > 0 else b""
        ctype_req = self.headers.get("Content-Type") or "application/json"
        conn = http.client.HTTPConnection(CFG.lib_host, CFG.lib_port, timeout=API_TIMEOUT)
        try:
            conn.connect()
            target = "/api/recordings/" + urllib.parse.quote(rec_id, safe="") + "/retry"
            conn.request("POST", target, body=req_body,
                         headers={"Host": "%s:%d" % (CFG.lib_host, CFG.lib_port),
                                  "Accept": "*/*",
                                  "Content-Type": ctype_req,
                                  "Content-Length": str(len(req_body)),
                                  "Connection": "close"})
            resp = conn.getresponse()
            body = resp.read(API_BODY_LIMIT)
            code = resp.status if 100 <= resp.status <= 599 else 502
            ctype = resp.getheader("Content-Type") or "application/json; charset=utf-8"
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            self._send_isolation_headers()
            self.end_headers()
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except (OSError, http.client.HTTPException) as e:
            log("library POST %s retry failed: %s" % (rec_id, e))
            self._send_json(502, {"error": "library_unreachable"})
        finally:
            conn.close()

    def _proxy_post(self, path):
        try:
            clen = int(self.headers.get("Content-Length") or "0")
        except ValueError:
            clen = 0
        if clen < 0 or clen > API_BODY_LIMIT:
            self._plain(413, "413 payload too large")
            return
        req_body = self.rfile.read(clen) if clen > 0 else b""
        hdrs = {
            "Host": "%s:%d" % (CFG.up_host, CFG.up_port),
            "Accept": "*/*",
            "Content-Length": str(len(req_body)),
            "Connection": "close",
        }
        if self.headers.get("Content-Type"):
            hdrs["Content-Type"] = self.headers.get("Content-Type")
        conn = http.client.HTTPConnection(CFG.up_host, CFG.up_port, timeout=API_TIMEOUT)
        try:
            conn.connect()
            conn.request("POST", path, body=req_body, headers=hdrs)
            resp = conn.getresponse()
            body = resp.read(API_BODY_LIMIT)
            code = resp.status if 100 <= resp.status <= 599 else 502
            ctype = resp.getheader("Content-Type") or "application/json; charset=utf-8"
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            self._send_isolation_headers()
            self.end_headers()
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except (OSError, http.client.HTTPException) as e:
            log("upstream POST %s failed: %s" % (path, e))
            self._plain(502, "502 upstream watch server unreachable")
        finally:
            conn.close()

    # ------------------------------------------------------------- Captions
    def _captions(self, subpath, stream_path):
        is_stream = stream_path in ("/events", "/cues.jsonl")
        timeout = 30.0 if is_stream else API_TIMEOUT
        try:
            conn, resp = open_http(CFG.cap_host, CFG.cap_port, subpath, timeout)
        except (OSError, http.client.HTTPException) as e:
            log("captions %s failed: %s" % (subpath, e))
            self._plain(502, "502 captions sidecar unreachable")
            return
        try:
            if is_stream and resp.status == 200:
                self._set_nodelay()
                ctype = resp.getheader("Content-Type") or (
                    "text/event-stream; charset=utf-8"
                    if stream_path == "/events"
                    else "application/x-ndjson; charset=utf-8"
                )
                self.send_response(200)
                self.send_header("Content-Type", ctype)
                self.send_header("Cache-Control", "no-cache")
                self.send_header("X-Content-Type-Options", "nosniff")
                self.send_header("Transfer-Encoding", "chunked")
                self.send_header("Connection", "close")
                self._send_isolation_headers()
                self.end_headers()
                self.close_connection = True
                while True:
                    data = resp.read1(4096)
                    if not data:
                        break
                    self.wfile.write(b"%X\r\n" % len(data) + data + b"\r\n")
                    self.wfile.flush()
                self.wfile.write(b"0\r\n\r\n")
                self.wfile.flush()
            else:
                body = resp.read(API_BODY_LIMIT)
                code = resp.status if 100 <= resp.status <= 599 else 502
                ctype = resp.getheader("Content-Type") or "application/json; charset=utf-8"
                self.send_response(code)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Cache-Control", "no-store")
                self.send_header("X-Content-Type-Options", "nosniff")
                self._send_isolation_headers()
                self.end_headers()
                if self.command != "HEAD":
                    self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except (OSError, http.client.HTTPException) as e:
            log("captions %s failed: %s" % (subpath, e))
        finally:
            conn.close()

    # ----------------------------------------------------------- live stream
    def _stream(self, trim=False):
        global CLIENTS
        self._set_nodelay()
        try:
            conn, resp = open_upstream("/stream.ts", STREAM_READ_TIMEOUT)
        except (OSError, http.client.HTTPException) as e:
            log("stream: upstream connect failed: %s" % e)
            self._plain(502, "502 upstream watch server unreachable")
            return

        counted = False
        try:
            if resp.status != 200:
                # e.g. 409 stream_not_started, or 503 busy.  Pass it through
                # unchanged: the page must state the real reason.
                body = resp.read(64 * 1024)
                ctype = resp.getheader("Content-Type") or "text/plain; charset=utf-8"
                self.send_response(resp.status)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Cache-Control", "no-store")
                self._send_isolation_headers()
                self.end_headers()
                try:
                    self.wfile.write(body)
                except (BrokenPipeError, ConnectionResetError):
                    pass
                log("stream: upstream %d (%s), forwarded" % (resp.status, body[:120]))
                return

            ctype = resp.getheader("Content-Type") or "video/mp2t"
            self.send_response(200)
            self.send_header("Content-Type", ctype)
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("Connection", "close")
            self._send_isolation_headers()
            self.end_headers()
            # HTTP/1.1 + chunked, but the connection is not reused for a live
            # feed: one request, one stream, closed at the end.
            self.close_connection = True

            with CLIENTS_LOCK:
                CLIENTS += 1
                active = CLIENTS
                counted = True
            started = time.monotonic()
            total = 0
            trimmer = TsTrimmer() if trim else None
            log("stream: client start (%d active, trim=%d)" % (active, 1 if trim else 0))

            while True:
                data = resp.read1(STREAM_CHUNK)
                if not data:
                    break
                if trimmer is not None:
                    data = trimmer.feed(data)
                    if not data:
                        continue
                n = len(data)
                self.wfile.write(b"%X\r\n" % n + data + b"\r\n")
                total += n
            self.wfile.write(b"0\r\n\r\n")
            dt = time.monotonic() - started
            rate = (total / dt / 1000.0) if dt > 0 else 0.0
            if trimmer is not None:
                pct = 100.0 * (1.0 - trimmer.kept_bytes / trimmer.raw_bytes) if trimmer.raw_bytes else 0.0
                log("stream: client end trim=1 %.1f MB kept / %.1f MB raw (saved %.1f%%) in %.1fs (%.0f kB/s) drop_pids=%s" %
                    (trimmer.kept_bytes / 1e6, trimmer.raw_bytes / 1e6, pct, dt, rate, sorted(trimmer.drop_pids)))
            else:
                log("stream: client end %.1f MB in %.1fs (%.0f kB/s)" % (total / 1e6, dt, rate))
        except (BrokenPipeError, ConnectionResetError):
            if trim and 'trimmer' in locals() and trimmer is not None:
                pct = 100.0 * (1.0 - trimmer.kept_bytes / trimmer.raw_bytes) if trimmer.raw_bytes else 0.0
                log("stream: client disconnected (trim=1 kept %.1f MB / %.1f MB raw, saved %.1f%%, drop_pids=%s)" %
                    (trimmer.kept_bytes / 1e6, trimmer.raw_bytes / 1e6, pct, sorted(trimmer.drop_pids)))
            else:
                log("stream: client disconnected")
        except socket.timeout:
            log("stream: upstream read timeout")
        except (OSError, http.client.HTTPException) as e:
            log("stream: aborted: %s" % e)
        finally:
            if counted:
                with CLIENTS_LOCK:
                    CLIENTS -= 1
            conn.close()


def main():
    global CFG
    ap = argparse.ArgumentParser(description="WASM2 :8099 player + live proxy")
    ap.add_argument("--bind", default=os.environ.get("WASM2_BIND", "0.0.0.0:8099"))
    ap.add_argument("--upstream", default=os.environ.get("WASM2_UPSTREAM", "127.0.0.1:8077"))
    ap.add_argument("--captions-upstream",
                    default=os.environ.get("WASM2_CAPTIONS_UPSTREAM", "127.0.0.1:18090"))
    ap.add_argument("--root", default=os.environ.get("WASM2_ROOT", HERE))
    ap.add_argument("--coop-coep", action="store_true",
                    default=os.environ.get("WASM2_COOP_COEP", "") in ("1", "true", "yes"))
    ap.add_argument("--default-page", default=os.environ.get("WASM2_DEFAULT_PAGE", "/index.html"))
    ap.add_argument("--tls-cert", default=os.environ.get("WASM2_TLS_CERT", ""))
    ap.add_argument("--tls-key", default=os.environ.get("WASM2_TLS_KEY", ""))
    ap.add_argument("--library-upstream", default=os.environ.get("WASM2_LIBRARY_UPSTREAM", ""))
    args = ap.parse_args()

    CFG = Config(args.bind, args.upstream, args.root,
                 coop_coep=args.coop_coep, default_page=args.default_page,
                 captions_upstream=args.captions_upstream,
                 library_upstream=args.library_upstream)
    if not os.path.isdir(CFG.root):
        sys.exit("root is not a directory: %s" % CFG.root)

    class Server(ThreadingHTTPServer):
        daemon_threads = True
        allow_reuse_address = True
        request_queue_size = 64

    try:
        httpd = Server((CFG.bind_host, CFG.bind_port), Handler)
    except OSError as e:
        sys.exit("cannot bind %s:%s: %s" % (CFG.bind_host, CFG.bind_port, e))
    scheme = "http"
    if args.tls_cert:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(args.tls_cert, args.tls_key)
        httpd.socket = ctx.wrap_socket(httpd.socket, server_side=True)
        scheme = "https"
    log("WASM2 player on %s://%s:%d/  (root %s)" %
        (scheme, CFG.bind_host, httpd.server_port, CFG.root))
    log("proxying /stream.ts, /api/status, /api/live -> %s:%d" %
        (CFG.up_host, CFG.up_port))
    if CFG.lib_host is not None:
        log("proxying /api/library/* -> %s:%d" % (CFG.lib_host, CFG.lib_port))
    try:
        httpd.serve_forever(poll_interval=0.5)
    except KeyboardInterrupt:
        log("stopping")
    finally:
        httpd.server_close()


if __name__ == "__main__":
    main()
