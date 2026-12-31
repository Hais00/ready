// SPDX-License-Identifier: GPL-3.0-only
//! Renderer-to-game event stream of an asynchronous session (op 59). Completion
//! and presentation threads queue records; one writer thread owns the socket, so
//! none of them ever waits for the game to read.
//!
//! In process there is no stream: each outcome is a call into the frontend, on
//! the thread that has it. The frontend locks for itself and never waits there.
use std::collections::VecDeque;
use std::fs::File;
use std::ffi::{c_char, c_void, CString};
use std::io::{self, Write};
use std::os::fd::{AsRawFd, OwnedFd};
use std::os::unix::net::UnixStream;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex, MutexGuard, PoisonError};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

const MAGIC: u32 = 0x31454e52;
const HEADER: usize = 40;
const PAYLOAD: usize = 16 << 20;
const REASON: usize = 1023;

const COMPLETED: u32 = 1;
const FAILED: u32 = 2;
const PACKET: u32 = 3;
const PRESENT_FAILED: u32 = 4;
const UNSHARED: u32 = 5;
const CREATED: u32 = 6;
const WRITTEN: u32 = 7;

/// Payloads up to this size are copied next to their headers, so a burst of
/// completions costs one write.
const BATCH: usize = 64 << 10;
/// How long a closing stream still waits for a game that stopped reading.
const LINGER: Duration = Duration::from_secs(2);
/// How often a blocked write looks at that limit.
const BLOCKED: Duration = Duration::from_millis(50);

struct Record {
    header: [u8; HEADER],
    payload: Vec<u8>,
}

impl Record {
    fn packet(&self) -> bool {
        self.header[4..8] == PACKET.to_le_bytes()
    }
}

#[derive(Default)]
struct Queue {
    records: VecDeque<Record>,
    /// Packets queued and not yet written.
    packets: usize,
    /// No more records will be accepted; the writer ends once the queue is empty.
    closing: Option<Instant>,
    /// The peer is gone or stopped reading: everything is discarded.
    dead: bool,
    /// The writer has returned.
    ended: bool,
}

#[derive(Default)]
struct Shared {
    local: Option<LocalEvents>,
    queue: Mutex<Queue>,
    /// A record was queued, or the stream is closing.
    queued: Condvar,
    /// A packet was written, or the writer stopped taking them.
    written: Condvar,
}

impl Shared {
    fn lock(&self) -> MutexGuard<'_, Queue> {
        self.queue.lock().unwrap_or_else(PoisonError::into_inner)
    }

    fn abandon(&self) {
        let mut queue = self.lock();
        queue.dead = true;
        queue.records.clear();
        queue.packets = 0;
        drop(queue);
        self.written.notify_all();
    }

    fn expired(&self) -> bool {
        (self.lock().closing).is_some_and(|at| at.elapsed() >= LINGER)
    }
}

/// Owns the renderer's end and the writer thread.
pub(crate) struct Events {
    shared: Arc<Shared>,
    writer: Option<JoinHandle<()>>,
}

#[derive(Clone)]
pub(crate) struct Sink {
    shared: Arc<Shared>,
}

/// RNMLocalEvents: the frontend of this process. The context and the functions
/// stay valid for the life of the process, and may be called from any thread.
#[derive(Clone, Copy)]
#[repr(C)]
pub(crate) struct LocalEvents {
    context: *mut c_void,
    /// Serial, reason or null, GPU time.
    completed: unsafe extern "C" fn(*mut c_void, u64, *const c_char, u64),
    /// Ticket, bytes the frontend frees with free(), length, GPU time, reason.
    packet: unsafe extern "C" fn(*mut c_void, u64, *mut c_void, usize, u64, *const c_char),
    /// Buffer, offset, length.
    written: unsafe extern "C" fn(*mut c_void, u64, u64, u64),
    /// Block, address, length.
    shared: unsafe extern "C" fn(*mut c_void, u64, *mut c_void, usize),
    unshared: unsafe extern "C" fn(*mut c_void, u64),
    /// Nothing more will be told: whatever is still owed failed for this reason.
    lost: unsafe extern "C" fn(*mut c_void, *const c_char),
}

