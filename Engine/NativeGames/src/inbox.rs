// SPDX-License-Identifier: GPL-3.0-only
//! The queue between the threads of a game and the render thread of the same
//! process. A posted request changes hands with its bytes: those recorded by the
//! frontend are lent as they are and given back once used, everything else is
//! copied into a buffer of a small pool. Nobody waits for the render thread but
//! who asks for an answer, and who finds the queue full.
use crate::commands::Commands;
use crate::wire::{Request, COMMAND};
use std::collections::VecDeque;
use std::ffi::c_void;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Condvar, Mutex, MutexGuard, PoisonError};
use std::time::{Duration, Instant};

/// Requests and bytes in the queue or in hand. A larger request goes alone.
const REQUESTS: usize = 1024;
const BYTES: usize = 64 << 20;
const POOL_BYTES: usize = 8 << 20;
const POOL_VECS: usize = 16;
/// How long the render thread looks for the next request before it sleeps.
/// Requests of one frame follow each other within this, and waking a thread
/// costs the poster several microseconds.
const LOOK: Duration = Duration::from_micros(20);

/// A frontend's buffer and how to give it back.
#[derive(Clone, Copy)]
#[repr(C)]
pub(crate) struct Piece {
    pub bytes: *const c_void,
    pub length: usize,
    /// None: the bytes are the caller's, valid until the call returns.
    pub release: Option<unsafe extern "C" fn(*mut c_void)>,
    pub owner: *mut c_void,
}

/// A command buffer in the frontend's own memory. Nothing but the frontend knows
/// these addresses, and it wrote its last byte before it lent them.
pub(crate) struct Lent {
    records: Piece,
    inline: Piece,
}

// SAFETY: the bytes are immutable while lent, and a piece may be given back on
// any thread.
unsafe impl Send for Lent {}

impl Lent {
    /// SAFETY: both pieces have a release and are readable, unchanged, until it
    /// is called. The records' length is a multiple of COMMAND.
    pub unsafe fn new(records: Piece, inline: Piece) -> Self {
        debug_assert!(records.length.is_multiple_of(COMMAND));
        Self { records, inline }
    }

    pub fn commands(&self) -> Commands<'_> {
        // SAFETY: as promised to `new`; the borrow ends before the drop below.
        unsafe {
            Commands {
                records: slice(self.records.bytes.cast(), self.records.length / COMMAND),
                bytes: slice(self.inline.bytes.cast(), self.inline.length),
            }
        }
    }

    pub fn size(&self) -> usize {
        self.records.length + self.inline.length
    }
}

/// SAFETY: `count` readable values at `at`, unless it is zero.
unsafe fn slice<'a, T>(at: *const T, count: usize) -> &'a [T] {
    if count == 0 {
        &[]
    } else {
        unsafe { std::slice::from_raw_parts(at, count) }
    }
}

impl Drop for Lent {
    fn drop(&mut self) {
        for piece in [self.records, self.inline] {
            if let Some(release) = piece.release {
                // SAFETY: once per piece, after the last use of its bytes.
                unsafe { release(piece.owner) };
            }
        }
    }
}

pub(crate) enum Body {
    Copied(Vec<u8>),
    Lent(Lent),
}

impl Body {
    fn size(&self) -> usize {
        match self {
            Self::Copied(bytes) => bytes.len(),
            Self::Lent(lent) => lent.size(),
        }
    }
}

/// The value of a reply and how many bytes were written, or why not.
pub(crate) type Outcome = std::result::Result<(u64, usize), String>;

#[derive(Default)]
struct Slot {
    outcome: Mutex<Option<Outcome>>,
    ready: Condvar,
}

/// A caller that waits. It is answered exactly once, at the latest when this is
/// dropped, and does not return before: its output stays valid until then.
pub(crate) struct Ask {
    slot: Arc<Slot>,
    output: *mut u8,
    capacity: usize,
}

// SAFETY: the output belongs to the render thread until the caller is answered.
unsafe impl Send for Ask {}

