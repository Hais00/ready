// SPDX-License-Identifier: GPL-3.0-only
//! The renderer inside the game's own process.
//!
//! It is the renderer of the separate process, behind a queue instead of a
//! socket: one render thread runs the same requests in the same order, posted
//! work is answered by the same events, and here an event is a call into the
//! frontend. What needs no place in that order, above all creation, is answered
//! on the thread that asks (maker.rs).
//!
//! Three rules hold at this border. No Rust reference is made to memory the game
//! can write: such bytes are copied through raw pointers first. No pointer
//! outlives its call, except a lent command buffer, which is given back once
//! encoded. And no panic crosses: it is caught here and ends the session as a
//! lost device, with every outcome still owed reported as failed.
use super::*;
use crate::inbox::{self, Body, Inbox, Lent, Next, Order, Packet, Piece};
use crate::resources::{maker, Renderer};
use crate::wire::{self, Request};
use std::ffi::c_void;
use std::mem::ManuallyDrop;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::path::PathBuf;
use std::ptr;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex, OnceLock, PoisonError, RwLock};
use std::thread::JoinHandle;

const OK: i32 = 0;
const FAILED: i32 = 1;
/// Work is over, and memory the client still maps stays until the process ends.
const HELD: i32 = 1;
const UNDRAINED: i32 = 2;
/// The length of the message buffers of this interface.
const MESSAGE: usize = 1024;
/// A driver compiles and translates on the calling thread, however deep it goes.
const STACK: usize = 8 << 20;
const DRAIN: Duration = Duration::from_secs(10);
const TEARDOWN: Duration = Duration::from_secs(30);
/// The end of a process waits no longer than this for the card.
const EXIT_DRAIN: Duration = Duration::from_secs(2);

/// RNMLocalTotals: totals since the session began.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
pub struct Totals {
    /// Requests answered to a caller that waited, posted ones, and creations
    /// answered on the asking thread and in their turn.
    asked: u64,
    posted: u64,
    ahead: u64,
    turned: u64,
    submitted: u64,
    presented: u64,
    /// Posted requests that failed on the render thread. What failed later, or was
    /// refused to its caller, is told by an event or by the answer.
    failed: u64,
    /// Bytes handed over as they lay, copied into requests, and copied back.
    lent_bytes: u64,
    copied_bytes: u64,
    returned_bytes: u64,
    /// Waits for room in the queue, and of submissions in the queue.
    room_ns: u64,
    queue_ns: u64,
}

#[derive(Default)]
struct Counters {
    asked: AtomicU64,
    posted: AtomicU64,
    ahead: AtomicU64,
    turned: AtomicU64,
    submitted: AtomicU64,
    presented: AtomicU64,
    failed: AtomicU64,
    lent_bytes: AtomicU64,
    copied_bytes: AtomicU64,
    returned_bytes: AtomicU64,
    room_ns: AtomicU64,
    queue_ns: AtomicU64,
}

impl Counters {
    fn add(counter: &AtomicU64, value: u64) {
        counter.fetch_add(value, Ordering::Relaxed);
    }

    fn totals(&self) -> Totals {
        let read = |counter: &AtomicU64| counter.load(Ordering::Relaxed);
        Totals {
            asked: read(&self.asked),
            posted: read(&self.posted),
            ahead: read(&self.ahead),
            turned: read(&self.turned),
            submitted: read(&self.submitted),
            presented: read(&self.presented),
            failed: read(&self.failed),
            lent_bytes: read(&self.lent_bytes),
            copied_bytes: read(&self.copied_bytes),
            returned_bytes: read(&self.returned_bytes),
            room_ns: read(&self.room_ns),
            queue_ns: read(&self.queue_ns),
        }
    }
}

/// How the render thread ended.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Ending {
    /// Everything was given back.
    Clean,
    /// The GPU is idle. Memory the client maps, and what holds it, stays.
    Held,
    /// The GPU may still be running.
    Undrained,
}

/// What the callers' threads and the render thread share.
struct Shared {
    inbox: Inbox,
    counters: Counters,
    /// None before the device is ready and once the session ends.
    maker: RwLock<Option<Arc<maker::Maker>>>,
    /// Op 1, and the constants of ops 16 and 24.
    facts: OnceLock<Facts>,
    /// The first posted request that failed. Later ones may depend on it.
    broken: OnceLock<String>,
    ended: Mutex<Option<Ending>>,
    end: Condvar,
}

struct Facts {
    info: Vec<u8>,
    capabilities: u64,
    route: u64,
    argument_limits: u64,
    threadgroup_memory: u64,
}