// SAFETY: plain functions and a context the frontend shares between threads.
unsafe impl Send for LocalEvents {}
unsafe impl Sync for LocalEvents {}

fn reason(text: &[u8]) -> CString {
    CString::new(text).unwrap_or_else(|_| c"Native GPU work failed".to_owned())
}

impl LocalEvents {
    pub(crate) fn shared(&self, id: u64, address: usize, length: u64) {
        // SAFETY: see LocalEvents. The block is mapped until `unshared` returned.
        unsafe { (self.shared)(self.context, id, address as *mut c_void, length as usize) }
    }

    pub(crate) fn unshared(&self, id: u64) {
        // SAFETY: see LocalEvents.
        unsafe { (self.unshared)(self.context, id) }
    }

    pub(crate) fn lost(&self, text: &str) {
        let text = reason(text.as_bytes());
        // SAFETY: see LocalEvents. The text is borrowed for the call.
        unsafe { (self.lost)(self.context, text.as_ptr()) }
    }

    fn packet(&self, ticket: u64, gpu_ns: u64, bytes: &[u8]) {
        // SAFETY: a fresh allocation of this length, whose owner is the callee.
        unsafe {
            let copy = libc::malloc(bytes.len().max(1));
            if copy.is_null() {
                return self.refused(ticket, b"no memory for a PyroWave packet");
            }
            std::ptr::copy_nonoverlapping(bytes.as_ptr(), copy.cast(), bytes.len());
            let none = std::ptr::null();
            (self.packet)(self.context, ticket, copy, bytes.len(), gpu_ns, none);
        }
    }

    fn refused(&self, ticket: u64, text: &[u8]) {
        let (text, none) = (reason(text), std::ptr::null_mut());
        // SAFETY: see LocalEvents. The text is borrowed for the call.
        unsafe { (self.packet)(self.context, ticket, none, 0, 0, text.as_ptr()) }
    }

    fn tell(&self, kind: u32, serial: u64, value: u64, payload: &[u8]) {
        // SAFETY: see LocalEvents. The texts are borrowed for each call.
        unsafe {
            match kind {
                COMPLETED => (self.completed)(self.context, serial, std::ptr::null(), value),
                FAILED => (self.completed)(self.context, serial, reason(payload).as_ptr(), 0),
                PRESENT_FAILED => self.refused(serial, payload),
                WRITTEN => (self.written)(self.context, serial, value, crate::wire::u64le(payload)),
                UNSHARED => self.unshared(serial),
                // A creation is answered to the thread that asks, and never posted.
                _ => debug_assert!(false, "event {kind} in process"),
            }
        }
    }
}

impl Events {
    pub(crate) fn local(events: LocalEvents) -> Self {
        Self {
            shared: Arc::new(Shared {
                local: Some(events),
                ..Shared::default()
            }),
            writer: None,
        }
    }
}

impl Events {
    /// Op 59: make the socket pair, pass one end over `out` with the one-byte
    /// reply of op 57 (see wire.rs Ring::establish), start the writer.
    /// Ok(None): not available, a 0 byte was sent.
    pub fn open(out: &mut File) -> io::Result<Option<Self>> {
        // The writer exists before the game gets its end: a reply of 1 is a promise.
        let made = UnixStream::pair().and_then(|(ours, theirs)| {
            let events = Self::start(ours)?;
            Ok((events, OwnedFd::from(theirs)))
        });
        let Ok((events, theirs)) = made else {
            out.write_all(&[0])?;
            return Ok(None);
        };
        if send_descriptor(out, &theirs) {
            Ok(Some(events))
        } else {
            // A failed one-byte send has no partial ancillary message.
            out.write_all(&[0])?;
            Ok(None)
        }
    }

