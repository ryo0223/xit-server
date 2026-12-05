//! The streaming fan-out hub: one pump, many clients, bounded queues.
//!
//! `PLAN-STEP2.md` section 17.1 supersedes the plan's single-consumer design.
//! The actor is the only producer and offers every read from the C ring to every
//! registered client queue. Each queue is bounded, packet-granular and sheds its
//! own oldest packets when it is full, so a slow client never blocks the pump,
//! never stops the stream and never affects another client. A client leaving
//! removes only that client: the stream keeps running with zero clients and
//! stops only on `POST /api/stream?action=stop`, a device-side end or shutdown
//! (`BRIEF-STEP2-M4.md` amendment A4.2).
//!
//! # Why the hub owns the counters
//!
//! Client accounting is connection-thread state by nature, so it lives here:
//! per-client queues and drops, the delivery counters the writers increment, and
//! the client list. `/api/status` renders all of it from this module under its
//! lock (A4.5). That is the one stated exception to M3's single-writer rule, and
//! it covers counters only: stream *lifecycle* (`running`, `stopped_reason`,
//! `last_error`) is still written by the actor, which also mirrors the run flag
//! into this module so registration is one atomic decision. Without that mirror
//! the `/stream.ts` route would check the snapshot and then register, and a stop
//! in between would hand a client a stream that no longer exists.
//!
//! # Queues
//!
//! Only whole 188-byte packets are ever enqueued (the C ring already guarantees
//! it), so alignment is structural: an offer is a whole number of packets, the
//! capacity is a whole number of packets, and every eviction is a whole packet.
//! Capacity per client is the effective ring size, so the stated budget is
//! `queue bytes x max_clients` (32 MiB at the defaults) plus the 4 MiB ring.
//!
//! # Per-client profile filters
//!
//! A client registered for the `pids` profile carries its own PID set, and the
//! filter is applied **here, per client, to every packet of every offer**
//! (`BRIEF-STEP2-M6.md` amendment A6.3). It is therefore a property of the
//! delivery, not of when a packet entered the C ring: a client that registers
//! mid-run is filtered from its first delivered byte. A packet the client's
//! filter rejects is neither queued nor counted anywhere — the client's drop
//! counters only ever see packets that passed the filter — and a packet that
//! passes is queued unchanged, because profile P1 only removes whole packets.

use crate::pids::PidSet;
use std::sync::{Condvar, Mutex, MutexGuard};
use std::time::Instant;

/// Bytes in one MPEG-TS packet: the queue is packet-granular (amendment A4.2).
pub(crate) const PACKET_SIZE: usize = 188;

/// Why a client registration was refused.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) enum RegisterError {
    /// No stream is running; the route answers 409 `stream_not_started`.
    NotRunning,
}

/// What one blocking dequeue produced.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) enum Wait {
    /// `n` whole packets were copied into the caller's buffer.
    Data(usize),
    /// The stream (or this client) ended: write the terminating chunk.
    End,
    /// `wait_data_timeout` reached its deadline with nothing to deliver.
    Idle,
}

/// One connected client's accounting, as `/api/status` renders it.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) struct ClientView {
    pub(crate) id: u64,
    pub(crate) dropped_packets: u64,
    pub(crate) dropped_bytes: u64,
}

/// The registration token a writer thread holds for one client.
///
/// Ids restart at 1 for every run (A4.5), so an id alone cannot identify a
/// client across runs: a previous run's writer may still be draining (or
/// blocked on its socket) when the next run registers its own client 1, and
/// matching on the bare id would let the stale writer's `wait_data` /
/// `unregister` hit the new client's entry. The generation — bumped by every
/// `begin_run` — makes each registration unique for the life of the hub.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) struct ClientToken {
    generation: u64,
    id: u64,
}

/// The hub state one `/api/status` document renders, copied out in one lock.
pub(crate) struct HubView {
    pub(crate) delivered_bytes: u64,
    pub(crate) delivered_packets: u64,
    pub(crate) clients: Vec<ClientView>,
}

/// The shared fan-out hub handed to the actor and to every connection thread.
pub(crate) struct Hub {
    inner: Mutex<Inner>,
    ready: Condvar,
    capacity: usize,
}

struct Inner {
    running: bool,
    generation: u64,
    next_id: u64,
    delivered_bytes: u64,
    clients: Vec<Client>,
}