impl Facts {
    fn of(renderer: &Renderer) -> Self {
        Self {
            info: renderer.info().to_vec(),
            capabilities: wire::capabilities_here(renderer.twins.allowed),
            route: u64::from(renderer.output.mode()),
            argument_limits: renderer.argument_limits(),
            threadgroup_memory: u64::from(renderer.device.max_threadgroup_memory_length()),
        }
    }
}

impl Shared {
    fn new() -> Self {
        Self {
            inbox: Inbox::default(),
            counters: Counters::default(),
            maker: RwLock::new(None),
            facts: OnceLock::new(),
            broken: OnceLock::new(),
            ended: Mutex::new(None),
            end: Condvar::new(),
        }
    }

    fn maker(&self) -> Option<Arc<maker::Maker>> {
        (self.maker.read())
            .unwrap_or_else(PoisonError::into_inner)
            .clone()
    }

    fn set_maker(&self, maker: Option<Arc<maker::Maker>>) {
        *self.maker.write().unwrap_or_else(PoisonError::into_inner) = maker;
    }

    fn finish(&self, ending: Ending) {
        *self.ended.lock().unwrap_or_else(PoisonError::into_inner) = Some(ending);
        self.end.notify_all();
    }

    fn wait_ended(&self, limit: Duration) -> Option<Ending> {
        let ended = self.ended.lock().unwrap_or_else(PoisonError::into_inner);
        let (ended, _) = (self.end)
            .wait_timeout_while(ended, limit, |ended| ended.is_none())
            .unwrap_or_else(PoisonError::into_inner);
        *ended
    }

    /// The constants of the device, known since the session began.
    fn fact(&self, op: u32, a: [u64; 8]) -> Option<(u64, &[u8])> {
        let facts = self.facts.get()?;
        match (op, a) {
            (1, _) => Some((facts.capabilities, &facts.info)),
            (16, _) => Some((facts.route, &[])),
            (24, [0, 2, 0, 0, 0, 0, 0, 0]) => Some((facts.argument_limits, &[])),
            (47, [0, ..]) => Some((facts.threadgroup_memory, &[])),
            _ => None,
        }
    }

    /// Creation on this thread, or None where the request has to take its turn.
    fn ahead(&self, request: &Request, payload: &[u8]) -> Result<Option<maker::Answer>> {
        let (op, a) = (request.op, request.args);
        let compiles = maker::Maker::compiles(op);
        if !compiles && !maker::Maker::makes(op) {
            return Ok(None);
        }
        let Some(maker) = self.maker() else {
            return Ok(None);
        };
        if let Some(reason) = self.broken.get() {
            return Err(reason.clone().into());
        }
        let start = profile::now();
        let made = if compiles {
            maker::compile_ahead(&maker, op, a, payload)
        } else {
            maker.make(op, a, payload, None, maker::Turn::Ahead)
        };
        let later = (made.as_ref()).is_err_and(|error| error.is::<maker::Later>());
        let counter = if later {
            &self.counters.turned
        } else {
            &self.counters.ahead
        };
        Counters::add(counter, 1);
        profile::record(
            93,
            start,
            profile::now(),
            u64::from(op),
            payload.len() as u64,
            u64::from(later),
            u64::from(made.is_err() && !later),
        );
        if later {
            return Ok(None);
        }
        made.map(Some)
    }
}

/// Requests that give room back: `make` counts on no free room while one waits.
fn gives(op: u32) -> bool {
    matches!(op, 11 | 53)
}

struct Session {
    shared: Arc<Shared>,
    worker: Mutex<Option<JoinHandle<()>>>,
    process: u32,
}

/// Which device a session opens.
#[derive(Clone, Copy)]
enum Choice {
    /// The card the owner admitted this process to.
    Admitted(Card),
    /// The integrated GPU of a development test. Only the test build of the
    /// adapter asks for it.
    Integrated,
}

impl Choice {
    fn select(self, instance: &rt::Instance) -> Result<rt::PhysicalDevice> {
        match self {
            Self::Admitted(card) => card.select(instance),
            Self::Integrated => instance
                .physical_devices()?
                .into_iter()
                .find(|physical| {
                    let (_, api) = instance.raw();
                    // SAFETY: the instance's own live handle.
                    let p = unsafe { api.get_physical_device_properties(physical.raw()) };
                    p.vendor_id == 0x106b && p.device_type == vk::PhysicalDeviceType::INTEGRATED_GPU
                })
                .ok_or_else(|| "no integrated GPU for the development test".into()),
        }
    }
}

struct Startup {
    loader: PathBuf,
    driver: vk::PFN_vkGetInstanceProcAddr,
    choice: Choice,
    callbacks: output::Callbacks,
    events: events::LocalEvents,
}

