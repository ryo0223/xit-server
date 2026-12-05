//! Response writers: status line, fixed headers, `Content-Length`, JSON bodies
//! and the M4 chunked stream writer.
//!
//! Every non-stream response is JSON, HTML or the playlist with a known length
//! and `Connection: close` (`PLAN-STEP2.md` section 5.3). `/stream.ts` is the one
//! chunked response: `PLAN-STEP2.md` section 5.4 fixes its headers, and the
//! writer below adds nothing to the payload — the bytes are whole TS packets as
//! the core emitted them, one HTTP chunk per delivery, never merged across waits
//! and never split except at the `read_chunk` bound (`BRIEF-STEP2-M4.md`).
//!
//! A `pids` client's payload arrives already filtered: the profile decision
//! travels from the route into the hub registration and the hub applies it per
//! delivered packet, so this writer still sees whole packets only and counts
//! exactly the post-filter bytes it handed to the socket
//! (`BRIEF-STEP2-M6.md` amendment A6.3).

use crate::api::{ApiError, ApiReply};
use crate::pids::PidSet;
use crate::stream::{ClientToken, Hub, Wait};
use std::io::{self, Write};
use std::net::TcpStream;

/// The one content type the JSON API emits.
const JSON: &str = "application/json; charset=utf-8";

/// Writes one reply, returning any socket error to the caller.
pub(crate) fn write_reply(
    stream: &mut TcpStream,
    reply: ApiReply,
    head_only: bool,
) -> io::Result<()> {
    match reply {
        ApiReply::Json { status, body } => {
            write_response(stream, status, JSON, body.as_bytes(), head_only, None)
        }
        ApiReply::Body {
            status,
            content_type,
            body,
        } => write_response(
            stream,
            status,
            content_type,
            body.as_bytes(),
            head_only,
            None,
        ),
        // [WATCHUI] One embedded asset (the vendored hls.js).
        ApiReply::Bytes {
            status,
            content_type,
            body,
        } => write_response(stream, status, content_type, body, head_only, None),
        ApiReply::Owned {
            status,
            content_type,
            body,
        } => write_response(stream, status, content_type, &body, head_only, None),
        // [EPG] One recorded file, streamed from its locator.
        ApiReply::File {
            status,
            content_type,
            path,
            start,
            length,
            total,
        } => write_file_reply(
            stream,
            status,
            content_type,
            &path,
            start,
            length,
            total,
            head_only,
        ),
        ApiReply::Error(error) => {
            let body = error.to_json();
            write_response(
                stream,
                error.http_status,
                JSON,
                body.as_bytes(),
                head_only,
                None,
            )
        }
        ApiReply::MethodNotAllowed { allow } => {
            let error = ApiError::server(405, "method_not_allowed", "method not allowed");
            let body = error.to_json();
            write_response(stream, 405, JSON, body.as_bytes(), head_only, Some(allow))
        }
        // The connection thread writes the stream reply through
        // `write_stream`, which needs the hub; a HEAD never reaches it either
        // (the route answers 405 on `/stream.ts`).
        ApiReply::Stream(_) => unreachable!("the stream reply is written by write_stream"),
    }
}

/// The pinned `/stream.ts` response head (`PLAN-STEP2.md` section 5.4).
const STREAM_HEAD: &str = concat!(
    "HTTP/1.1 200 OK\r\n",
    "Content-Type: video/mp2t\r\n",
    "Transfer-Encoding: chunked\r\n",
    "Cache-Control: no-store\r\n",
    "X-Content-Type-Options: nosniff\r\n",
    "Connection: close\r\n",
    "\r\n"
);

/// Writes the chunked `/stream.ts` response until the stream ends.
///
/// The client is registered *before* the status line is written, so a stop
/// between the route's check and this call is answered with 409
/// `stream_not_started` instead of a 200 that never carries bytes
/// (`BRIEF-STEP2-M4.md`, the writer pin). `filter` is the profile decision the
/// route made and becomes part of that registration (`BRIEF-STEP2-M6.md`
/// A6.3). Each wait produces at most one chunk, and the delivery counters are
/// incremented only for chunks the socket really accepted.
pub(crate) fn write_stream(
    stream: &mut TcpStream,
    hub: &Hub,
    read_chunk: usize,
    filter: Option<PidSet>,
) -> (u16, io::Result<()>) {
    let client = match hub.register(filter) {
        Ok(client) => client,
        Err(_) => {
            let error = ApiError::server(409, "stream_not_started", "the stream is not running");
            return (409, write_reply(stream, ApiReply::Error(error), false));
        }
    };
    // From here the client must leave the hub on every exit — including a
    // panic unwinding through this frame, which the connection thread's
    // `catch_unwind` would otherwise leak the registration past.
    let guard = UnregisterGuard { hub, token: client };
    let result = write_chunks(stream, hub, client, read_chunk);
    // The terminating chunk ends the response — but only after a clean loop:
    // on a failed chunk write the socket is broken and appending it could
    // corrupt the framing. The client leaves the hub after the chunk is on
    // the socket (the guard drops at the end of this function), so a
    // concurrent status never reports a client whose response is complete.
    let closed = if result.is_ok() {
        stream.write_all(b"0\r\n\r\n").and_then(|()| stream.flush())
    } else {
        Ok(())
    };
    drop(guard);
    (200, result.and(closed))
}