struct Client {
    generation: u64,
    id: u64,
    queue: Queue,
    /// The profile decision this client registered with: `None` for the full
    /// stream, `Some` for an explicit PID set (A6.3).
    filter: Option<PidSet>,
    dropped_packets: u64,
    dropped_bytes: u64,
    ended: bool,
}

impl Hub {
    /// Builds a hub whose per-client queue holds `capacity` bytes, rounded down
    /// to whole packets (the caller passes the effective ring size).
    pub(crate) fn new(capacity: usize) -> Self {
        let mut capacity = capacity / PACKET_SIZE * PACKET_SIZE;
        if capacity < PACKET_SIZE {
            capacity = PACKET_SIZE;
        }
        Self {
            inner: Mutex::new(Inner {
                running: false,
                generation: 0,
                next_id: 1,
                delivered_bytes: 0,
                clients: Vec::new(),
            }),
            ready: Condvar::new(),
            capacity,
        }
    }

    fn locked(&self) -> MutexGuard<'_, Inner> {
        self.inner
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
    }

    /// Starts one stream run: registration opens, ids restart at 1 and the
    /// delivery counters reset (A4.5). Clients of a previous run are already
    /// ended and must not receive this run's packets.
    pub(crate) fn begin_run(&self) {
        let mut inner = self.locked();
        inner.running = true;
        inner.generation += 1;
        inner.next_id = 1;
        inner.delivered_bytes = 0;
        for client in &mut inner.clients {
            client.ended = true;
        }
        drop(inner);
        self.ready.notify_all();
    }

    /// Reopens the registration gate without ending the clients of the current
    /// run. A recording retune stops the *device* pump, tunes, and starts the
    /// pump again on the new mux; the viewers' response threads stay registered
    /// and continue on the new multiplex instead of being dropped and forced to
    /// reconnect ([RECLOCK] 2026-11-17).
    pub(crate) fn resume_run(&self) {
        let mut inner = self.locked();
        inner.running = true;
        drop(inner);
        self.ready.notify_all();
    }

    /// Detaches every client except `keep` (the recorder) without ending the
    /// run: `POST /api/stream?action=stop` stops *viewing*, while the recorder
    /// keeps the device pump and its own hub client. Returns the number of
    /// viewers that were ended.
    pub(crate) fn detach_viewers(&self, keep: ClientToken) -> usize {
        let mut inner = self.locked();
        let mut detached = 0;
        for client in &mut inner.clients {
            if client.token() != keep && !client.ended {
                client.ended = true;
                detached += 1;
            }
        }
        drop(inner);
        self.ready.notify_all();
        detached
    }

    /// Ends one stream run: no new registrations, every response may finish its
    /// queued bytes and then write the terminating chunk.
    pub(crate) fn end_run(&self) {
        let mut inner = self.locked();
        inner.running = false;
        for client in &mut inner.clients {
            client.ended = true;
        }
        drop(inner);
        self.ready.notify_all();
    }

    /// True while at least one client of the current run is still attached.
    pub(crate) fn has_clients(&self) -> bool {
        self.locked().clients.iter().any(|client| !client.ended)
    }

    /// Offers one read's bytes to every attached client queue (drop-oldest).
    ///
    /// A `pids` client's filter runs here, per client and per packet: only a
    /// packet whose PID is in that client's set is queued at all, so a
    /// rejected packet is neither delivered nor counted as a drop, and an
    /// accepted one is queued byte-for-byte unchanged (`BRIEF-STEP2-M6.md`
    /// amendment A6.3).
    pub(crate) fn offer(&self, data: &[u8]) {
        if data.is_empty() {
            return;
        }
        let mut inner = self.locked();
        for client in &mut inner.clients {
            if client.ended {
                continue;
            }
            match client.filter {
                None => client.enqueue(data),
                Some(filter) => {
                    for packet in data.as_chunks::<PACKET_SIZE>().0 {
                        if filter.keeps(packet) {
                            client.enqueue(packet);
                        }
                    }
                }
            }
        }
        drop(inner);
        self.ready.notify_all();
    }

    /// Registers one `/stream.ts` client, or refuses against a stopped stream.
    ///
    /// `filter` is the profile decision the route already made: `None` for the
    /// full stream, `Some` for an explicit PID set. It is fixed for the whole
    /// registration, so no later offer can widen or narrow it.
    pub(crate) fn register(&self, filter: Option<PidSet>) -> Result<ClientToken, RegisterError> {
        let mut inner = self.locked();
        if !inner.running {
            return Err(RegisterError::NotRunning);
        }
        let token = ClientToken {
            generation: inner.generation,
            id: inner.next_id,
        };
        inner.next_id += 1;
        inner
            .clients
            .push(Client::new(token, self.capacity, filter));
        Ok(token)
    }

    /// Blocks until the token's client has bytes, the run ends or it leaves.
    pub(crate) fn wait_data(&self, token: ClientToken, out: &mut [u8]) -> Wait {
        self.wait_data_until(token, out, None)
    }

    /// The same dequeue with a deadline: `Wait::Idle` when `timeout` elapses
    /// with nothing queued. The HLS worker uses it to re-check its idle timer
    /// and stop conditions while the stream is silent.
    pub(crate) fn wait_data_timeout(
        &self,
        token: ClientToken,
        out: &mut [u8],
        timeout: std::time::Duration,
    ) -> Wait {
        self.wait_data_until(token, out, Some(timeout))
    }

    fn wait_data_until(
        &self,
        token: ClientToken,
        out: &mut [u8],
        timeout: Option<std::time::Duration>,
    ) -> Wait {
        // A buffer that cannot hold one whole packet could never be filled;
        // the one caller passes the `read_chunk` buffer, so this is a contract
        // guard, and answering End beats spinning on a zero-length dequeue.
        if out.len() < PACKET_SIZE {
            return Wait::End;
        }
        let deadline = timeout.map(|timeout| Instant::now() + timeout);
        let mut inner = self.locked();
        loop {
            let index = match inner
                .clients
                .iter()
                .position(|client| client.token() == token)
            {
                Some(index) => index,
                None => return Wait::End,
            };
            let client = &mut inner.clients[index];
            if !client.queue.is_empty() {
                return Wait::Data(client.queue.pop_into(out));
            }
            if client.ended {
                return Wait::End;
            }
            let deadline = match deadline {
                Some(deadline) => deadline,
                None => {
                    inner = self
                        .ready
                        .wait(inner)
                        .unwrap_or_else(|poisoned| poisoned.into_inner());
                    continue;
                }
            };
            let now = Instant::now();
            if now >= deadline {
                return Wait::Idle;
            }
            let (guard, _timeout) = self
                .ready
                .wait_timeout(inner, deadline - now)
                .unwrap_or_else(|poisoned| poisoned.into_inner());
            inner = guard;
        }
    }

    /// One client's queue drop counters, while its registration exists.
    ///
    /// The HLS stage reports these as its "input bytes dropped": bytes the hub
    /// shed because the encoder could not keep up. They are the same counters
    /// `/api/status` renders per `/stream.ts` client (A4.5).
    pub(crate) fn client_drops(&self, token: ClientToken) -> Option<(u64, u64)> {
        let inner = self.locked();
        inner
            .clients
            .iter()
            .find(|client| client.token() == token)
            .map(|client| (client.dropped_packets, client.dropped_bytes))
    }

    /// Counts bytes one writer actually handed to its socket (A4.5). Only
    /// bytes accumulate; the packet count is derived in `view`, so a partial
    /// final chunk can never truncate the per-call division.
    pub(crate) fn record_delivered(&self, bytes: usize) {
        if bytes == 0 {
            return;
        }
        let mut inner = self.locked();
        inner.delivered_bytes += bytes as u64;
    }

    /// Removes a client: its writer has finished (or its socket failed).
    pub(crate) fn unregister(&self, token: ClientToken) {
        let mut inner = self.locked();
        inner.clients.retain(|client| client.token() != token);
        drop(inner);
        self.ready.notify_all();
    }

    /// Copies the accounting out in one lock, in accept order, for the snapshot.
    pub(crate) fn view(&self) -> HubView {
        let inner = self.locked();
        let mut clients = Vec::with_capacity(inner.clients.len());
        for client in &inner.clients {
            if client.ended || client.generation != inner.generation {
                continue;
            }
            clients.push(ClientView {
                id: client.id,
                dropped_packets: client.dropped_packets,
                dropped_bytes: client.dropped_bytes,
            });
        }
        HubView {
            delivered_bytes: inner.delivered_bytes,
            delivered_packets: inner.delivered_bytes / PACKET_SIZE as u64,
            clients,
        }
    }

    /// Waits (bounded) until every client has left, for the shutdown path.
    pub(crate) fn wait_until_idle(&self, deadline: Instant) {
        let mut inner = self.locked();
        while !inner.clients.is_empty() {
            let now = Instant::now();
            if now >= deadline {
                return;
            }
            let (guard, _timeout) = self
                .ready
                .wait_timeout(inner, deadline - now)
                .unwrap_or_else(|poisoned| poisoned.into_inner());
            inner = guard;
        }
    }
}