// SAFETY: the adapter keeps the output's context until the session has ended,
// and only the render thread and its presenter use it.
unsafe impl Send for Startup {}

/// What a session made, in the order it has to go.
struct Engine {
    renderer: Option<Renderer>,
    device: Option<rt::Device>,
    instance: rt::Instance,
}

impl Engine {
    fn open(&mut self, config: &Startup) -> Result<()> {
        let physical = config.choice.select(&self.instance)?;
        let device = rt::Device::new(&physical, output::options(config.callbacks.mode, &physical)?)?;
        self.device = Some(device);
        let device = self.device.as_ref().unwrap();
        output::report_descriptors(device);
        for kind in [rt::IndexClass::Texture, rt::IndexClass::Sampler] {
            let r = kind.range();
            device.grant_indices(kind, r.start, r.end - r.start)?;
        }
        let output = output::Output::new(&self.instance, device, config.callbacks)?;
        let mut renderer = Renderer::new(&self.instance, &physical, device, output)?;
        renderer.start_local(config.events)?;
        self.renderer = Some(renderer);
        Ok(())
    }

    /// Everything goes. False: the GPU did not become idle, and nothing went.
    fn close(mut self) -> bool {
        let idle = self.device.as_ref().is_none_or(|d| d.quiesce(DRAIN));
        if !idle {
            std::mem::forget(self);
            return false;
        }
        self.renderer = None;
        self.device = None;
        self.instance.wait_until_devices_torn_down(TEARDOWN)
    }
}

/// The render thread. `opened` hears once whether the session can begin.
fn render(config: Startup, shared: &Shared, opened: impl FnOnce(std::result::Result<(), String>)) {
    // Its callers are the game's render threads, and it is what the card waits for.
    #[cfg(target_os = "macos")]
    // SAFETY: a property of the calling thread alone.
    unsafe {
        libc::pthread_set_qos_class_self_np(libc::qos_class_t::QOS_CLASS_USER_INTERACTIVE, 0);
    }
    // SAFETY: the adapter keeps the driver loaded for the life of the process.
    let instance =
        unsafe { rt::Instance::with_drivers(Some(&config.loader), &[], &[config.driver]) };
    let instance = match instance {
        Ok(instance) => instance,
        Err(error) => {
            opened(Err(format!("Vulkan instance: {error}")));
            return shared.finish(Ending::Clean);
        }
    };
    // Dropped only by `close`: on every other way out the driver may still use it.
    let mut engine = ManuallyDrop::new(Engine {
        renderer: None,
        device: None,
        instance,
    });
    let made = catch_unwind(AssertUnwindSafe(|| engine.open(&config)));
    let reason = match made {
        Ok(Ok(())) => None,
        Ok(Err(error)) => Some(error.to_string()),
        Err(_) => Some("the renderer failed to start".into()),
    };
    if let Some(reason) = reason {
        let gone = catch_unwind(AssertUnwindSafe(|| ManuallyDrop::into_inner(engine).close()));
        opened(Err(reason));
        return shared.finish(if gone.unwrap_or(false) {
            Ending::Clean
        } else {
            Ending::Undrained
        });
    }
    let renderer = engine.renderer.as_mut().unwrap();
    let _ = shared.facts.set(Facts::of(renderer));
    shared.set_maker(Some(renderer.maker().clone()));
    opened(Ok(()));

    let mut desk = Desk::default();
    let served = catch_unwind(AssertUnwindSafe(|| desk.serve(shared, renderer)));
    shared.set_maker(None);
    let order = match served {
        Ok(order) => order,
        Err(_) => {
            // The state of the renderer is unknown: nothing of it is used again.
            shared.inbox.close("the Metal renderer failed");
            let idle = engine.device.as_ref().is_some_and(|d| d.quiesce(DRAIN));
            // The outcomes of what ran came first.
            config.events.lost("the Metal renderer failed");
            return shared.finish(if idle { Ending::Held } else { Ending::Undrained });
        }
    };
    shared.inbox.close("the Metal renderer is closed");
    if order == Order::Quit {
        // The process is ending and other threads still run: stop the card, and
        // leave every object where it is. This thread stays, so that nothing of
        // the driver's ends with it. Nobody is told: the frontend would end the
        // process its own way, over a command buffer that nobody waits for.
        let idle = engine.device.as_ref().is_some_and(|d| d.quiesce(EXIT_DRAIN));
        shared.finish(if idle { Ending::Held } else { Ending::Undrained });
        loop {
            std::thread::park();
        }
    }
    let ended = catch_unwind(AssertUnwindSafe(move || {
        let mut engine = engine;
        let renderer = engine.renderer.as_mut().unwrap();
        let _ = renderer.drain_work();
        if renderer.lends_memory() {
            // Pointers into these blocks are the client's until it ends.
            let idle = engine.device.as_ref().is_some_and(|d| d.quiesce(DRAIN));
            return if idle { Ending::Held } else { Ending::Undrained };
        }
        renderer.withdraw_blocks();
        if ManuallyDrop::into_inner(engine).close() {
            Ending::Clean
        } else {
            Ending::Undrained
        }
    }));
    let ended = ended.unwrap_or(Ending::Undrained);
    config.events.lost("the Metal renderer is closed");
    shared.finish(ended);
}