impl Ask {
    pub fn answer(self, value: u64, reply: &[u8]) {
        let outcome = if reply.len() > self.capacity {
            Err("a reply longer than its place".into())
        } else {
            // SAFETY: the caller waits, and gave `capacity` writable bytes. They
            // may be memory the game writes too: no reference is made to them.
            if !reply.is_empty() {
                unsafe { std::ptr::copy(reply.as_ptr(), self.output, reply.len()) };
            }
            Ok((value, reply.len()))
        };
        self.settle(outcome);
    }

    pub fn refuse(self, reason: String) {
        self.settle(Err(reason));
    }

    fn settle(&self, outcome: Outcome) {
        let mut slot = (self.slot.outcome.lock()).unwrap_or_else(PoisonError::into_inner);
        if slot.is_none() {
            *slot = Some(outcome);
            self.slot.ready.notify_one();
        }
    }
}

impl Drop for Ask {
    fn drop(&mut self) {
        self.settle(Err("the renderer ended".into()));
    }
}

/// The waiting side of an `Ask`.
pub(crate) struct Waiter(Arc<Slot>);

impl Waiter {
    pub fn wait(self) -> Outcome {
        let mut slot = (self.0.outcome.lock()).unwrap_or_else(PoisonError::into_inner);
        loop {
            if let Some(outcome) = slot.take() {
                return outcome;
            }
            slot = (self.0.ready.wait(slot)).unwrap_or_else(PoisonError::into_inner);
        }
    }
}

/// SAFETY: `output` has `capacity` writable bytes until the waiter returned.
pub(crate) unsafe fn ask(output: *mut u8, capacity: usize) -> (Ask, Waiter) {
    let slot = Arc::new(Slot::default());
    let ask = Ask {
        slot: slot.clone(),
        output,
        capacity,
    };
    (ask, Waiter(slot))
}

pub(crate) struct Packet {
    pub request: Request,
    pub body: Body,
    pub ask: Option<Ask>,
    /// Profile time of the post, and the requests in the queue with this one.
    pub posted: u64,
    pub depth: u64,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum Order {
    /// End once everything queued is done.
    Close,
    /// The process ends: leave what is queued.
    Quit,
}

pub(crate) enum Next {
    Packet(Packet),
    Order(Order),
}

#[derive(Default)]
struct State {
    queue: VecDeque<Packet>,
    requests: usize,
    bytes: usize,
    free: Vec<Vec<u8>>,
    free_bytes: usize,
    order: Option<Order>,
    /// Why nothing is taken any more.
    closed: Option<String>,
    asleep: bool,
    full: usize,
}

#[derive(Default)]
pub(crate) struct Inbox {
    state: Mutex<State>,
    /// The queue's length, for a look without the lock.
    queued: AtomicUsize,
    work: Condvar,
    room: Condvar,
}

impl Inbox {
    fn lock(&self) -> MutexGuard<'_, State> {
        self.state.lock().unwrap_or_else(PoisonError::into_inner)
    }

    /// An empty buffer for `size` bytes.
    pub fn buffer(&self, size: usize) -> Vec<u8> {
        if size == 0 {
            return Vec::new();
        }
        let mut state = self.lock();
        let fit = (0..state.free.len())
            .filter(|&i| state.free[i].capacity() >= size)
            .min_by_key(|&i| state.free[i].capacity());
        if let Some(i) = fit {
            let bytes = state.free.swap_remove(i);
            state.free_bytes -= bytes.capacity();
            return bytes;
        }
        drop(state);
        Vec::with_capacity(size.next_power_of_two().max(256))
    }