    #[cfg(test)]
    pub fn over(stream: UnixStream) -> Self {
        Self::start(stream).expect("event writer")
    }

    fn start(stream: UnixStream) -> io::Result<Self> {
        // The renderer is linked into a C++ client: a closed peer must be an
        // error here, not SIGPIPE.
        #[cfg(target_os = "macos")]
        {
            let on: libc::c_int = 1;
            // SAFETY: a live socket and a correctly sized option value.
            let set = unsafe {
                libc::setsockopt(
                    stream.as_raw_fd(),
                    libc::SOL_SOCKET,
                    libc::SO_NOSIGPIPE,
                    (&on as *const libc::c_int).cast(),
                    std::mem::size_of_val(&on) as libc::socklen_t,
                )
            };
            if set != 0 {
                return Err(io::Error::last_os_error());
            }
        }
        stream.set_write_timeout(Some(BLOCKED))?;
        let shared = Arc::new(Shared::default());
        let writer = std::thread::Builder::new()
            .name("ready-events".into())
            .spawn({
                let shared = Arc::clone(&shared);
                move || write_records(&shared, stream)
            })?;
        Ok(Self {
            shared,
            writer: Some(writer),
        })
    }

    pub fn sink(&self) -> Sink {
        Sink {
            shared: Arc::clone(&self.shared),
        }
    }
}

impl Drop for Events {
    fn drop(&mut self) {
        self.shared.lock().closing = Some(Instant::now());
        self.shared.queued.notify_all();
        self.shared.written.notify_all();
        // The write timeout bounds this: the writer gives up LINGER after now.
        if let Some(writer) = self.writer.take() {
            let _ = writer.join();
        }
    }
}

fn write_records(shared: &Shared, mut stream: UnixStream) {
    let mut batch = Vec::with_capacity(BATCH);
    loop {
        let records = {
            let mut queue = shared.lock();
            while queue.records.is_empty() && queue.closing.is_none() && !queue.dead {
                queue = (shared.queued.wait(queue)).unwrap_or_else(PoisonError::into_inner);
            }
            if queue.records.is_empty() || queue.dead {
                queue.ended = true;
                drop(queue);
                shared.written.notify_all();
                return;
            }
            std::mem::take(&mut queue.records)
        };
        let mut packets = 0;
        let mut ok = true;
        for record in records {
            packets += usize::from(record.packet());
            batch.extend_from_slice(&record.header);
            if record.payload.len() <= BATCH {
                batch.extend_from_slice(&record.payload);
                if batch.len() < BATCH {
                    continue;
                }
                ok = send(shared, &mut stream, &batch);
            } else {
                ok =
                    send(shared, &mut stream, &batch) && send(shared, &mut stream, &record.payload);
            }
            batch.clear();
            if !ok {
                break;
            }
        }
        ok = ok && send(shared, &mut stream, &batch);
        batch.clear();
        if !ok {
            // Peer closed (the game ended) or stopped reading while closing.
            shared.abandon();
        } else if packets != 0 {
            let mut queue = shared.lock();
            queue.packets = queue.packets.saturating_sub(packets);
            drop(queue);
            shared.written.notify_all();
        }
    }
}

fn send(shared: &Shared, stream: &mut UnixStream, mut bytes: &[u8]) -> bool {
    while !bytes.is_empty() {
        match stream.write(bytes) {
            Ok(0) => return false,
            Ok(n) => bytes = &bytes[n..],
            Err(error)
                if matches!(
                    error.kind(),
                    io::ErrorKind::WouldBlock
                        | io::ErrorKind::TimedOut
                        | io::ErrorKind::Interrupted
                ) => {}
            Err(_) => return false,
        }
        // Also after a partial write: a peer that trickles must not hold Drop.
        if !bytes.is_empty() && shared.expired() {
            return false;
        }
    }
    true
}