/// The render thread's side of the queue.
#[derive(Default)]
struct Desk {
    /// The totals at the last row 95.
    counted: Totals,
}

impl Desk {
    fn serve(&mut self, shared: &Shared, renderer: &mut Renderer) -> Order {
        loop {
            let next = shared.inbox.next(|| {
                // Committed work may still be held back for batching. A burst goes
                // together, but the last one must not wait for the next request.
                if renderer.unflushed() {
                    renderer.flush();
                }
            });
            match next {
                Next::Packet(packet) => self.handle(shared, renderer, packet),
                Next::Order(order) => {
                    self.border(shared);
                    return order;
                }
            }
        }
    }

    fn handle(&mut self, shared: &Shared, renderer: &mut Renderer, packet: Packet) {
        let Packet {
            request,
            body,
            ask,
            posted,
            depth,
        } = packet;
        let (op, size) = (request.op, request.size as u64);
        let start = profile::now();
        let waited = if posted != 0 && start >= posted {
            let mode = mode(&ask);
            profile::record(64, posted, start, u64::from(op), size, mode, depth);
            start - posted
        } else {
            0
        };
        let busy = if start != 0 { thread_time() } else { 0 };
        let mode = mode(&ask);
        // The failure of a posted request is sticky, as nobody heard of it: what
        // follows may depend on it, and is refused with its reason.
        let result = if let Some(reason) = shared.broken.get() {
            renderer.refuse(&request, reason);
            if let Some(ask) = ask {
                ask.refuse(reason.clone());
            }
            Err(())
        } else {
            let asked = ask.is_some();
            run(renderer, &request, &body, ask, shared).map_err(|reason| {
                // Its caller heard it, or else nobody did.
                if !asked {
                    Counters::add(&shared.counters.failed, 1);
                    let _ = shared.broken.set(reason);
                }
            })
        };
        if gives(op) {
            renderer.maker().giving.fetch_sub(1, Ordering::AcqRel);
        }
        let end = profile::now();
        profile::record(21, start, end, u64::from(op), size, mode, u64::from(result.is_err()));
        match (&body, op) {
            (Body::Lent(lent), _) => {
                Counters::add(&shared.counters.queue_ns, waited);
                let serial = request.args[2];
                let busy = thread_time().saturating_sub(busy);
                // From the post to the end of its encoding.
                profile::record(94, posted, end, serial, waited, busy, lent.size() as u64);
            }
            (_, 65) => self.border(shared),
            _ => {}
        }
        shared.inbox.done(body);
    }

    /// Row 95: what crossed the border since the last one.
    fn border(&mut self, shared: &Shared) {
        let now = profile::now();
        if now == 0 {
            return;
        }
        let totals = shared.counters.totals();
        let past = std::mem::replace(&mut self.counted, totals);
        profile::record(
            95,
            now,
            now,
            totals.copied_bytes - past.copied_bytes,
            totals.returned_bytes - past.returned_bytes,
            totals.lent_bytes - past.lent_bytes,
            totals.room_ns - past.room_ns,
        );
    }
}

/// The third value of rows 21 and 64: posted, or waited for.
fn mode(ask: &Option<inbox::Ask>) -> u64 {
    if ask.is_some() {
        1
    } else {
        2
    }
}

/// CPU time of the calling thread.
fn thread_time() -> u64 {
    let mut time = libc::timespec {
        tv_sec: 0,
        tv_nsec: 0,
    };
    // SAFETY: a writable timespec.
    if unsafe { libc::clock_gettime(libc::CLOCK_THREAD_CPUTIME_ID, &mut time) } != 0 {
        return 0;
    }
    time.tv_sec as u64 * 1_000_000_000 + time.tv_nsec as u64
}