impl Client {
    fn new(token: ClientToken, capacity: usize, filter: Option<PidSet>) -> Self {
        Self {
            generation: token.generation,
            id: token.id,
            queue: Queue::new(capacity),
            filter,
            dropped_packets: 0,
            dropped_bytes: 0,
            ended: false,
        }
    }

    /// Queues what the filter let through and counts this client's own drops.
    fn enqueue(&mut self, data: &[u8]) {
        let (dropped_packets, dropped_bytes) = self.queue.push(data);
        self.dropped_packets += dropped_packets;
        self.dropped_bytes += dropped_bytes;
    }

    fn token(&self) -> ClientToken {
        ClientToken {
            generation: self.generation,
            id: self.id,
        }
    }
}

/// One client's bounded byte queue: a packet-granular ring, drop-oldest.
struct Queue {
    buffer: Vec<u8>,
    head: usize,
    used: usize,
}

impl Queue {
    fn new(capacity: usize) -> Self {
        Self {
            buffer: vec![0u8; capacity],
            head: 0,
            used: 0,
        }
    }

    fn is_empty(&self) -> bool {
        self.used == 0
    }

    /// Copies out whole packets, at most `out.len()` bytes (rounded down).
    fn pop_into(&mut self, out: &mut [u8]) -> usize {
        if self.used == 0 || out.is_empty() {
            return 0;
        }
        let capacity = self.buffer.len();
        let mut count = out.len().min(self.used);
        count -= count % PACKET_SIZE;
        if count == 0 {
            return 0;
        }
        let first = (capacity - self.head).min(count);
        out[..first].copy_from_slice(&self.buffer[self.head..self.head + first]);
        if count > first {
            out[first..count].copy_from_slice(&self.buffer[..count - first]);
        }
        self.head = (self.head + count) % capacity;
        self.used -= count;
        count
    }