fn send_descriptor(out: &File, fd: &OwnedFd) -> bool {
    let mut ready = [1u8];
    let mut data = libc::iovec {
        iov_base: ready.as_mut_ptr().cast(),
        iov_len: ready.len(),
    };
    // Align control storage for cmsghdr and limit its advertised size to
    // exactly one descriptor.
    let mut control = [0usize; 8];
    // SAFETY: the message refers only to the locals above, which outlive the call.
    unsafe {
        let mut msg: libc::msghdr = std::mem::zeroed();
        msg.msg_iov = &mut data;
        msg.msg_iovlen = 1;
        msg.msg_control = control.as_mut_ptr().cast();
        let size = std::mem::size_of::<libc::c_int>() as u32;
        msg.msg_controllen = libc::CMSG_SPACE(size) as _;
        let header = libc::CMSG_FIRSTHDR(&msg);
        (*header).cmsg_len = libc::CMSG_LEN(size) as _;
        (*header).cmsg_level = libc::SOL_SOCKET;
        (*header).cmsg_type = libc::SCM_RIGHTS;
        libc::CMSG_DATA(header)
            .cast::<libc::c_int>()
            .write_unaligned(fd.as_raw_fd());
        loop {
            let sent = libc::sendmsg(out.as_raw_fd(), &msg, 0);
            if sent >= 0 || io::Error::last_os_error().kind() != io::ErrorKind::Interrupted {
                break sent == 1;
            }
        }
    }
}

impl Sink {
    pub fn completed(&self, serial: u64, gpu_ns: u64) {
        self.push(COMPLETED, serial, gpu_ns, Vec::new());
    }

    pub fn failed(&self, serial: u64, reason: &str) {
        self.push(FAILED, serial, 0, bounded(reason));
    }

    pub fn packet(&self, ticket: u64, gpu_ns: u64, bytes: &[u8]) {
        if bytes.len() > PAYLOAD {
            return self.present_failed(ticket, "packet exceeds the event limit");
        }
        match &self.shared.local {
            Some(local) => local.packet(ticket, gpu_ns, bytes),
            None => self.push(PACKET, ticket, gpu_ns, bytes.to_vec()),
        }
    }

    pub fn present_failed(&self, ticket: u64, reason: &str) {
        self.push(PRESENT_FAILED, ticket, 0, bounded(reason));
    }

    /// The outcome of op 66: the new handle with what the client asks about it,
    /// or no handle and the reason. In no order relative to any other record.
    pub fn created(&self, request: u64, handle: u64, outcome: std::result::Result<Vec<u8>, &str>) {
        match outcome {
            Ok(answer) => self.push(CREATED, request, handle, answer),
            Err(reason) => self.push(CREATED, request, 0, bounded(reason)),
        }
    }

    /// GPU work writes these bytes of a buffer with a twin. Queued when the work is encoded,
    /// so ahead of its completion.
    pub fn written(&self, buffer: u64, offset: u64, length: u64) {
        self.push(WRITTEN, buffer, offset, length.to_le_bytes().to_vec());
    }

    pub fn unshared(&self, id: u64) {
        self.push(UNSHARED, id, 0, Vec::new());
    }

    /// Waits while `limit` packets are queued and unwritten, so a game that reads
    /// slowly holds back the presenter instead of growing this queue. Returns at
    /// once when the stream is closing or gone. Only for the thread that may wait.
    pub(crate) fn wait_for_room(&self, limit: usize) {
        if self.shared.local.is_some() {
            return; // Nothing is queued: the frontend took the packet.
        }
        let mut queue = self.shared.lock();
        while queue.packets >= limit && queue.closing.is_none() && !queue.dead && !queue.ended {
            queue = (self.shared.written.wait(queue)).unwrap_or_else(PoisonError::into_inner);
        }
    }