/// The words of a creation's reply as bytes.
fn words(answer: &maker::Answer) -> ([u8; 40], usize) {
    let mut bytes = [0; 40];
    for (bytes, word) in bytes.chunks_exact_mut(8).zip(answer.words()) {
        bytes.copy_from_slice(&word.to_le_bytes());
    }
    (bytes, 8 * answer.words().len())
}

/// One request on the render thread, its caller answered.
fn run(
    renderer: &mut Renderer,
    request: &Request,
    body: &Body,
    ask: Option<inbox::Ask>,
    shared: &Shared,
) -> std::result::Result<(), String> {
    let (op, a) = (request.op, request.args);
    let reply = |ask: Option<inbox::Ask>, value: u64, bytes: &[u8]| {
        if let Some(ask) = ask {
            Counters::add(&shared.counters.returned_bytes, bytes.len() as u64);
            ask.answer(value, bytes);
        }
    };
    // What other threads made goes into the tables before anything names it.
    renderer.take_created();
    let result = match body {
        Body::Lent(lent) => renderer
            .submit_async(lent.commands(), a[2])
            .map(|()| (0, [0; 40], 0)),
        // A creation that had to take its turn. Its answer is the one the asking
        // thread would have given.
        Body::Copied(bytes) if maker::Maker::compiles(op) || maker::Maker::makes(op) => {
            let made = if maker::Maker::compiles(op) {
                renderer.create_now(op, a, bytes)
            } else {
                renderer.make_now(op, a, bytes, None)
            };
            made.map(|answer| {
                let (bytes, length) = words(&answer);
                (answer.value, bytes, length)
            })
        }
        Body::Copied(bytes) => match renderer.process(*request, bytes) {
            Ok((value, bytes)) => {
                reply(ask, value, bytes);
                return Ok(());
            }
            Err(error) => Err(error),
        },
    };
    match result {
        Ok((value, bytes, length)) => {
            reply(ask, value, &bytes[..length]);
            Ok(())
        }
        Err(error) => {
            let reason = diagnostic::describe(op, error.as_ref());
            if let Some(ask) = ask {
                ask.refuse(reason.clone());
            }
            Err(reason)
        }
    }
}

/// SAFETY: `text`, unless null, has MESSAGE writable bytes.
unsafe fn write_message(text: *mut c_char, reason: &str) {
    if text.is_null() {
        return;
    }
    let mut end = reason.len().min(MESSAGE - 1);
    while !reason.is_char_boundary(end) {
        end -= 1;
    }
    unsafe {
        ptr::copy_nonoverlapping(reason.as_ptr().cast(), text, end);
        text.add(end).write(0);
    }
}

/// Runs one call of this interface. A panic ends here, as a refusal.
///
/// SAFETY: as `write_message`.
unsafe fn guarded(message: *mut c_char, call: impl FnOnce() -> std::result::Result<(), String>) -> i32 {
    let result = catch_unwind(AssertUnwindSafe(call))
        .unwrap_or_else(|_| Err("internal failure of the Metal renderer".into()));
    match result {
        Ok(()) => OK,
        Err(reason) => {
            unsafe { write_message(message, &reason) };
            FAILED
        }
    }
}

/// Copies pieces that belong to the caller, one behind the other. The game may
/// be writing them: they are read once, as bytes, and never through a reference.
///
/// SAFETY: each piece is readable for its length.
unsafe fn gather(inbox: &Inbox, pieces: &[Piece; 2]) -> std::result::Result<Vec<u8>, String> {
    let [a, b] = pieces;
    let size = (a.length.checked_add(b.length)).ok_or("invalid Metal transfer size")?;
    let mut bytes = inbox.buffer(size);
    bytes.reserve_exact(size);
    for piece in pieces {
        if piece.length != 0 {
            // SAFETY: room was reserved for both, and the copy initializes it.
            unsafe {
                let end = bytes.as_mut_ptr().add(bytes.len());
                libc::memcpy(end.cast(), piece.bytes, piece.length);
                bytes.set_len(bytes.len() + piece.length);
            }
        }
    }
    Ok(bytes)
}

/// SAFETY: args points to eight words and pieces to two pieces.
unsafe fn arguments(
    args: *const [u64; 8],
    pieces: *const [Piece; 2],
) -> std::result::Result<([u64; 8], [Piece; 2]), String> {
    if args.is_null() || pieces.is_null() {
        return Err("invalid Metal request".into());
    }
    let (args, pieces) = unsafe { (*args, *pieces) };
    if pieces.iter().any(|p| p.length != 0 && p.bytes.is_null()) {
        return Err("invalid Metal transfer size".into());
    }
    Ok((args, pieces))
}

