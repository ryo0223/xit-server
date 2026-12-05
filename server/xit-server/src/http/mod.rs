//! The hand-written HTTP/1.1 layer: listener, connection thread, request parser.
//!
//! The subset is deliberate (`PLAN-STEP2.md` section 5.3): GET, POST and HEAD,
//! an origin-form target with query parameters, `Connection: close` after every
//! response, a 2 KiB request-line limit, an 8 KiB header-block limit and no
//! request body. `/stream.ts` is the one long response: the connection thread
//! hands it to the chunked writer in `response` after registering the client
//! with the streaming hub.

pub(crate) mod response;

use crate::api::{self, Api, ApiError, ApiReply};
use std::io::{self, Read, Write};
use std::net::{Shutdown, SocketAddr, TcpListener, TcpStream};
use std::panic::{self, AssertUnwindSafe};
use std::time::{Duration, Instant};

/// Largest accepted request line (`PLAN-STEP2.md` section 5.3).
const MAX_REQUEST_LINE: usize = 2 * 1024;
/// Largest accepted header block.
const MAX_HEADER_BLOCK: usize = 8 * 1024;
/// Hard cap on the request line plus headers.
const MAX_HEAD_BYTES: usize = MAX_REQUEST_LINE + MAX_HEADER_BLOCK + 4;
/// The largest request body the one body-accepting route reads. A settings
/// document is a few dozen bytes; this is generous without becoming a buffer
/// the connection thread can be made to hold for long.
const MAX_BODY_BYTES: usize = 4 * 1024;
/// Hard cap on bytes read before a request must be complete (drain bound).
const MAX_REQUEST_BYTES: usize = MAX_HEAD_BYTES + MAX_BODY_BYTES;
/// Per-connection read timeout: a silent client must not pin a thread.
const READ_TIMEOUT: Duration = Duration::from_secs(10);
/// Per-connection write timeout.
const WRITE_TIMEOUT: Duration = Duration::from_secs(30);
/// How long the graceful close waits for the client's half-close.
const DRAIN_TIMEOUT: Duration = Duration::from_millis(100);

/// The method of one request. Methods outside the supported set are `Other`.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) enum Method {
    Get,
    Post,
    Head,
    /// [EPG] `DELETE /api/recordings?id=`.
    Delete,
    Other,
}

impl Method {
    /// The name the debug-level request line uses (`BRIEF-M3-LOG.md` item 3).
    ///
    /// `Other` is a method outside the supported set: the parser keeps no raw
    /// token for it, so the line says so rather than inventing one.
    pub(crate) fn as_str(self) -> &'static str {
        match self {
            Method::Get => "GET",
            Method::Post => "POST",
            Method::Head => "HEAD",
            Method::Delete => "DELETE",
            Method::Other => "OTHER",
        }
    }
}

/// One parsed request. `body` is non-empty only for the one route that accepts
/// a body (`POST /api/settings`); every other route refuses it in `serve`.
pub(crate) struct Request {
    pub(crate) method: Method,
    pub(crate) path: String,
    pub(crate) query: Option<String>,
    pub(crate) body: Vec<u8>,
    /// [EPG] The `Range` header, verbatim, for `/recordings/...` playback.
    pub(crate) range: Option<String>,
}

/// The request line and headers, before the body is read.
struct RequestHead {
    method: Method,
    path: String,
    query: Option<String>,
    content_length: usize,
    range: Option<String>,
}