    fn push(&self, kind: u32, serial: u64, value: u64, payload: Vec<u8>) {
        if let Some(local) = &self.shared.local {
            return local.tell(kind, serial, value, &payload);
        }
        let mut header = [0; HEADER];
        header[..4].copy_from_slice(&MAGIC.to_le_bytes());
        header[4..8].copy_from_slice(&kind.to_le_bytes());
        header[8..16].copy_from_slice(&serial.to_le_bytes());
        header[16..24].copy_from_slice(&value.to_le_bytes());
        header[32..].copy_from_slice(&(payload.len() as u64).to_le_bytes());
        let mut queue = self.shared.lock();
        if queue.dead || queue.ended || queue.closing.is_some() {
            return;
        }
        queue.packets += usize::from(kind == PACKET);
        queue.records.push_back(Record { header, payload });
        drop(queue);
        self.shared.queued.notify_one();
    }
}

fn bounded(reason: &str) -> Vec<u8> {
    let mut end = reason.len().min(REASON);
    while !reason.is_char_boundary(end) {
        end -= 1;
    }
    reason.as_bytes()[..end].to_vec()
}

/// Exactly one outcome for a serial, whatever happens to the closure that owns it.
pub(crate) struct Receipt {
    sink: Sink,
    serial: u64,
    done: Arc<AtomicU64>,
    finished: bool,
}

impl Receipt {
    pub fn new(sink: Sink, serial: u64, done: Arc<AtomicU64>) -> Self {
        Self {
            sink,
            serial,
            done,
            finished: false,
        }
    }

    pub fn finish(mut self, result: std::result::Result<u64, String>) {
        self.report(result);
    }

    fn report(&mut self, result: std::result::Result<u64, String>) {
        self.finished = true;
        // Before the event: a reader that saw it must find the serial done.
        self.done.fetch_max(self.serial, Ordering::Release);
        match result {
            Ok(gpu_ns) => self.sink.completed(self.serial, gpu_ns),
            Err(reason) => self.sink.failed(self.serial, &reason),
        }
    }
}