/// RNMLocalConfig.
#[repr(C)]
pub struct Config {
    /// The Vulkan loader, an absolute path.
    loader: *const c_char,
    resolver: Option<vk::PFN_vkGetInstanceProcAddr>,
    vendor: u32,
    device: u32,
    pci: [u32; 4],
    output: *const output::Callbacks,
    events: *const events::LocalEvents,
    /// Not zero: the integrated GPU of a development test, instead of a card.
    development: u32,
}

/// Starts the render thread and returns once its device is ready, or null and
/// the reason.
///
/// # Safety
/// The configuration's pointers are valid for the call. The driver, the output's
/// context and the events stay valid until the process ends.
#[no_mangle]
pub unsafe extern "C" fn ready_native_local_open(
    config: *const Config,
    message: *mut c_char,
) -> *mut c_void {
    let mut session = ptr::null_mut();
    unsafe {
        guarded(message, || {
            let Some(config) = config.as_ref() else {
                return Err("invalid renderer configuration".into());
            };
            if config.loader.is_null() || config.output.is_null() || config.events.is_null() {
                return Err("invalid renderer configuration".into());
            }
            let startup = Startup {
                loader: PathBuf::from(OsStr::from_bytes(CStr::from_ptr(config.loader).to_bytes())),
                driver: config.resolver.ok_or("no Vulkan driver")?,
                choice: if config.development != 0 {
                    Choice::Integrated
                } else {
                    Choice::Admitted(Card {
                        vendor: config.vendor,
                        device: config.device,
                        pci: config.pci,
                    })
                },
                callbacks: *config.output,
                events: *config.events,
            };
            session = Box::into_raw(Box::new(open(startup)?)).cast();
            Ok(())
        });
    }
    session
}

fn open(startup: Startup) -> std::result::Result<Session, String> {
    profile::start();
    let shared = Arc::new(Shared::new());
    let (say, opened) = std::sync::mpsc::sync_channel(1);
    let theirs = shared.clone();
    let worker = std::thread::Builder::new()
        .name("ready-native-local".into())
        .stack_size(STACK)
        .spawn(move || {
            render(startup, &theirs, move |result| {
                let _ = say.send(result);
            })
        })
        .map_err(|error| format!("render thread: {error}"))?;
    match opened.recv() {
        Ok(Ok(())) => Ok(Session {
            shared,
            worker: Mutex::new(Some(worker)),
            process: std::process::id(),
        }),
        Ok(Err(reason)) => {
            // What could not be given back stays: its thread is not waited for.
            if shared.wait_ended(DRAIN + TEARDOWN) == Some(Ending::Clean) {
                let _ = worker.join();
            }
            profile::finish();
            Err(reason)
        }
        Err(_) => Err("the render thread ended".into()),
    }
}

/// SAFETY: a session of `ready_native_local_open` that was not closed.
unsafe fn session<'a>(session: *mut c_void) -> std::result::Result<&'a Session, String> {
    unsafe { session.cast::<Session>().as_ref() }.ok_or("no Metal session".into())
}

/// Runs a request and answers it before returning: on this thread where nothing
/// before it matters, else on the render thread in its turn.
///
/// # Safety
/// `session` is open. `args` has eight words and `pieces` two readable pieces.
/// `output` has `capacity` writable bytes, `value` and `written` are writable,
/// and `message` has 1024 bytes. Not from a callback of the session.
#[no_mangle]
pub unsafe extern "C" fn ready_native_local_ask(
    session_: *mut c_void,
    op: u32,
    args: *const [u64; 8],
    pieces: *const [Piece; 2],
    output: *mut c_void,
    capacity: usize,
    value: *mut u64,
    written: *mut usize,
    message: *mut c_char,
) -> i32 {
    unsafe {
        guarded(message, || {
            if value.is_null() || written.is_null() || (capacity != 0 && output.is_null()) {
                return Err("invalid Metal request".into());
            }
            let shared = &*session(session_)?.shared;
            let (args, pieces) = arguments(args, pieces)?;
            let (answer, length) = ask(shared, op, args, &pieces, output.cast(), capacity)?;
            value.write(answer);
            written.write(length);
            Ok(())
        })
    }
}