    /// Takes the request over. The time spent waiting for room, or the reason
    /// it was refused: the packet is dropped then, and with it what it holds.
    pub fn post(&self, mut packet: Packet) -> std::result::Result<Duration, String> {
        let size = packet.body.size();
        let mut waited = Duration::ZERO;
        let mut state = self.lock();
        let room = |state: &State| {
            state.requests == 0
                || (state.requests < REQUESTS && size <= BYTES.saturating_sub(state.bytes))
        };
        if state.closed.is_none() && !room(&state) {
            let since = Instant::now();
            state.full += 1;
            while state.closed.is_none() && !room(&state) {
                state = (self.room.wait(state)).unwrap_or_else(PoisonError::into_inner);
            }
            state.full -= 1;
            waited = since.elapsed();
        }
        if let Some(reason) = &state.closed {
            let reason = reason.clone();
            drop(state);
            return Err(reason);
        }
        state.requests += 1;
        state.bytes += size;
        packet.depth = state.queue.len() as u64 + 1;
        state.queue.push_back(packet);
        self.queued.store(state.queue.len(), Ordering::Release);
        let wake = std::mem::replace(&mut state.asleep, false);
        drop(state);
        if wake {
            self.work.notify_one();
        }
        Ok(waited)
    }

    /// Render thread: the next request in order. `idle` runs once before the
    /// thread would wait.
    pub fn next(&self, mut idle: impl FnMut()) -> Next {
        let take = |state: &mut State| {
            if state.order == Some(Order::Quit) {
                return Some(Next::Order(Order::Quit));
            }
            if let Some(packet) = state.queue.pop_front() {
                self.queued.store(state.queue.len(), Ordering::Release);
                return Some(Next::Packet(packet));
            }
            state.order.map(Next::Order)
        };
        if let Some(next) = take(&mut self.lock()) {
            return next;
        }
        idle();
        let since = Instant::now();
        while self.queued.load(Ordering::Acquire) == 0 && since.elapsed() < LOOK {
            std::hint::spin_loop();
        }
        let mut state = self.lock();
        loop {
            if let Some(next) = take(&mut state) {
                state.asleep = false;
                return next;
            }
            state.asleep = true;
            state = (self.work.wait(state)).unwrap_or_else(PoisonError::into_inner);
        }
    }

    /// Render thread: the request is over. Its room and its buffer come back.
    pub fn done(&self, body: Body) {
        let size = body.size();
        // Lent bytes go back to their owner without the lock.
        let returned = match body {
            Body::Copied(bytes) => bytes,
            Body::Lent(lent) => {
                drop(lent);
                Vec::new()
            }
        };
        let mut state = self.lock();
        state.requests -= 1;
        state.bytes -= size;
        let capacity = returned.capacity();
        if capacity != 0
            && state.free.len() < POOL_VECS
            && state.free_bytes + capacity <= POOL_BYTES
        {
            let mut returned = returned;
            returned.clear();
            state.free_bytes += capacity;
            state.free.push(returned);
        }
        let waiting = state.full != 0;
        drop(state);
        if waiting {
            self.room.notify_all();
        }
    }

    pub fn order(&self, order: Order) {
        let mut state = self.lock();
        // Quit overrides a close under way, never the other way round.
        if state.order != Some(Order::Quit) {
            state.order = Some(order);
        }
        state.asleep = false;
        drop(state);
        self.work.notify_one();
    }