impl Drop for Receipt {
    fn drop(&mut self) {
        if !self.finished {
            self.report(Err("submission abandoned".into()));
        }
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;
    use std::io::Read;

    /// What a frontend of this process heard, in order: the event, three numbers
    /// and its bytes or reason.
    #[derive(Default)]
    pub(crate) struct Heard {
        pub done: Arc<AtomicU64>,
        pub seen: Mutex<Vec<(&'static str, u64, u64, u64, Vec<u8>)>>,
    }

    impl Heard {
        fn note(context: *mut c_void, what: &'static str, a: u64, b: u64, c: u64, bytes: Vec<u8>) {
            // SAFETY: every test keeps its Heard until the events are gone.
            let heard = unsafe { &*context.cast::<Self>() };
            let mut seen = heard.seen.lock().unwrap_or_else(PoisonError::into_inner);
            seen.push((what, a, b, c, bytes));
        }

        /// SAFETY: a null pointer or a C string.
        unsafe fn text(text: *const c_char) -> Vec<u8> {
            if text.is_null() {
                return Vec::new();
            }
            unsafe { std::ffi::CStr::from_ptr(text) }.to_bytes().to_vec()
        }

        pub(crate) fn events(&self) -> LocalEvents {
            unsafe extern "C" fn completed(
                context: *mut c_void,
                serial: u64,
                error: *const c_char,
                ns: u64,
            ) {
                let done = unsafe { &*context.cast::<Heard>() }.done.load(Ordering::Acquire);
                Heard::note(context, "completed", serial, ns, done, unsafe { Heard::text(error) });
            }
            unsafe extern "C" fn packet(
                context: *mut c_void,
                ticket: u64,
                bytes: *mut c_void,
                length: usize,
                ns: u64,
                error: *const c_char,
            ) {
                let body = if bytes.is_null() {
                    unsafe { Heard::text(error) }
                } else {
                    assert!(error.is_null());
                    let body = unsafe { std::slice::from_raw_parts(bytes.cast::<u8>(), length) };
                    let body = body.to_vec();
                    // The frontend is C: this is how it gives them back.
                    unsafe { libc::free(bytes) };
                    body
                };
                Heard::note(context, "packet", ticket, ns, length as u64, body);
            }
            unsafe extern "C" fn written(context: *mut c_void, a: u64, b: u64, c: u64) {
                Heard::note(context, "written", a, b, c, Vec::new());
            }
            unsafe extern "C" fn shared(context: *mut c_void, a: u64, at: *mut c_void, n: usize) {
                Heard::note(context, "shared", a, at as u64, n as u64, Vec::new());
            }
            unsafe extern "C" fn unshared(context: *mut c_void, a: u64) {
                Heard::note(context, "unshared", a, 0, 0, Vec::new());
            }
            unsafe extern "C" fn lost(context: *mut c_void, text: *const c_char) {
                Heard::note(context, "lost", 0, 0, 0, unsafe { Heard::text(text) });
            }
            LocalEvents {
                context: std::ptr::from_ref(self).cast_mut().cast(),
                completed,
                packet,
                written,
                shared,
                unshared,
                lost,
            }
        }

        pub(crate) fn take(&self) -> Vec<(&'static str, u64, u64, u64, Vec<u8>)> {
            std::mem::take(&mut *self.seen.lock().unwrap_or_else(PoisonError::into_inner))
        }
    }

    #[test]
    fn in_process_outcomes_are_calls_and_done_is_published_first() {
        let heard = Heard::default();
        let events = Events::local(heard.events());
        assert!(events.writer.is_none());
        let sink = events.sink();
        let done = heard.done.clone();
        Receipt::new(sink.clone(), 1, done.clone()).finish(Ok(111));
        Receipt::new(sink.clone(), 2, done.clone()).finish(Err("fail".into()));
        drop(Receipt::new(sink.clone(), 3, done));
        sink.packet(1, 420, &[1, 2, 3]);
        sink.present_failed(2, "late");
        sink.written(9, 256, 512);
        sink.unshared(4);
        sink.wait_for_room(0);
        assert!(sink.shared.lock().records.is_empty());
        let abandoned = b"submission abandoned".to_vec();
        assert_eq!(
            heard.take(),
            [
                ("completed", 1, 111, 1, vec![]),
                ("completed", 2, 0, 2, b"fail".to_vec()),
                ("completed", 3, 0, 3, abandoned),
                ("packet", 1, 420, 3, vec![1, 2, 3]),
                ("packet", 2, 0, 0, b"late".to_vec()),
                ("written", 9, 256, 512, vec![]),
                ("unshared", 4, 0, 0, vec![]),
            ]
        );
    }

    /// One record as the game reads it: kind, serial, value, extra, payload.
    pub(crate) fn read_record(stream: &mut UnixStream) -> Option<(u32, u64, u64, u64, Vec<u8>)> {
        let mut header = [0; HEADER];
        stream.read_exact(&mut header).ok()?;
        let word = |at: usize| u64::from_le_bytes(header[at..at + 8].try_into().unwrap());
        assert_eq!(header[..4], MAGIC.to_le_bytes());
        let kind = u32::from_le_bytes(header[4..8].try_into().unwrap());
        let mut payload = vec![0; usize::try_from(word(32)).unwrap()];
        stream.read_exact(&mut payload).unwrap();
        Some((kind, word(8), word(16), word(24), payload))
    }

    fn pair() -> (Events, UnixStream) {
        let (ours, theirs) = UnixStream::pair().unwrap();
        theirs
            .set_read_timeout(Some(Duration::from_secs(10)))
            .unwrap();
        (Events::over(ours), theirs)
    }

    #[test]
    fn header_bytes() {
        let (events, mut game) = pair();
        events.sink().completed(0x0102, 0x0304);
        let mut raw = [0; HEADER];
        game.read_exact(&mut raw).unwrap();
        let mut expected = [0; HEADER];
        expected[..8].copy_from_slice(&[0x52, 0x4e, 0x45, 0x31, 1, 0, 0, 0]);
        expected[8..10].copy_from_slice(&[2, 1]);
        expected[16..18].copy_from_slice(&[4, 3]);
        assert_eq!(raw, expected);

        let sink = events.sink();
        sink.failed(2, "lost");
        sink.present_failed(3, &"é".repeat(600));
        sink.unshared(4);
        sink.packet(5, 6, &[7; 9]);
        drop(events);
        assert_eq!(
            read_record(&mut game),
            Some((FAILED, 2, 0, 0, b"lost".to_vec()))
        );
        let (kind, ticket, .., reason) = read_record(&mut game).unwrap();
        assert_eq!((kind, ticket, reason.len()), (PRESENT_FAILED, 3, 1022));
        assert!(std::str::from_utf8(&reason).is_ok());
        assert_eq!(read_record(&mut game), Some((UNSHARED, 4, 0, 0, vec![])));
        assert_eq!(read_record(&mut game), Some((PACKET, 5, 6, 0, vec![7; 9])));
        assert_eq!(read_record(&mut game), None);
    }

    #[test]
    fn several_threads_keep_their_own_order() {
        let (events, mut game) = pair();
        let threads: Vec<_> = (0..4u64)
            .map(|thread| {
                let sink = events.sink();
                std::thread::spawn(move || {
                    for i in 0..500 {
                        sink.completed(thread << 32 | i, i);
                    }
                })
            })
            .collect();
        let mut next = [0u64; 4];
        for _ in 0..2000 {
            let (kind, serial, value, ..) = read_record(&mut game).unwrap();
            let thread = (serial >> 32) as usize;
            assert_eq!((kind, serial & 0xffff_ffff), (COMPLETED, next[thread]));
            assert_eq!(value, next[thread]);
            next[thread] += 1;
        }
        for thread in threads {
            thread.join().unwrap();
        }
    }

    #[test]
    fn large_packets_reach_a_slow_reader_whole() {
        let (events, mut game) = pair();
        let sink = events.sink();
        let reader = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(300));
            (0..6u64)
                .map(|_| read_record(&mut game).unwrap())
                .collect::<Vec<_>>()
        });
        let packets: Vec<Vec<u8>> = (0..3u64)
            .map(|ticket| (0..4 << 20).map(|i| (i as u64 + ticket) as u8).collect())
            .collect();
        let began = Instant::now();
        for (ticket, bytes) in (0..).zip(packets) {
            sink.packet(ticket, 1, &bytes);
            sink.completed(ticket, 0);
        }
        // Queueing never waits for the reader.
        assert!(began.elapsed() < Duration::from_millis(150));
        sink.wait_for_room(1);
        assert_eq!(sink.shared.lock().packets, 0);
        for (i, record) in reader.join().unwrap().into_iter().enumerate() {
            let ticket = i as u64 / 2;
            assert_eq!(record.1, ticket);
            if i % 2 == 0 {
                assert_eq!((record.0, record.4.len()), (PACKET, 4 << 20));
                assert!(record
                    .4
                    .iter()
                    .enumerate()
                    .all(|(i, &b)| b == (i as u64 + ticket) as u8));
            } else {
                assert_eq!(record.0, COMPLETED);
            }
        }
    }

    #[test]
    fn a_closed_peer_is_discarded_quietly() {
        let (events, game) = pair();
        drop(game);
        let sink = events.sink();
        for ticket in 0..100 {
            sink.packet(ticket, 0, &vec![0; 1 << 20]);
            sink.wait_for_room(3);
        }
        let began = Instant::now();
        drop(events);
        sink.completed(1, 0);
        sink.wait_for_room(0);
        assert!(began.elapsed() < Duration::from_secs(1));
    }

    #[test]
    fn closing_is_bounded_when_the_peer_stops_reading() {
        let (events, game) = pair();
        events.sink().packet(1, 0, &vec![0; 8 << 20]);
        let began = Instant::now();
        drop(events);
        assert!(began.elapsed() >= LINGER);
        assert!(began.elapsed() < LINGER + Duration::from_secs(1));
        drop(game);
    }

    #[test]
    fn a_receipt_reports_exactly_once() {
        let (events, mut game) = pair();
        let done = Arc::new(AtomicU64::new(0));
        Receipt::new(events.sink(), 1, done.clone()).finish(Ok(9));
        Receipt::new(events.sink(), 2, done.clone()).finish(Err("bad".into()));
        let dropped = Receipt::new(events.sink(), 3, done.clone());
        let closure = move || dropped.finish(Ok(0));
        drop(closure);
        assert_eq!(done.load(Ordering::Acquire), 3);
        drop(events);
        assert_eq!(read_record(&mut game), Some((COMPLETED, 1, 9, 0, vec![])));
        assert_eq!(
            read_record(&mut game),
            Some((FAILED, 2, 0, 0, b"bad".to_vec()))
        );
        assert_eq!(
            read_record(&mut game),
            Some((FAILED, 3, 0, 0, b"submission abandoned".to_vec()))
        );
        assert_eq!(read_record(&mut game), None);
    }

    #[test]
    fn done_is_published_before_the_event_is_readable() {
        let (events, mut game) = pair();
        let done = Arc::new(AtomicU64::new(0));
        let writer = std::thread::spawn({
            let (sink, done) = (events.sink(), done.clone());
            move || {
                for serial in 1..=2000 {
                    Receipt::new(sink.clone(), serial, done.clone()).finish(Ok(0));
                }
            }
        });
        for serial in 1..=2000 {
            assert_eq!(read_record(&mut game).unwrap().1, serial);
            assert!(done.load(Ordering::Acquire) >= serial);
        }
        writer.join().unwrap();
        // An older serial that reports late cannot move it back.
        Receipt::new(events.sink(), 7, done.clone()).finish(Ok(0));
        assert_eq!(done.load(Ordering::Acquire), 2000);
    }

    #[test]
    fn open_passes_the_reading_end() {
        use std::os::fd::FromRawFd;
        let (reply, client) = UnixStream::pair().unwrap();
        let mut out = File::from(OwnedFd::from(reply));
        let events = Events::open(&mut out).unwrap().unwrap();
        let mut ready = [0u8];
        let mut data = libc::iovec {
            iov_base: ready.as_mut_ptr().cast(),
            iov_len: 1,
        };
        let mut control = [0usize; 8];
        // SAFETY: the message refers only to these locals; the received
        // descriptor is new and owned by the stream made from it.
        let mut game = unsafe {
            let mut msg: libc::msghdr = std::mem::zeroed();
            msg.msg_iov = &mut data;
            msg.msg_iovlen = 1;
            msg.msg_control = control.as_mut_ptr().cast();
            msg.msg_controllen = std::mem::size_of_val(&control) as _;
            assert_eq!(libc::recvmsg(client.as_raw_fd(), &mut msg, 0), 1);
            let header = libc::CMSG_FIRSTHDR(&msg);
            assert!(!header.is_null());
            assert_eq!((*header).cmsg_type, libc::SCM_RIGHTS);
            let fd = libc::CMSG_DATA(header)
                .cast::<libc::c_int>()
                .read_unaligned();
            UnixStream::from_raw_fd(fd)
        };
        assert_eq!(ready, [1]);
        events.sink().completed(1, 2);
        drop(events);
        assert_eq!(read_record(&mut game), Some((COMPLETED, 1, 2, 0, vec![])));
        assert_eq!(read_record(&mut game), None);
    }
}