/// SAFETY: as `ready_native_local_ask`.
unsafe fn ask(
    shared: &Shared,
    op: u32,
    args: [u64; 8],
    pieces: &[Piece; 2],
    output: *mut u8,
    capacity: usize,
) -> inbox::Outcome {
    let counters = &shared.counters;
    Counters::add(&counters.asked, 1);
    let reply = |value: u64, bytes: &[u8]| {
        if bytes.len() > capacity {
            return Err("a reply longer than its place".to_string());
        }
        // SAFETY: the caller's memory, checked just now; it may be shared.
        if !bytes.is_empty() {
            unsafe { ptr::copy(bytes.as_ptr(), output, bytes.len()) };
        }
        Counters::add(&counters.returned_bytes, bytes.len() as u64);
        Ok((value, bytes.len()))
    };
    if let Some((value, bytes)) = shared.fact(op, args) {
        return reply(value, bytes);
    }
    let size = pieces[0].length.saturating_add(pieces[1].length);
    // Before the bytes are copied: the limits are the request's own.
    let request = Request::here(op, args, size).map_err(|e| e.to_string())?;
    let payload = unsafe { gather(&shared.inbox, pieces) }?;
    Counters::add(&counters.copied_bytes, size as u64);
    if op == 13 {
        if let Some(maker) = shared.maker() {
            let names = maker.functions(args[0]).map_err(|e| e.to_string())?;
            return reply(0, &names);
        }
    }
    let made = shared
        .ahead(&request, &payload)
        .map_err(|error| diagnostic::describe(op, error.as_ref()))?;
    if let Some(answer) = made {
        let (bytes, length) = words(&answer);
        return reply(answer.value, &bytes[..length]);
    }
    // SAFETY: this call returns only after the waiter did.
    let (ask, waiter) = unsafe { inbox::ask(output, capacity) };
    post(shared, request, Body::Copied(payload), Some(ask))?;
    waiter.wait()
}

fn post(
    shared: &Shared,
    request: Request,
    body: Body,
    ask: Option<inbox::Ask>,
) -> std::result::Result<(), String> {
    // Counted before it is queued: a thread that creates now must not count on
    // the room this gives back.
    let giving = if gives(request.op) { shared.maker() } else { None };
    if let Some(maker) = &giving {
        maker.giving.fetch_add(1, Ordering::AcqRel);
    }
    let packet = Packet {
        request,
        body,
        ask,
        posted: profile::now(),
        depth: 0,
    };
    match shared.inbox.post(packet) {
        Ok(waited) => {
            Counters::add(&shared.counters.room_ns, waited.as_nanos() as u64);
            Ok(())
        }
        Err(reason) => {
            if let Some(maker) = &giving {
                maker.giving.fetch_sub(1, Ordering::AcqRel);
            }
            Err(reason)
        }
    }
}

/// Queues a request in the order of the calls and returns. A submission (op 12,
/// mode 2) whose pieces both have a release is lent; everything else is copied.
/// A refusal is only for this call: the request was not queued, and lent pieces
/// have been given back.
///
/// # Safety
/// As `ready_native_local_ask`. A lent piece stays as it is until its release.
#[no_mangle]
pub unsafe extern "C" fn ready_native_local_post(
    session_: *mut c_void,
    op: u32,
    args: *const [u64; 8],
    pieces: *const [Piece; 2],
    message: *mut c_char,
) -> i32 {
    unsafe {
        guarded(message, || {
            let (args, pieces) = arguments(args, pieces)?;
            let [records, inline] = pieces;
            let lends = pieces.iter().all(|p| p.release.is_some());
            // From here on dropping it gives the pieces back, whatever happens.
            let lent = if lends && records.length.is_multiple_of(wire::COMMAND) {
                Some(Lent::new(records, inline))
            } else {
                for piece in &pieces {
                    if let Some(release) = piece.release {
                        // Neither kind: refused, so not kept either.
                        release(piece.owner);
                    }
                }
                if pieces.iter().any(|p| p.release.is_some()) {
                    return Err("invalid lent Metal request".into());
                }
                None
            };
            let shared = &*session(session_)?.shared;
            let size = records.length.saturating_add(inline.length);
            let request = Request::here(op, args, size).map_err(|e| e.to_string())?;
            if !request.postable() {
                return Err("this Metal request needs an answer".into());
            }
            let counters = &shared.counters;
            let submission = op == 12 && args[1] == 2;
            let body = match lent {
                Some(lent) if submission => {
                    if args[0] != lent.commands().count() {
                        return Err("invalid Metal command records".into());
                    }
                    Counters::add(&counters.lent_bytes, size as u64);
                    Body::Lent(lent)
                }
                Some(_) => return Err("only a submission is lent".into()),
                None => {
                    Counters::add(&counters.copied_bytes, size as u64);
                    Body::Copied(gather(&shared.inbox, &pieces)?)
                }
            };
            post(shared, request, body, None)?;
            Counters::add(&counters.posted, 1);
            if submission {
                Counters::add(&counters.submitted, 1);
            } else if op == 65 {
                Counters::add(&counters.presented, 1);
            }
            Ok(())
        })
    }
}

