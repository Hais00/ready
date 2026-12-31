// SPDX-License-Identifier: GPL-3.0-only
//! Socket input and ring copies run ahead of the renderer within one bounded FIFO.
use super::{Handler, Header, InputEnd, Reader, Result};
use crate::resources::{HeapTexturePreflight, PreparedHeapTexture};
use std::collections::VecDeque;
use std::io;
use std::net::Shutdown;
use std::os::fd::RawFd;
use std::os::unix::net::UnixStream;
use std::sync::{Condvar, Mutex, MutexGuard};

// Include the request being copied and the request being handled, not just ready requests.
const REQUESTS: usize = 32;
const BYTES: usize = 32 << 20;
// A legal request past BYTES (a large socket upload or library) runs alone. Request::parse
// still caps the largest accepted body at 256 MiB. A separate 8 MiB pool keeps reusable buffers.
const POOL_BYTES: usize = 8 << 20;
const POOL_VECS: usize = 8;

struct Packet {
    head: Header,
    bytes: Vec<u8>,
    charge: usize,
    read_end: u64,
    enqueued: u64,
    depth: u64,
    prepared: Option<PreparedHeapTexture>,
}

#[derive(Default)]
struct State {
    ready: VecDeque<Packet>,
    active: usize,
    charged: usize,
    free: Vec<Vec<u8>>,
    free_bytes: usize,
    terminal: Option<InputEnd>,
    stopped: bool,
}

#[derive(Default)]
struct Inbox {
    state: Mutex<State>,
    changed: Condvar,
}

impl Inbox {
    fn lock(&self) -> MutexGuard<'_, State> {
        self.state
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
    }

    fn wait<'a>(&self, state: MutexGuard<'a, State>) -> MutexGuard<'a, State> {
        self.changed
            .wait(state)
            .unwrap_or_else(std::sync::PoisonError::into_inner)
    }

    fn room(state: &State, charge: usize) -> bool {
        state.active < REQUESTS
            && (state.active == 0 || charge <= BYTES.saturating_sub(state.charged))
            // Even a zero-byte request waits behind an oversized one.
            && state.charged <= BYTES
    }

    /// Check the validated body size before allocating or reading it. Keep the reservation until
    /// the renderer has used the payload; aborting a partial read also releases it.
    fn reserve(&self, size: usize) -> Option<Permit<'_>> {
        let charge = if size == 0 || size > POOL_BYTES {
            size
        } else {
            size.next_power_of_two()
        };
        let mut state = self.lock();
        while !state.stopped && !Self::room(&state, charge) {
            state = self.wait(state);
        }
        if state.stopped {
            return None;
        }
        state.active += 1;
        state.charged += charge;
        let mut bytes = Vec::new();
        if charge != 0 {
            if let Some(at) = state
                .free
                .iter()
                .position(|bytes| bytes.capacity() == charge)
            {
                bytes = state.free.swap_remove(at);
                state.free_bytes -= bytes.capacity();
            }
        }
        Some(Permit {
            inbox: self,
            charge,
            bytes,
            reserved: true,
            prepared: None,
        })
    }

    fn backlogged(&self) -> bool {
        // The current reader already holds one permit. Skip speculation unless another request
        // is queued or being processed, and do not wait for the mailbox lock here.
        self.state
            .try_lock()
            .is_ok_and(|state| !state.stopped && state.active > 1)
    }

    fn retire(&self, charge: usize, mut bytes: Vec<u8>) {
        let mut state = self.lock();
        state.active -= 1;
        state.charged -= charge;
        let capacity = bytes.capacity();
        if !state.stopped
            && capacity != 0
            && capacity <= POOL_BYTES - state.free_bytes
            && state.free.len() < POOL_VECS
        {
            bytes.clear();
            state.free_bytes += capacity;
            state.free.push(bytes);
        }
        self.changed.notify_all();
    }

    fn take<'a>(&'a self, state: &mut State) -> Option<Next<'a>> {
        state
            .ready
            .pop_front()
            .map(|packet| {
                Next::Ready(Received {
                    inbox: self,
                    packet: Some(packet),
                })
            })
            .or_else(|| state.terminal.take().map(Next::End))
            .or_else(|| state.stopped.then_some(Next::End(InputEnd::Eof)))
    }

    fn next(&self, idle: impl FnOnce()) -> Next<'_> {
        if let Some(next) = self.take(&mut self.lock()) {
            return next;
        }
        // Flush even if the reader is still waiting for the remainder of an incoming body.
        idle();
        let mut state = self.lock();
        loop {
            if let Some(next) = self.take(&mut state) {
                return next;
            }
            state = self.wait(state);
        }
    }

    fn finish(&self, end: InputEnd) {
        let mut state = self.lock();
        if !state.stopped && state.terminal.is_none() {
            state.terminal = Some(end);
            self.changed.notify_all();
        }
    }

    fn stop(&self) {
        self.lock().stopped = true;
        self.changed.notify_all();
    }
}