enum ReadFailure {
    TooLarge,
    BodyTooLarge,
    Malformed(&'static str),
    Io,
}

/// Binds the listener and makes it non-blocking, so the accept loop in `main`
/// can poll the shutdown flag (`PLAN-STEP2.md` section 7.4).
pub(crate) fn bind(address: SocketAddr) -> io::Result<TcpListener> {
    let listener = TcpListener::bind(address)?;
    listener.set_nonblocking(true)?;
    Ok(listener)
}

/// Answers one connection, containing any panic to this socket only.
pub(crate) fn handle_connection(mut stream: TcpStream, api: &Api) {
    let _ = stream.set_nonblocking(false);
    let _ = stream.set_read_timeout(Some(READ_TIMEOUT));
    let _ = stream.set_write_timeout(Some(WRITE_TIMEOUT));
    let result = panic::catch_unwind(AssertUnwindSafe(|| serve(&mut stream, api)));
    if result.is_err() {
        api.log
            .error("a connection handler panicked; answering 500");
        let error = ApiError::server(500, "internal", "the request handler panicked");
        let _ = response::write_reply(&mut stream, ApiReply::Error(error), false);
    }
    close_gracefully(&mut stream);
}

/// Answers a connection refused because `max_clients` are already busy.
pub(crate) fn respond_busy(mut stream: TcpStream) {
    // Same first step as handle_connection: the listener is non-blocking,
    // and on platforms where an accepted socket inherits that, a bare
    // write could return WouldBlock (GLM review of M3, finding http-1).
    let _ = stream.set_nonblocking(false);
    let _ = stream.set_write_timeout(Some(WRITE_TIMEOUT));
    let error = ApiError::server(503, "busy", "too many concurrent connections");
    let _ = response::write_reply(&mut stream, ApiReply::Error(error), false);
    close_gracefully(&mut stream);
}

/// Half-closes and drains, so `Connection: close` cannot turn unread request
/// bytes into a TCP reset that discards the response the client is reading.
fn close_gracefully(stream: &mut TcpStream) {
    let _ = stream.flush();
    let _ = stream.shutdown(Shutdown::Write);
    let _ = stream.set_read_timeout(Some(DRAIN_TIMEOUT));
    let mut buffer = [0u8; 512];
    let mut drained = 0usize;
    while drained < MAX_REQUEST_BYTES {
        match stream.read(&mut buffer) {
            Ok(0) => return,
            Ok(read) => drained += read,
            Err(_) => return,
        }
    }
}

fn serve(stream: &mut TcpStream, api: &Api) -> io::Result<()> {
    let started = Instant::now();
    let peer = peer_text(stream);
    let request = match read_request(stream) {
        Ok(request) => request,
        Err(ReadFailure::TooLarge) => {
            return write_error(stream, 431, "header_too_large", "request too large");
        }
        Err(ReadFailure::BodyTooLarge) => {
            return write_error(stream, 413, "payload_too_large", "request body too large");
        }
        Err(ReadFailure::Malformed(message)) => {
            return write_error(stream, 400, "bad_request", message);
        }
        Err(ReadFailure::Io) => return Ok(()),
    };
    let head_only = request.method == Method::Head;
    // One route reads a body: the settings POST. Everything else keeps the
    // historical refusal, so a body can never reach a handler that did not ask
    // for one.
    let body_allowed = request.method == Method::Post
        && (request.path == "/api/settings"
            || request.path == "/api/recordings"
            || request.path == "/api/recordings/push/start"
            || request.path == "/api/recordings/push/finish"
            || (request.path.starts_with("/api/recordings/")
                && request.path.ends_with("/retry")));
    if !request.body.is_empty() && !body_allowed {
        let error = ApiError::server(400, "bad_request", "no request body is accepted");
        let status = error.http_status;
        let written = response::write_reply(stream, ApiReply::Error(error), head_only);
        log_request(api, &peer, &request, status, started);
        return written;
    }
    let reply = api::route(&request, api);
    let (status, written) = match reply {
        // The stream is a decision, not a body: the chunked writer registers
        // the client — carrying the profile decision, so the hub filters this
        // client's deliveries — and writes the pinned `PLAN-STEP2.md` section
        // 5.4 response, or the 409 it answers instead, which is also the status
        // the request log must carry.
        ApiReply::Stream(filter) => {
            response::write_stream(stream, &api.hub, api.read_chunk, filter)
        }
        reply => {
            let status = reply.status();
            (status, response::write_reply(stream, reply, head_only))
        }
    };
    log_request(api, &peer, &request, status, started);
    written
}

/// The connection's peer as `ip:port`, or `unknown` if the socket cannot say.
fn peer_text(stream: &TcpStream) -> String {
    match stream.peer_addr() {
        Ok(peer) => peer.to_string(),
        Err(_) => "unknown".to_string(),
    }
}

/// The debug-level request line, after the response was written.
///
/// The path is the route only: query parameters appear in the actor's job
/// lines (`BRIEF-M3-LOG.md` item 3).
fn log_request(api: &Api, peer: &str, request: &Request, status: u16, started: Instant) {
    api.log.debug(&format!(
        "request peer={peer} method={} path={} status={status} elapsed_ms={}",
        request.method.as_str(),
        request.path,
        started.elapsed().as_millis()
    ));
    // [INVESTIGATE] The control requests that change the tuner/stream are rare
    // and are exactly the ones an incident has to attribute ("who asked for the
    // stop at 04:46:44?"). Log them at info with the peer and query. The debug
    // line above stays the complete request trace; this one survives the
    // default log level.
    if request.method == Method::Post
        && matches!(
            request.path.as_str(),
            "/api/stream" | "/api/tune" | "/api/init"
        )
    {
        api.log.info(&format!(
            "request peer={peer} path={} query={} status={status}",
            request.path,
            request.query.as_deref().unwrap_or("")
        ));
    }
}

fn write_error(
    stream: &mut TcpStream,
    status: u16,
    code: &'static str,
    message: &'static str,
) -> io::Result<()> {
    let error = ApiError::server(status, code, message);
    response::write_reply(stream, ApiReply::Error(error), false)
}

fn read_request(stream: &mut TcpStream) -> Result<Request, ReadFailure> {
    let mut buffer = Vec::with_capacity(MAX_REQUEST_BYTES);
    let mut chunk = [0u8; 1024];
    let head_end = loop {
        if let Some(end) = header_end(&buffer) {
            break end;
        }
        if buffer.len() >= MAX_HEAD_BYTES {
            return Err(ReadFailure::TooLarge);
        }
        let read = match stream.read(&mut chunk) {
            Ok(read) => read,
            // A signal interrupting the read is not a failure of the request.
            Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
            Err(_) => return Err(ReadFailure::Io),
        };
        if read == 0 {
            return Err(ReadFailure::Malformed("incomplete request"));
        }
        buffer.extend_from_slice(&chunk[..read]);
    };
    let head = parse_request(&buffer[..head_end])?;
    if head.content_length > MAX_BODY_BYTES {
        return Err(ReadFailure::BodyTooLarge);
    }
    let total = head_end + head.content_length;
    while buffer.len() < total {
        let read = match stream.read(&mut chunk) {
            Ok(read) => read,
            Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
            Err(_) => return Err(ReadFailure::Io),
        };
        if read == 0 {
            return Err(ReadFailure::Malformed("incomplete request body"));
        }
        buffer.extend_from_slice(&chunk[..read]);
    }
    Ok(Request {
        method: head.method,
        path: head.path,
        query: head.query,
        body: buffer[head_end..total].to_vec(),
        range: head.range,
    })
}

fn parse_request(head: &[u8]) -> Result<RequestHead, ReadFailure> {
    let text = match std::str::from_utf8(head) {
        Ok(text) => text,
        Err(_) => return Err(ReadFailure::Malformed("the request is not UTF-8")),
    };
    let line_end = match text.find('\n') {
        Some(end) => end + 1,
        None => return Err(ReadFailure::Malformed("the request line is not terminated")),
    };
    let request_line = text[..line_end]
        .trim_end_matches('\n')
        .trim_end_matches('\r');
    if request_line.len() > MAX_REQUEST_LINE {
        return Err(ReadFailure::TooLarge);
    }
    if text.len() - line_end > MAX_HEADER_BLOCK {
        return Err(ReadFailure::TooLarge);
    }
    let mut parts = request_line.split(' ');
    let method = parts.next().unwrap_or("");
    let target = parts.next().unwrap_or("");
    let version = parts.next().unwrap_or("");
    if method.is_empty() || target.is_empty() || !version.starts_with("HTTP/1.") {
        return Err(ReadFailure::Malformed("the request line is malformed"));
    }
    if parts.next().is_some() {
        return Err(ReadFailure::Malformed(
            "the request target contains a space",
        ));
    }
    let method = match method {
        "GET" => Method::Get,
        "POST" => Method::Post,
        "HEAD" => Method::Head,
        "DELETE" => Method::Delete,
        _ => Method::Other,
    };
    if !target.starts_with('/') {
        return Err(ReadFailure::Malformed(
            "the target is not an origin-form path",
        ));
    }
    let (path, query) = match target.split_once('?') {
        Some((path, query)) => (path.to_string(), Some(query.to_string())),
        None => (target.to_string(), None),
    };
    let mut content_length = 0usize;
    let mut range = None;
    for line in text[line_end..].split('\n') {
        let line = line.trim_end_matches('\r');
        if line.is_empty() {
            continue;
        }
        let (name, value) = match line.split_once(':') {
            Some(header) => header,
            None => return Err(ReadFailure::Malformed("a header line has no colon")),
        };
        let name = name.trim();
        let value = value.trim();
        if name.is_empty() {
            return Err(ReadFailure::Malformed("a header line has no name"));
        }
        if name.eq_ignore_ascii_case("range") {
            range = Some(value.to_string());
            continue;
        }
        if name.eq_ignore_ascii_case("content-length") {
            content_length = match value.parse::<usize>() {
                Ok(length) => length,
                Err(_) => {
                    return Err(ReadFailure::Malformed("Content-Length is not a number"));
                }
            };
        } else if name.eq_ignore_ascii_case("transfer-encoding") {
            return Err(ReadFailure::Malformed("Transfer-Encoding is not supported"));
        }
    }
    Ok(RequestHead {
        method,
        path,
        query,
        content_length,
        range,
    })
}

/// Returns the first index of `needle` in `buffer`.
fn find_window(buffer: &[u8], needle: &[u8]) -> Option<usize> {
    buffer
        .windows(needle.len())
        .position(|window| window == needle)
}

/// Returns the index just past the blank line that ends the header block.
fn header_end(buffer: &[u8]) -> Option<usize> {
    let crlf = find_window(buffer, b"\r\n\r\n");
    let lf = find_window(buffer, b"\n\n");
    match (crlf, lf) {
        (Some(crlf), Some(lf)) => Some(if crlf + 4 <= lf + 2 { crlf + 4 } else { lf + 2 }),
        (Some(crlf), None) => Some(crlf + 4),
        (None, Some(lf)) => Some(lf + 2),
        (None, None) => None,
    }
}