/// # Safety
/// `session` is open and `totals` writable.
#[no_mangle]
pub unsafe extern "C" fn ready_native_local_totals(session_: *mut c_void, totals: *mut Totals) {
    if let (Ok(session), false) = (unsafe { session(session_) }, totals.is_null()) {
        unsafe { totals.write(session.shared.counters.totals()) };
    }
}

/// Runs what is queued, waits for the card and gives everything back. 0: all of
/// it. 1: the client still maps memory, which stays until the process ends, with
/// the session's threads gone. 2: the card did not become idle.
///
/// # Safety
/// `session` is open, and no other call on it runs or follows. Not from a
/// callback of the session.
#[no_mangle]
pub unsafe extern "C" fn ready_native_local_close(session_: *mut c_void) -> i32 {
    let ended = catch_unwind(|| {
        let Ok(session) = (unsafe { session(session_) }) else {
            return Ending::Clean;
        };
        session.shared.inbox.order(Order::Close);
        // Every step of the render thread has a limit of its own.
        let ended = session.shared.wait_ended(3 * DRAIN + TEARDOWN);
        let ended = ended.unwrap_or(Ending::Undrained);
        if ended != Ending::Undrained {
            let worker = (session.worker.lock())
                .unwrap_or_else(PoisonError::into_inner)
                .take();
            let _ = worker.map(JoinHandle::join);
        }
        profile::finish();
        ended
    });
    match ended.unwrap_or(Ending::Undrained) {
        Ending::Clean => OK,
        Ending::Held => HELD,
        Ending::Undrained => UNDRAINED,
    }
}

/// The process is ending, by exit(): the card stops and nothing is given back.
/// Bounded in time; other threads may still be calling. 0 once the card is idle.
///
/// # Safety
/// `session` was opened, and is not being closed.
#[no_mangle]
pub unsafe extern "C" fn ready_native_local_quit(session_: *mut c_void) -> i32 {
    let ended = catch_unwind(|| {
        let Ok(session) = (unsafe { session(session_) }) else {
            return Some(Ending::Clean);
        };
        if session.process != std::process::id() {
            // A child made by fork(): the threads and the card are the parent's.
            return Some(Ending::Clean);
        }
        session.shared.inbox.order(Order::Quit);
        let ended = session.shared.wait_ended(EXIT_DRAIN + Duration::from_secs(1));
        profile::finish();
        ended
    });
    match ended.unwrap_or(None) {
        Some(Ending::Clean | Ending::Held) => OK,
        _ => UNDRAINED,
    }
}

// The C declarations of these are in ReadyNativeLocalBackend.mm.
const _: () = {
    assert!(std::mem::size_of::<Piece>() == 32);
    assert!(std::mem::size_of::<Totals>() == 96);
};

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_message_is_cut_at_a_character_and_always_ends() {
        let mut text = [1 as c_char; MESSAGE + 1];
        // SAFETY: MESSAGE bytes and a guard behind them.
        unsafe { write_message(text.as_mut_ptr(), &"é".repeat(MESSAGE)) };
        let written = unsafe { CStr::from_ptr(text.as_ptr()) }.to_str().unwrap();
        assert_eq!(written.len(), MESSAGE - 2);
        assert_eq!(text[MESSAGE], 1);
        unsafe { write_message(ptr::null_mut(), "nowhere") };
    }

    #[test]
    fn a_panic_is_a_refusal_and_goes_no_further() {
        let mut text = [0 as c_char; MESSAGE];
        let status = unsafe { guarded(text.as_mut_ptr(), || panic!("inside")) };
        assert_eq!(status, FAILED);
        let written = unsafe { CStr::from_ptr(text.as_ptr()) }.to_str().unwrap();
        assert!(written.contains("internal failure"));
    }

    #[test]
    fn requests_of_this_process_keep_the_limits_of_the_wire() {
        let here = |op, args: &[u64], size| {
            let mut a = [0; 8];
            a[..args.len()].copy_from_slice(args);
            Request::here(op, a, size)
        };
        for op in [57, 59, 60, 66, 99] {
            assert!(here(op, &[], 0).is_err(), "{op}");
        }
        assert!(here(12, &[1, 2, 7], 88).unwrap().postable());
        assert!(here(12, &[1, 2, 0], 88).is_err());
        assert!(here(12, &[1, 2, 7], wire::BULK + 1).is_err());
        assert!(here(65, &[4, 64, 64, 1], 0).unwrap().postable());
        assert!(!here(3, &[256, 0], 0).unwrap().postable());
        assert!(here(28, &[1], 63).is_err() && here(28, &[1], 64).is_ok());
    }
}