    /// Enqueues whole packets, shedding the oldest to make room.
    ///
    /// Returns `(dropped_packets, dropped_bytes)` for this offer only. A chunk
    /// larger than the whole queue (possible only with a tiny `--ring-bytes`)
    /// keeps its newest whole packets and counts the rest, including everything
    /// that was already queued.
    fn push(&mut self, data: &[u8]) -> (u64, u64) {
        let whole = data.len() - data.len() % PACKET_SIZE;
        let mut data = &data[..whole];
        if data.is_empty() {
            return (0, 0);
        }
        let capacity = self.buffer.len();
        let mut dropped = 0usize;
        if data.len() > capacity {
            dropped += self.used;
            self.used = 0;
            self.head = 0;
            let skip = data.len() - capacity;
            dropped += skip;
            data = &data[skip..];
        }
        let room = capacity - self.used;
        if data.len() > room {
            let evict = data.len() - room;
            self.head = (self.head + evict) % capacity;
            self.used -= evict;
            dropped += evict;
        }
        let tail = (self.head + self.used) % capacity;
        let first = (capacity - tail).min(data.len());
        self.buffer[tail..tail + first].copy_from_slice(&data[..first]);
        if data.len() > first {
            self.buffer[..data.len() - first].copy_from_slice(&data[first..]);
        }
        self.used += data.len();
        ((dropped / PACKET_SIZE) as u64, dropped as u64)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn packet(byte: u8) -> Vec<u8> {
        vec![byte; PACKET_SIZE]
    }

    /// One hand-built packet whose 13-bit PID is `pid`; the rest of the packet
    /// is `fill`, so a delivered subset can be compared byte for byte.
    fn ts_packet(pid: u16, fill: u8) -> Vec<u8> {
        let mut packet = vec![fill; PACKET_SIZE];
        packet[0] = 0x47;
        packet[1] = ((pid >> 8) as u8) & 0x1F;
        packet[2] = (pid & 0xFF) as u8;
        packet
    }

    /// The PIDs of the packets in `data`, in order.
    fn pids_of(data: &[u8]) -> Vec<u16> {
        data.as_chunks::<PACKET_SIZE>()
            .0
            .iter()
            .map(|packet| ((u16::from(packet[1]) & 0x1F) << 8) | u16::from(packet[2]))
            .collect()
    }

    #[test]
    fn a_whole_packet_offer_round_trips() {
        let mut queue = Queue::new(4 * PACKET_SIZE);
        let (packets, bytes) = queue.push(&packet(1));
        assert_eq!((packets, bytes), (0, 0));
        let mut out = vec![0u8; 4 * PACKET_SIZE];
        assert_eq!(queue.pop_into(&mut out), PACKET_SIZE);
        assert!(out[..PACKET_SIZE].iter().all(|byte| *byte == 1));
        assert!(queue.is_empty());
    }

    #[test]
    fn an_oversize_offer_keeps_the_newest_packets() {
        let mut queue = Queue::new(20 * PACKET_SIZE);
        let data = vec![7u8; 88 * PACKET_SIZE];
        let (packets, bytes) = queue.push(&data);
        assert_eq!(packets, 68);
        assert_eq!(bytes, (68 * PACKET_SIZE) as u64);
        let mut out = vec![0u8; 64 * PACKET_SIZE];
        let read = queue.pop_into(&mut out);
        assert_eq!(read, 20 * PACKET_SIZE);
        assert!(out[..read].iter().all(|byte| *byte == 7));
    }

    #[test]
    fn a_full_queue_sheds_its_oldest_packets() {
        let mut queue = Queue::new(4 * PACKET_SIZE);
        let _ = queue.push(&[1u8; 3 * PACKET_SIZE]);
        let (packets, bytes) = queue.push(&[2u8; 3 * PACKET_SIZE]);
        assert_eq!(packets, 2);
        assert_eq!(bytes, (2 * PACKET_SIZE) as u64);
        let mut out = vec![0u8; 8 * PACKET_SIZE];
        let read = queue.pop_into(&mut out);
        assert_eq!(read, 4 * PACKET_SIZE);
        assert!(out[..PACKET_SIZE].iter().all(|byte| *byte == 1));
        assert!(out[PACKET_SIZE..read].iter().all(|byte| *byte == 2));
    }

    #[test]
    fn a_partial_trailing_packet_is_never_queued() {
        let mut queue = Queue::new(4 * PACKET_SIZE);
        let (packets, bytes) = queue.push(&[3u8; PACKET_SIZE + 17]);
        assert_eq!((packets, bytes), (0, 0));
        let mut out = vec![0u8; 4 * PACKET_SIZE];
        assert_eq!(queue.pop_into(&mut out), PACKET_SIZE);
    }

    #[test]
    fn registration_requires_a_running_stream() {
        let hub = Hub::new(4 * PACKET_SIZE);
        assert_eq!(hub.register(None), Err(super::RegisterError::NotRunning));
        hub.begin_run();
        let client = hub
            .register(None)
            .expect("a running stream accepts clients");
        assert_eq!(client.id, 1);
        hub.offer(&packet(9));
        let mut out = vec![0u8; 4 * PACKET_SIZE];
        assert_eq!(hub.wait_data(client, &mut out), Wait::Data(PACKET_SIZE));
        // The end wakes the writer and lets it drain first.
        hub.offer(&packet(8));
        hub.end_run();
        assert_eq!(hub.wait_data(client, &mut out), Wait::Data(PACKET_SIZE));
        assert_eq!(hub.wait_data(client, &mut out), Wait::End);
        hub.unregister(client);
        assert!(!hub.has_clients());
    }

    #[test]
    fn a_viewer_stop_detaches_viewers_and_spares_the_recorder() {
        let hub = Hub::new(4 * PACKET_SIZE);
        hub.begin_run();
        let viewer = hub
            .register(None)
            .expect("a running stream accepts a viewer");
        let recorder = hub
            .register(None)
            .expect("a running stream accepts the recorder");
        assert_eq!(hub.detach_viewers(recorder), 1);
        let mut out = vec![0u8; 4 * PACKET_SIZE];
        assert_eq!(hub.wait_data(viewer, &mut out), Wait::End);
        assert!(hub.has_clients(), "the recorder is still attached");
        hub.offer(&packet(6));
        assert_eq!(hub.wait_data(recorder, &mut out), Wait::Data(PACKET_SIZE));
        let view = hub.view();
        assert_eq!(view.clients.len(), 1);
        assert_eq!(view.clients[0].id, recorder.id);
        hub.unregister(viewer);
        hub.unregister(recorder);
        assert!(!hub.has_clients());
    }

    #[test]
    fn a_resumed_run_keeps_its_clients_and_generation() {
        let hub = Hub::new(4 * PACKET_SIZE);
        hub.begin_run();
        let viewer = hub
            .register(None)
            .expect("a running stream accepts a viewer");
        // A recording retune stops only the device pump, then calls
        // resume_run: no client is ended and the generation does not move.
        hub.resume_run();
        let late = hub
            .register(None)
            .expect("the resumed run accepts a client");
        assert_ne!(viewer, late);
        let mut out = vec![0u8; 4 * PACKET_SIZE];
        hub.offer(&packet(4));
        assert_eq!(hub.wait_data(viewer, &mut out), Wait::Data(PACKET_SIZE));
        assert_eq!(hub.wait_data(late, &mut out), Wait::Data(PACKET_SIZE));
        assert_eq!(hub.view().clients.len(), 2);
    }

    #[test]
    fn a_stale_writer_cannot_touch_the_next_runs_client() {
        // Regression: ids restart at 1 per run, so a slow writer of run 1
        // that unregisters late must not remove run 2's client 1, and its
        // dequeue must not consume run 2's packets.
        let hub = Hub::new(4 * PACKET_SIZE);
        hub.begin_run();
        let stale = hub.register(None).expect("run 1 accepts a client");
        hub.end_run();
        hub.begin_run();
        let current = hub.register(None).expect("run 2 accepts a client");
        assert_eq!(stale.id, current.id);
        assert_ne!(stale, current);
        hub.offer(&packet(5));
        // The stale writer is finished: it sees the end, not run 2's data.
        let mut out = vec![0u8; 4 * PACKET_SIZE];
        assert_eq!(hub.wait_data(stale, &mut out), Wait::End);
        hub.unregister(stale);
        // Run 2's client is untouched and receives the offered packet.
        assert!(hub.has_clients());
        assert_eq!(hub.wait_data(current, &mut out), Wait::Data(PACKET_SIZE));
        let view = hub.view();
        assert_eq!(view.clients.len(), 1);
        assert_eq!(view.clients[0].id, 1);
        hub.unregister(current);
    }

    #[test]
    fn a_timed_wait_reports_idle_and_then_data() {
        let hub = Hub::new(4 * PACKET_SIZE);
        hub.begin_run();
        let client = hub
            .register(None)
            .expect("a running stream accepts clients");
        let mut out = vec![0u8; 4 * PACKET_SIZE];
        let started = Instant::now();
        assert_eq!(
            hub.wait_data_timeout(client, &mut out, std::time::Duration::from_millis(30)),
            Wait::Idle
        );
        assert!(
            started.elapsed() >= std::time::Duration::from_millis(25),
            "the timeout was actually waited out"
        );
        hub.offer(&packet(4));
        assert_eq!(
            hub.wait_data_timeout(client, &mut out, std::time::Duration::from_millis(30)),
            Wait::Data(PACKET_SIZE)
        );
    }

    #[test]
    fn client_drops_are_visible_to_the_owner_only() {
        let hub = Hub::new(4 * PACKET_SIZE);
        hub.begin_run();
        let client = hub
            .register(None)
            .expect("a running stream accepts clients");
        assert_eq!(hub.client_drops(client), Some((0, 0)));
        let _ = hub.offer(&[1u8; 3 * PACKET_SIZE]);
        let _ = hub.offer(&[2u8; 3 * PACKET_SIZE]);
        assert_eq!(
            hub.client_drops(client),
            Some((2, (2 * PACKET_SIZE) as u64)),
            "the same counters /api/status renders"
        );
        hub.unregister(client);
        assert_eq!(hub.client_drops(client), None);
    }

    #[test]
    fn delivery_counters_are_packet_exact() {
        let hub = Hub::new(4 * PACKET_SIZE);
        hub.begin_run();
        hub.record_delivered(3 * PACKET_SIZE);
        hub.record_delivered(0);
        let view = hub.view();
        assert_eq!(view.delivered_bytes, 3 * PACKET_SIZE as u64);
        assert_eq!(view.delivered_packets, 3);
        assert!(view.clients.is_empty());
    }

    /// The end-to-end selection check of `BRIEF-STEP2-M6.md`: one run, two
    /// clients, one full and one `pids`, fed the same hand-built packets
    /// through the hub's test seam (the fake's pattern is not a valid
    /// multiplex and is not changed to make this assertion possible).
    #[test]
    fn one_run_serves_a_full_client_and_a_pid_filtered_client() {
        let hub = Hub::new(16 * PACKET_SIZE);
        hub.begin_run();
        let full = hub
            .register(None)
            .expect("a running stream accepts clients");
        let filtered = hub
            .register(Some(
                crate::pids::PidSet::parse("0x100,0x200").expect("a valid list"),
            ))
            .expect("a running stream accepts clients");

        let run = [
            ts_packet(0x100, 0xA1),
            ts_packet(0x111, 0xB2),
            ts_packet(0x200, 0xC3),
            ts_packet(0x111, 0xD4),
        ];
        let mut offered = Vec::new();
        for packet in &run {
            offered.extend_from_slice(packet);
        }
        hub.offer(&offered);

        let mut buffer = vec![0u8; 16 * PACKET_SIZE];
        let mut full_bytes = Vec::new();
        match hub.wait_data(full, &mut buffer) {
            Wait::Data(read) => full_bytes.extend_from_slice(&buffer[..read]),
            other => panic!("the full client expected data, got {other:?}"),
        }
        assert_eq!(full_bytes, offered, "the full client is unfiltered");
        assert_eq!(pids_of(&full_bytes), vec![0x100, 0x111, 0x200, 0x111]);

        let mut filtered_bytes = Vec::new();
        match hub.wait_data(filtered, &mut buffer) {
            Wait::Data(read) => filtered_bytes.extend_from_slice(&buffer[..read]),
            other => panic!("the pids client expected data, got {other:?}"),
        }
        let mut expected = run[0].clone();
        expected.extend_from_slice(&run[2]);
        assert_eq!(
            filtered_bytes, expected,
            "the pids client receives only its packets, byte for byte"
        );
        assert_eq!(pids_of(&filtered_bytes), vec![0x100, 0x200]);

        let view = hub.view();
        assert_eq!(view.clients.len(), 2, "both clients are still attached");
        assert!(
            view.clients
                .iter()
                .all(|client| client.dropped_packets == 0 && client.dropped_bytes == 0),
            "the run fits both queues, so nothing was shed"
        );
    }

    /// A6.3's counting rule: a client's drops only ever count packets that
    /// passed its filter.
    #[test]
    fn filtered_out_packets_are_neither_delivered_nor_dropped() {
        // The queue holds four packets and the filter keeps one PID in three.
        let hub = Hub::new(4 * PACKET_SIZE);
        hub.begin_run();
        let client = hub
            .register(Some(
                crate::pids::PidSet::parse("0x100").expect("a valid list"),
            ))
            .expect("a running stream accepts clients");
        let mut offered = Vec::new();
        for pid in [0x100u16, 0x111, 0x100] {
            offered.extend_from_slice(&ts_packet(pid, 1));
        }
        hub.offer(&offered);

        // Six more packets, three of which pass: the third must shed the
        // oldest matching packet, and only matching ones may be counted.
        let mut offered = Vec::new();
        for pid in [0x100u16, 0x111, 0x100, 0x200, 0x100, 0x111] {
            offered.extend_from_slice(&ts_packet(pid, 2));
        }
        hub.offer(&offered);

        let view = hub.view();
        assert_eq!(view.clients.len(), 1);
        assert_eq!(
            view.clients[0].dropped_packets, 1,
            "only packets that passed the filter can be shed"
        );
        assert_eq!(view.clients[0].dropped_bytes, PACKET_SIZE as u64);

        let mut buffer = vec![0u8; 4 * PACKET_SIZE];
        let read = match hub.wait_data(client, &mut buffer) {
            Wait::Data(read) => read,
            other => panic!("expected four queued packets, got {other:?}"),
        };
        assert_eq!(read, 4 * PACKET_SIZE);
        assert_eq!(pids_of(&buffer[..read]), vec![0x100, 0x100, 0x100, 0x100]);
    }
}