struct Permit<'a> {
    inbox: &'a Inbox,
    bytes: Vec<u8>,
    charge: usize,
    reserved: bool,
    prepared: Option<PreparedHeapTexture>,
}

impl Permit<'_> {
    fn prepare(&mut self) -> Result<()> {
        if self.bytes.capacity() < self.charge {
            self.bytes.try_reserve_exact(self.charge)?;
        }
        if self.bytes.capacity() > self.charge {
            return Err("receive allocation exceeds reserved bytes".into());
        }
        Ok(())
    }

    fn publish(mut self, head: Header, read_end: u64) -> bool {
        let mut state = self.inbox.lock();
        if state.stopped {
            return false;
        }
        let depth = state.ready.len() as u64 + 1;
        let packet = Packet {
            head,
            bytes: std::mem::take(&mut self.bytes),
            charge: self.charge,
            read_end,
            enqueued: crate::profile::now(),
            depth,
            prepared: self.prepared.take(),
        };
        state.ready.push_back(packet);
        self.reserved = false;
        self.inbox.changed.notify_all();
        true
    }
}

impl Drop for Permit<'_> {
    fn drop(&mut self) {
        if self.reserved {
            self.inbox
                .retire(self.charge, std::mem::take(&mut self.bytes));
        }
    }
}

enum Next<'a> {
    Ready(Received<'a>),
    End(InputEnd),
}

struct Received<'a> {
    inbox: &'a Inbox,
    // Retains the charged payload through handling and returns its storage on drop.
    packet: Option<Packet>,
}

impl Drop for Received<'_> {
    fn drop(&mut self) {
        if let Some(packet) = self.packet.take() {
            self.inbox.retire(packet.charge, packet.bytes);
        }
    }
}

impl Received<'_> {
    fn handle(&self, handler: &mut Handler<'_>) -> Result<bool> {
        let packet = self.packet.as_ref().expect("a received packet");
        handler.handle(
            &packet.head,
            &packet.bytes,
            packet.read_end,
            Some((packet.enqueued, packet.depth)),
            packet.prepared.as_ref(),
        )
    }
}

fn receive(reader: &mut Reader<'_>, inbox: &Inbox, preflight: Option<&HeapTexturePreflight>) {
    // Publish a terminal condition even if the reader panics; otherwise a renderer waiting
    // for work would never reach its join. Normal terminal conditions are published first.
    struct ReaderExit<'a>(&'a Inbox);
    impl Drop for ReaderExit<'_> {
        fn drop(&mut self) {
            if std::thread::panicking() {
                self.0
                    .finish(InputEnd::Framing("request reader panicked".into()));
            }
        }
    }
    let _exit = ReaderExit(inbox);
    loop {
        let head = match reader.header() {
            Ok(head) => head,
            Err(end) => return inbox.finish(end),
        };
        let Some(mut permit) = inbox.reserve(head.request.size) else {
            return;
        };
        let payload = permit
            .prepare()
            .and_then(|()| reader.payload(&head, &mut permit.bytes));
        if let Err(error) = payload {
            return inbox.finish(InputEnd::Framing(error.to_string()));
        }
        let read_end = crate::profile::now();
        if head.request.op == 28 && matches!(head.mode, 0 | 1) && inbox.backlogged() {
            permit.prepared = preflight.and_then(|query| query.prepare(&head.request, &permit.bytes));
        }
        if !permit.publish(head, read_end) {
            return;
        }
    }
}

struct Stop<'a> {
    inbox: &'a Inbox,
    cancel: UnixStream,
}

impl Drop for Stop<'_> {
    fn drop(&mut self) {
        self.inbox.stop();
        // The reader can be sleeping on the input stream or on admission. Wake either
        // without shutting down the renderer's original transport or changing its flags.
        let _ = self.cancel.shutdown(Shutdown::Write);
    }
}