    /// Nothing is taken from here on. What is queued goes unanswered but for the
    /// callers that wait, and gives back what it holds.
    pub fn close(&self, reason: &str) {
        let mut state = self.lock();
        state.closed.get_or_insert_with(|| reason.into());
        let left = std::mem::take(&mut state.queue);
        self.queued.store(0, Ordering::Release);
        state.requests -= left.len();
        state.bytes -= left.iter().map(|packet| packet.body.size()).sum::<usize>();
        drop(state);
        self.room.notify_all();
        drop(left);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::AtomicU64;
    use std::thread;

    const WAIT: Duration = Duration::from_secs(5);

    fn request(number: u64, size: usize) -> Request {
        Request {
            op: 4,
            args: [number, 0, 0, 0, 0, 0, 0, 0],
            size,
        }
    }

    fn copied(number: u64, bytes: Vec<u8>) -> Packet {
        Packet {
            request: request(number, bytes.len()),
            body: Body::Copied(bytes),
            ask: None,
            posted: 0,
            depth: 0,
        }
    }

    /// A buffer of the frontend that counts how often it came back.
    struct Owner {
        bytes: Vec<u8>,
        back: AtomicUsize,
    }

    unsafe extern "C" fn give_back(owner: *mut c_void) {
        // SAFETY: every test keeps its owners until the inbox is gone.
        let owner = unsafe { &*owner.cast::<Owner>() };
        owner.back.fetch_add(1, Ordering::SeqCst);
    }

    fn piece(owner: &Owner) -> Piece {
        Piece {
            bytes: owner.bytes.as_ptr().cast(),
            length: owner.bytes.len(),
            release: Some(give_back),
            owner: std::ptr::from_ref(owner).cast_mut().cast(),
        }
    }

    fn take(inbox: &Inbox) -> Packet {
        match inbox.next(|| {}) {
            Next::Packet(packet) => packet,
            Next::Order(order) => panic!("unexpected {order:?}"),
        }
    }

    #[test]
    fn lent_bytes_are_the_frontends_and_come_back_once_after_use() {
        let owners = [(COMMAND * 2, 7u8), (5, 9)].map(|(length, fill)| Owner {
            bytes: vec![fill; length],
            back: AtomicUsize::new(0),
        });
        let lend = || {
            // SAFETY: the owners outlive the inbox and are never written.
            Body::Lent(unsafe { Lent::new(piece(&owners[0]), piece(&owners[1])) })
        };
        let back = || [0, 1].map(|i| owners[i].back.load(Ordering::SeqCst));
        let inbox = Inbox::default();
        inbox
            .post(Packet {
                body: lend(),
                ..copied(1, Vec::new())
            })
            .unwrap();
        let packet = take(&inbox);
        let Body::Lent(lent) = &packet.body else {
            panic!("copied")
        };
        let work = lent.commands();
        assert_eq!(work.records.as_ptr().cast(), owners[0].bytes.as_ptr());
        assert_eq!(work.bytes.as_ptr(), owners[1].bytes.as_ptr());
        assert_eq!((work.count(), work.size()), (2, COMMAND * 2 + 5));
        assert_eq!(back(), [0, 0]);
        inbox.done(packet.body);
        assert_eq!(back(), [1, 1]);
        // Refused, or left in the queue: given back as well.
        inbox
            .post(Packet {
                body: lend(),
                ..copied(2, Vec::new())
            })
            .unwrap();
        inbox.close("gone");
        assert_eq!(back(), [2, 2]);
        let refused = inbox.post(Packet {
            body: lend(),
            ..copied(3, Vec::new())
        });
        assert_eq!(refused, Err("gone".into()));
        assert_eq!(back(), [3, 3]);
    }

    #[test]
    fn requests_of_one_thread_keep_their_order_and_a_full_queue_waits() {
        const THREADS: u64 = 4;
        const EACH: u64 = 3000;
        let inbox = Inbox::default();
        let idle = AtomicU64::new(0);
        thread::scope(|scope| {
            for thread in 0..THREADS {
                let inbox = &inbox;
                scope.spawn(move || {
                    for i in 0..EACH {
                        let size = (i % 97) as usize;
                        let mut bytes = inbox.buffer(size);
                        bytes.resize(size, i as u8);
                        inbox.post(copied(thread << 32 | i, bytes)).unwrap();
                    }
                });
            }
            let mut next = [0; THREADS as usize];
            for _ in 0..THREADS * EACH {
                let Next::Packet(packet) = inbox.next(|| {
                    idle.fetch_add(1, Ordering::Relaxed);
                }) else {
                    panic!("ordered to end")
                };
                let number = packet.request.args[0];
                let (thread, i) = ((number >> 32) as usize, number & 0xffff_ffff);
                assert_eq!(i, next[thread]);
                next[thread] += 1;
                let Body::Copied(bytes) = &packet.body else {
                    panic!("lent")
                };
                assert_eq!(*bytes, vec![i as u8; (i % 97) as usize]);
                assert!((1..=REQUESTS as u64).contains(&packet.depth));
                inbox.done(packet.body);
            }
        });
        let state = inbox.lock();
        assert_eq!((state.requests, state.bytes, state.queue.len()), (0, 0, 0));
        assert!(state.free.len() <= POOL_VECS && state.free_bytes <= POOL_BYTES);
    }

    #[test]
    fn a_large_request_goes_alone_and_the_next_waits_for_it() {
        let inbox = Inbox::default();
        inbox.post(copied(1, vec![0; BYTES + 1])).unwrap();
        thread::scope(|scope| {
            let late = scope.spawn(|| inbox.post(copied(2, vec![1])).unwrap());
            thread::sleep(Duration::from_millis(20));
            let packet = take(&inbox);
            assert_eq!(packet.request.args[0], 1);
            thread::sleep(Duration::from_millis(20));
            assert!(!late.is_finished(), "in hand still counts");
            inbox.done(packet.body);
            assert!(late.join().unwrap() > Duration::from_millis(20));
        });
        assert_eq!(take(&inbox).request.args[0], 2);
    }

    #[test]
    fn callers_are_answered_once_and_also_when_the_renderer_ends() {
        let inbox = Inbox::default();
        let put = |number, output: &mut [u8]| {
            // SAFETY: the waiter below returns before the output goes.
            let (ask, waiter) = unsafe { ask(output.as_mut_ptr(), output.len()) };
            inbox
                .post(Packet {
                    ask: Some(ask),
                    ..copied(number, Vec::new())
                })
                .unwrap();
            waiter
        };
        let mut outputs = [[0u8; 4]; 5];
        let [a, b, c, d, e] = &mut outputs;
        let waiters = [put(1, a), put(2, b), put(3, c), put(4, d), put(5, e)];
        for number in 1..=4 {
            let mut packet = take(&inbox);
            let ask = packet.ask.take().unwrap();
            match number {
                1 => ask.answer(11, &[1, 2, 3]),
                2 => ask.answer(12, &[0; 5]),
                3 => ask.refuse("no".into()),
                _ => drop(ask),
            }
            inbox.done(packet.body);
        }
        inbox.close("lost");
        let [a, b, c, d, e] = waiters.map(Waiter::wait);
        assert_eq!(a, Ok((11, 3)));
        assert_eq!(b, Err("a reply longer than its place".into()));
        assert_eq!(c, Err("no".into()));
        assert_eq!([&d, &e], [&Err("the renderer ended".into()); 2]);
        assert_eq!(outputs[0], [1, 2, 3, 0]);
        assert_eq!(outputs[1], [0; 4]);
    }

    #[test]
    fn a_close_waits_for_the_queue_and_a_quit_does_not() {
        let inbox = Inbox::default();
        inbox.post(copied(1, Vec::new())).unwrap();
        inbox.order(Order::Close);
        inbox.done(take(&inbox).body);
        assert!(matches!(inbox.next(|| {}), Next::Order(Order::Close)));
        inbox.post(copied(2, Vec::new())).unwrap();
        inbox.order(Order::Quit);
        inbox.order(Order::Close);
        assert!(matches!(inbox.next(|| {}), Next::Order(Order::Quit)));
        // A sleeping render thread hears it, and so does a poster without room.
        let inbox = Inbox::default();
        thread::scope(|scope| {
            let sleeper = scope.spawn(|| matches!(inbox.next(|| {}), Next::Order(Order::Quit)));
            thread::sleep(Duration::from_millis(20));
            inbox.order(Order::Quit);
            assert!(sleeper.join().unwrap());
            for number in 0..REQUESTS as u64 {
                inbox.post(copied(number, Vec::new())).unwrap();
            }
            let poster = scope.spawn(|| inbox.post(copied(0, Vec::new())));
            thread::sleep(Duration::from_millis(20));
            assert!(!poster.is_finished());
            let since = Instant::now();
            inbox.close("over");
            assert_eq!(poster.join().unwrap(), Err("over".into()));
            assert!(since.elapsed() < WAIT);
        });
        assert_eq!(inbox.lock().requests, 0);
    }
}