/// The chunk loop proper: head, then one chunk per dequeue until the end.
fn write_chunks(
    stream: &mut TcpStream,
    hub: &Hub,
    client: ClientToken,
    read_chunk: usize,
) -> io::Result<()> {
    stream.write_all(STREAM_HEAD.as_bytes())?;
    let mut buffer = vec![0u8; read_chunk];
    loop {
        match hub.wait_data(client, &mut buffer) {
            // Cannot happen with a read_chunk-sized buffer (the hub answers
            // End for a buffer under one packet); treat it as the end rather
            // than spin.
            Wait::Data(0) => return Ok(()),
            Wait::Data(read) => {
                write_chunk(stream, &buffer[..read])?;
                hub.record_delivered(read);
            }
            Wait::End => return Ok(()),
            // `write_stream` uses the untimed wait; a timeout cannot occur.
            Wait::Idle => return Ok(()),
        }
    }
}

/// Unregisters its client when dropped, on success, error and panic alike.
struct UnregisterGuard<'a> {
    hub: &'a Hub,
    token: ClientToken,
}

impl Drop for UnregisterGuard<'_> {
    fn drop(&mut self) {
        self.hub.unregister(self.token);
    }
}

/// Writes one HTTP chunk: size line, the packet bytes, CRLF.
fn write_chunk(stream: &mut TcpStream, body: &[u8]) -> io::Result<()> {
    let mut header = String::with_capacity(8);
    header.push_str(&format!("{:x}", body.len()));
    header.push_str("\r\n");
    stream.write_all(header.as_bytes())?;
    stream.write_all(body)?;
    stream.write_all(b"\r\n")
}

/// [EPG] Streams a byte window of one recorded file without buffering it.
#[allow(clippy::too_many_arguments)]
fn write_file_reply(
    stream: &mut TcpStream,
    status: u16,
    content_type: &str,
    path: &std::path::Path,
    start: u64,
    length: u64,
    total: u64,
    head_only: bool,
) -> io::Result<()> {
    use std::io::{Read as _, Seek as _, SeekFrom};

    let mut file = std::fs::File::open(path)?;
    if start != 0 {
        file.seek(SeekFrom::Start(start))?;
    }
    let end = start.saturating_add(length).saturating_sub(1);
    let mut head = String::with_capacity(320);
    head.push_str("HTTP/1.1 ");
    head.push_str(&status.to_string());
    head.push(' ');
    head.push_str(reason_phrase(status));
    head.push_str("\r\nContent-Type: ");
    head.push_str(content_type);
    head.push_str("\r\nCache-Control: no-store\r\nAccept-Ranges: bytes\r\n");
    head.push_str("Content-Length: ");
    head.push_str(&length.to_string());
    head.push('\r');
    head.push('\n');
    if status == 206 {
        head.push_str("Content-Range: bytes ");
        head.push_str(&start.to_string());
        head.push('-');
        head.push_str(&end.to_string());
        head.push('/');
        head.push_str(&total.to_string());
        head.push_str("\r\n");
    }
    head.push_str("Connection: close\r\n\r\n");
    stream.write_all(head.as_bytes())?;
    if head_only {
        return stream.flush();
    }
    let mut buffer = vec![0u8; 256 * 1024];
    let mut remaining = length;
    while remaining != 0 {
        let want = remaining.min(buffer.len() as u64) as usize;
        let read = file.read(&mut buffer[..want])?;
        if read == 0 {
            break;
        }
        stream.write_all(&buffer[..read])?;
        remaining -= read as u64;
    }
    stream.flush()
}

fn write_response(
    stream: &mut TcpStream,
    status: u16,
    content_type: &str,
    body: &[u8],
    head_only: bool,
    allow: Option<&str>,
) -> io::Result<()> {
    let mut head = String::with_capacity(256);
    head.push_str("HTTP/1.1 ");
    head.push_str(&status.to_string());
    head.push(' ');
    head.push_str(reason_phrase(status));
    head.push_str("\r\n");
    head.push_str("Content-Type: ");
    head.push_str(content_type);
    head.push_str("\r\n");
    head.push_str("Cache-Control: no-store\r\n");
    head.push_str("Content-Length: ");
    head.push_str(&body.len().to_string());
    head.push_str("\r\n");
    head.push_str("Connection: close\r\n");
    if let Some(allow) = allow {
        head.push_str("Allow: ");
        head.push_str(allow);
        head.push_str("\r\n");
    }
    head.push_str("\r\n");
    stream.write_all(head.as_bytes())?;
    if !head_only {
        stream.write_all(body)?;
    }
    stream.flush()
}

fn reason_phrase(status: u16) -> &'static str {
    match status {
        200 => "OK",
        206 => "Partial Content",
        400 => "Bad Request",
        404 => "Not Found",
        405 => "Method Not Allowed",
        409 => "Conflict",
        431 => "Request Header Fields Too Large",
        500 => "Internal Server Error",
        501 => "Not Implemented",
        502 => "Bad Gateway",
        503 => "Service Unavailable",
        504 => "Gateway Timeout",
        _ => "Unknown",
    }
}