pub(super) fn run(reader: &mut Reader<'_>, handler: &mut Handler<'_>) -> Option<Result<()>> {
    let (cancel, wake) = UnixStream::pair().ok()?;
    let inbox = Inbox::default();
    reader.input.get_mut().cancel = Some(wake);
    let result = std::thread::scope(|scope| {
        let input = &mut *reader;
        let queue = &inbox;
        let preflight = handler.renderer.heap_texture_preflight();
        let worker = std::thread::Builder::new()
            .name("ready-intake".into())
            .spawn_scoped(scope, move || receive(input, queue, Some(&preflight)))
            .ok()?;
        let stop = Stop {
            inbox: &inbox,
            cancel,
        };
        let result = (|| loop {
            match inbox.next(|| {
                if handler.renderer.unflushed() {
                    handler.renderer.flush();
                }
            }) {
                Next::Ready(packet) => {
                    if !packet.handle(handler)? {
                        return Ok(());
                    }
                }
                Next::End(end) => return handler.ended(end),
            }
        })();
        drop(stop);
        let joined = worker.join().map_err(|_| "request reader panicked".into());
        Some(result.and(joined))
    });
    reader.input.get_mut().cancel = None;
    result
}

/// A cancellable read of the production Unix socket. Per-call nonblocking recv avoids
/// changing the open file's flags, which the renderer's reply descriptor shares.
pub(super) fn read(input: RawFd, cancel: RawFd, bytes: &mut [u8]) -> io::Result<usize> {
    if bytes.is_empty() {
        return Ok(0);
    }
    loop {
        let mut fds = [
            libc::pollfd {
                fd: cancel,
                events: libc::POLLIN,
                revents: 0,
            },
            libc::pollfd {
                fd: input,
                events: libc::POLLIN,
                revents: 0,
            },
        ];
        // SAFETY: two initialized pollfd entries, and buf is writable for its length.
        let ready = unsafe { libc::poll(fds.as_mut_ptr(), fds.len() as libc::nfds_t, -1) };
        if ready < 0 {
            let error = io::Error::last_os_error();
            if error.kind() == io::ErrorKind::Interrupted {
                continue;
            }
            return Err(error);
        }
        if fds[0].revents != 0 {
            return Err(io::Error::new(
                io::ErrorKind::ConnectionAborted,
                "request intake stopped",
            ));
        }
        // SAFETY: bytes is a writable slice; the caller owns the socket's read side.
        let copied = unsafe {
            libc::recv(
                input,
                bytes.as_mut_ptr().cast(),
                bytes.len(),
                libc::MSG_DONTWAIT,
            )
        };
        if copied >= 0 {
            return Ok(copied as usize);
        }
        let error = io::Error::last_os_error();
        if !matches!(
            error.kind(),
            io::ErrorKind::WouldBlock | io::ErrorKind::Interrupted
        ) {
            return Err(error);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn preflight_needs_a_request_besides_the_readers_own_permit() {
        let inbox = Inbox::default();
        assert!(!inbox.backlogged());
        let reader = inbox.reserve(64).unwrap();
        assert!(!inbox.backlogged());
        let earlier = inbox.reserve(64).unwrap();
        assert!(inbox.backlogged());
        drop(earlier);
        assert!(!inbox.backlogged());
        let earlier = inbox.reserve(64).unwrap();
        inbox.stop();
        assert!(!inbox.backlogged());
        drop((earlier, reader));
    }

    use std::fs::File;
    use std::io::{BufReader, Write};
    use std::os::fd::{AsRawFd, OwnedFd};
    use std::sync::mpsc;
    use std::time::Duration;

    const DEADLINE: Duration = Duration::from_secs(2);

    fn head(number: u64, size: usize) -> Header {
        Header {
            request: super::super::Request {
                op: 4,
                args: [number; 8],
                size,
            },
            mode: 0,
            read_start: 0,
            received: 0,
            ring_end: None,
        }
    }

    fn packet<'a>(next: Next<'a>) -> Received<'a> {
        match next {
            Next::Ready(packet) => packet,
            Next::End(_) => panic!("expected a request"),
        }
    }

    #[test]
    fn intake_drains_owned_payloads_in_fifo_order_and_flushes_on_empty() {
        let inbox = Inbox::default();
        let (idle, wait_idle) = mpsc::channel();
        std::thread::scope(|scope| {
            let queue = &inbox;
            scope.spawn(move || {
                match wait_idle.recv_timeout(DEADLINE) {
                    Ok(()) => (),
                    Err(_) => {
                        queue.finish(InputEnd::Framing(
                            "renderer did not flush before waiting".into(),
                        ));
                        return;
                    }
                }
                for number in 0..512 {
                    let size = (number % 67) as usize;
                    let mut permit = queue.reserve(size).expect("reserved");
                    permit.prepare().expect("prepared");
                    permit.bytes.resize(size, number as u8);
                    assert!(permit.publish(head(number, size), 0));
                }
                queue.finish(InputEnd::Eof);
            });
            for number in 0..512 {
                let received = packet(inbox.next(|| {
                    let _ = idle.send(());
                }));
                let packet = received.packet.as_ref().unwrap();
                assert_eq!(packet.head.request.args[0], number);
                assert_eq!(packet.bytes, vec![number as u8; (number % 67) as usize]);
                assert!((1..=REQUESTS as u64).contains(&packet.depth));
            }
            assert!(matches!(inbox.next(|| {}), Next::End(InputEnd::Eof)));
        });
        let state = inbox.lock();
        assert_eq!((state.active, state.charged), (0, 0));
        assert!(state.free_bytes <= POOL_BYTES && state.free.len() <= POOL_VECS);
    }

    #[test]
    fn allocation_stays_charged_until_retirement_and_oversized_is_exclusive() {
        let inbox = Inbox::default();
        let permit = inbox.reserve(BYTES).unwrap();
        assert!(permit.publish(head(1, BYTES), 0));
        let active = packet(inbox.next(|| panic!("the queue was ready")));
        assert!(!Inbox::room(&inbox.lock(), 1));
        assert!(!Inbox::room(&inbox.lock(), BYTES + 1));
        drop(active);
        let oversized = inbox.reserve(BYTES + 1).unwrap();
        assert!(!Inbox::room(&inbox.lock(), 0));
        drop(oversized);
        let zero: Vec<_> = (0..REQUESTS).map(|_| inbox.reserve(0).unwrap()).collect();
        assert!(!Inbox::room(&inbox.lock(), 0));
        drop(zero);
        assert!(Inbox::room(&inbox.lock(), BYTES + 1));
    }

    #[test]
    fn stop_wakes_admission_waiters_and_an_interrupted_partial_read_returns_its_credit() {
        let inbox = Inbox::default();
        let mut held = inbox.reserve(BYTES).unwrap();
        let (entering, entered) = mpsc::channel();
        std::thread::scope(|scope| {
            let waiter = scope.spawn(|| {
                entering.send(()).unwrap();
                inbox.reserve(1).is_none()
            });
            let entered = entered.recv_timeout(DEADLINE);
            inbox.stop();
            assert!(entered.is_ok());
            assert!(waiter.join().unwrap());
        });
        held.bytes = vec![1, 2];
        drop(held);
        let state = inbox.lock();
        assert_eq!((state.active, state.charged), (0, 0));
    }

    #[test]
    fn a_truncated_socket_request_follows_all_valid_requests() {
        let (socket, mut client) = UnixStream::pair().unwrap();
        let file = File::from(OwnedFd::from(socket));
        let mut reader = Reader {
            input: BufReader::new(super::super::Input {
                file: &file,
                cancel: None,
            }),
            ring: None,
        };
        let inbox = Inbox::default();
        let mut header = [0; super::super::HEADER];
        header[..4].copy_from_slice(&super::super::MAGIC.to_le_bytes());
        header[4..8].copy_from_slice(&4u32.to_le_bytes());
        header[8..16].copy_from_slice(&4u64.to_le_bytes());
        client.write_all(&header).unwrap();
        client.write_all(&[1, 2, 3, 4]).unwrap();
        client.write_all(&header).unwrap();
        client.write_all(&[9]).unwrap();
        client.shutdown(Shutdown::Write).unwrap();
        receive(&mut reader, &inbox, None);
        let first = packet(inbox.next(|| panic!("first request was ready")));
        assert_eq!(first.packet.as_ref().unwrap().bytes, [1, 2, 3, 4]);
        assert!(matches!(
            inbox.next(|| panic!("failure was ready")),
            Next::End(InputEnd::Framing(_))
        ));
        drop(first);
        let state = inbox.lock();
        assert_eq!((state.active, state.charged), (0, 0));
    }

    #[test]
    fn cancellation_interrupts_a_socket_read_after_partial_input() {
        let (socket, mut client) = UnixStream::pair().unwrap();
        let (cancel, wake) = UnixStream::pair().unwrap();
        let (copied, saw_byte) = mpsc::channel();
        std::thread::scope(|scope| {
            let reader = scope.spawn(|| {
                let mut byte = [0];
                assert_eq!(
                    read(socket.as_raw_fd(), wake.as_raw_fd(), &mut byte).unwrap(),
                    1
                );
                copied.send(byte[0]).unwrap();
                read(socket.as_raw_fd(), wake.as_raw_fd(), &mut byte)
                    .unwrap_err()
                    .kind()
            });
            client.write_all(&[42]).unwrap();
            let result = saw_byte.recv_timeout(DEADLINE);
            cancel.shutdown(Shutdown::Write).unwrap();
            drop(client);
            assert_eq!(result.unwrap(), 42);
            assert_eq!(reader.join().unwrap(), io::ErrorKind::ConnectionAborted);
        });
    }
}
