// SPDX-License-Identifier: GPL-3.0-only
//! Libraries and pipeline states. What a compile reads of the session is resolved
//! in request order. The compile itself runs on the request thread, or, for op 66
//! and in process, on a thread of the pool.
use super::*;
use maker::{Answer, Compilation, Indices, Maker, Turn};

/// What one creation can make.
pub(super) enum Built {
    /// With its size and its name in the diagnostic files, 0 for none.
    Library(rt::Library, u64, u64),
    Compute(rt::ComputePipelineState, crate::timing::Named),
    Render(rt::RenderPipelineState, crate::timing::Named),
    Buffer(Buffer),
    Texture {
        texture: Texture,
        /// What it is a view of.
        parent: Option<u64>,
        /// Whether it lies in a heap; unknown for a view.
        placed: Option<bool>,
    },
    Sampler(rt::SamplerState, u32),
    Fence(rt::Fence),
}

impl Built {
    /// With what the client asks right after creating it (ops 14, 15 and 54).
    pub(super) fn answer(&self, handle: u64) -> Answer {
        match self {
            Self::Compute(state, _) => {
                Answer::new(handle, &[compute_limits(state), compute_writes(state)])
            }
            Self::Render(state, _) => Answer::new(handle, &[render_writes(state)]),
            _ => Answer::new(handle, &[]),
        }
    }
}

pub(super) fn compute_limits(state: &rt::ComputePipelineState) -> u64 {
    (u64::from(state.max_total_threads_per_threadgroup()) << 32)
        | u64::from(state.thread_execution_width())
}

pub(super) fn compute_writes(state: &rt::ComputePipelineState) -> u64 {
    u64::from(write_slots(state.buffer_accesses(), state.writes_unbound()))
}

pub(super) fn render_writes(state: &rt::RenderPipelineState) -> u64 {
    let vertex = write_slots(state.buffer_accesses(rt::Stage::Vertex), false);
    let fragment = write_slots(
        state.buffer_accesses(rt::Stage::Fragment),
        state.writes_unbound(),
    );
    u64::from(vertex) | (u64::from(fragment) << 32)
}

#[derive(Default)]
struct Slots {
    indices: Indices,
    /// Constexpr samplers share the index namespace of runtime samplers. The
    /// translator asks for the same index on every use of a state word pair.
    constexpr: HashMap<[u64; 2], u32>,
}

/// The session's sampler indices. Compiling threads number constexpr samplers
/// while others create and release sampler states.
#[derive(Clone)]
pub(super) struct Samplers(Arc<Mutex<Slots>>);

/// A command buffer behind every retirement up to the serial, for a thread
/// that finds no free index.
pub(super) type Behind = Option<(rt::CommandBuffer, u64)>;

impl Samplers {
    pub fn new(range: std::ops::Range<u32>) -> Self {
        Self(Arc::new(Mutex::new(Slots {
            indices: Indices::new(range),
            ..Slots::default()
        })))
    }

    fn lock(&self) -> std::sync::MutexGuard<'_, Slots> {
        self.0.lock().unwrap_or_else(PoisonError::into_inner)
    }

    pub fn take(&self) -> Option<u32> {
        self.lock().indices.take()
    }

    pub fn free(&self, index: u32) {
        self.lock().indices.free.push(index);
    }

    pub fn retire(&self, at: u64, index: u32) {
        self.lock().indices.retire(at, index);
    }

    pub fn reclaim(&self, done: u64) {
        self.lock().indices.reclaim(done);
    }

    fn retiring(&self) -> bool {
        self.lock().indices.retiring()
    }

    /// None is free now.
    pub fn exhausted(&self) -> bool {
        let slots = self.lock();
        slots.indices.free.is_empty() && slots.indices.fresh.is_empty()
    }

    fn constexpr(&self, words: [u64; 2], behind: &Behind) -> Option<u32> {
        for wait in [false, true] {
            if wait {
                let (commands, serial) = behind.as_ref()?;
                commands.wait_until_completed().ok()?;
                self.reclaim(*serial);
            }
            let mut slots = self.lock();
            if let Some(&id) = slots.constexpr.get(&words) {
                return Some(id);
            }
            if let Some(id) = slots.indices.take() {
                slots.constexpr.insert(words, id);
                return Some(id);
            }
        }
        None
    }

    fn ids(
        &self,
        samplers: &[rt::NumberedSampler],
        behind: &Behind,
    ) -> std::result::Result<Vec<u32>, rt::Error> {
        (samplers.iter())
            .map(|sampler| {
                let rt::NumberedSampler::Constexpr(words) = sampler else {
                    return Ok(0);
                };
                self.constexpr(*words, behind)
                    .ok_or(rt::Error::Limit(rt::Limit::DeviceSamplers {
                        max: rt::IndexClass::Sampler.range().len() as u32,
                    }))
            })
            .collect()
    }
}

/// A compile that needs no more of the session than it holds.
pub(super) type Build = Box<dyn FnOnce(&Samplers, &Behind) -> Result<Built> + Send>;

/// Ops 2 and 21, with a bound on the compiled library.
pub(super) fn library(op: u32, a: [u64; 8], payload: &[u8], limit: u64) -> Result<Built> {
    let compiled;
    let payload = if op == 21 {
        compiled = compiler::compile(payload, a[0], a[1])?;
        &compiled[..]
    } else {
        payload
    };
    if payload.len() > MAX_LIBRARY || !payload.starts_with(b"MTLB") {
        return Err("expected a compiled Metal library".into());
    }
    if payload.len() as u64 > limit {
        return Err("session memory limit".into());
    }
    let library = rt::Library::from_metallib(payload)?;
    let file = crate::timing::library_file(payload);
    Ok(Built::Library(library, payload.len() as u64, file))
}

/// The numbers of op 66 received so far.
#[derive(Default)]
pub(super) struct Creations {
    received: u64,
}

impl Creations {
    /// A request the session no longer runs is still owed its event.
    pub fn refuse(&mut self, sink: &events::Sink, request: u64, reason: &str) {
        if request > self.received {
            self.received = request;
            sink.created(request, 0, Err(reason));
        }
    }
}

impl Maker {
    /// Validate a pipeline request and resolve its functions. A release of a
    /// library after this is harmless: each function holds its own module.
    pub(super) fn plan(&self, op: u32, a: [u64; 8], payload: &[u8]) -> Result<Build> {
        let device = self.device().clone();
        if op == 9 {
            let d = rt::ComputePipelineDescriptor::new(self.function(a[0], payload)?);
            let named = crate::timing::named([payload, &[]], [a[0], 0]);
            let build: Build = Box::new(move |samplers, behind| {
                let state = device.new_compute_pipeline_state(&d, |s| samplers.ids(s, behind))?;
                state.finish_pipeline()?;
                Ok(Built::Compute(state, named))
            });
            return Ok(build);
        }
        let (state, names) = if op != 10 {
            let size = if op == 32 {
                state::TARGET_OPTIONS
            } else {
                state::OPTIONS
            };
            payload
                .split_at_checked(size)
                .ok_or("truncated render state")?
        } else {
            (&payload[..0], payload)
        };
        let (v, f) = names
            .split_at_checked(a[2].try_into()?)
            .ok_or("invalid vertex function length")?;
        let mut d = rt::RenderPipelineDescriptor::new(self.function(a[0], v)?);
        if a[1] != 0 {
            d.fragment = Some(self.function(a[1], f)?);
        } else if !f.is_empty() {
            return Err("fragment library missing".into());
        }
        if a[3] != 0 {
            d.color_attachments[0] = Some(rt::ColorAttachmentDescriptor::new(
                rt::PixelFormat::try_from(checked32(a[3])?)?,
            ));
        }
        if a[4] != 0 {
            d.depth_format = Some(rt::PixelFormat::try_from(checked32(a[4])?)?);
        }
        if op == 32 {
            if a[5] != 0 {
                d.stencil_format = Some(rt::PixelFormat::try_from(checked32(a[5])?)?);
            }
            d.rasterization_enabled = a[6] == 0;
        }
        let state = state.to_vec();
        let mut named = crate::timing::named([v, f], [a[0], a[1]]);
        let build: Build = Box::new(move |samplers, behind| {
            // These read the vertex function's properties: part of the compile.
            if op == 32 {
                state::targets(&mut d, &state)?;
            } else if !state.is_empty() {
                state::render(&mut d, &state)?;
            }
            let state = device.new_render_pipeline_state(&d, |s| samplers.ids(s, behind))?;
            state.finish_pipeline()?;
            crate::timing::targets(&mut named, &d);
            Ok(Built::Render(state, named))
        });
        Ok(build)
    }
}

impl Renderer {
    /// Retired sampler indices a compiling thread may wait for.
    fn behind(&mut self) -> Behind {
        self.reclaim_slots();
        if !self.maker.samplers.retiring() {
            return None;
        }
        // The wait is for work that must have been sent.
        self.flush();
        let session = self.session.as_ref()?;
        Some((session.last.clone()?, session.issued))
    }

    fn compilation(&mut self, op: u32, a: [u64; 8], payload: &[u8]) -> Result<Compilation> {
        let behind = self.behind();
        self.maker.compilation(op, a, payload, behind, Turn::Own)
    }

    /// The synchronous ops: compile here, answer with the new handle.
    pub(crate) fn create_now(&mut self, op: u32, a: [u64; 8], payload: &[u8]) -> Result<Answer> {
        let answer = if op == 2 {
            let built = library(op, a, payload, u64::MAX)?;
            self.maker.add_library(built, Turn::Own)?
        } else {
            self.compilation(op, a, payload)?.run()?
        };
        self.take_created();
        Ok(answer)
    }

    /// Op 66. An error means the request itself was not accepted. Every accepted
    /// one gets exactly one CREATED event, failures included, and a failed
    /// creation concerns nothing else in the session.
    pub(super) fn create_async(&mut self, a: [u64; 8], payload: &[u8]) -> Result<()> {
        let received = crate::profile::now();
        let session = self
            .session
            .as_mut()
            .ok_or("no asynchronous Metal session")?;
        let request = a[0];
        if request <= session.creations.received {
            return Err("Metal creation request out of order".into());
        }
        session.creations.received = request;
        let op = u32::try_from(a[1]).unwrap_or_default();
        if let Err(error) = self.start_creation(request, received, a[1], payload) {
            let reason = crate::diagnostic::describe(op, error.as_ref());
            if let Some(session) = &self.session {
                session.sink.created(request, 0, Err(&reason));
            }
            crate::profile::record(62, received, crate::profile::now(), request, a[1], 0, 1);
        }
        Ok(())
    }

    fn start_creation(
        &mut self,
        request: u64,
        received: u64,
        inner: u64,
        payload: &[u8],
    ) -> Result<()> {
        self.check_submission_error()?;
        let (inner, payload) = Request::inner(inner, payload)?;
        let op = inner.op;
        let work = self.compilation(op, inner.args, payload)?;
        let session = self
            .session
            .as_ref()
            .ok_or("no asynchronous Metal session")?;
        let sink = session.sink.clone();
        let handle = work.handle;
        let started = Arc::new(AtomicU64::new(0));
        let starting = started.clone();
        work.start(
            op,
            move || starting.store(crate::profile::now(), Ordering::Relaxed),
            move |result| {
                let waited = started.load(Ordering::Relaxed).saturating_sub(received);
                let failed = u64::from(result.is_err());
                match result {
                    Ok(answer) => {
                        let words = answer.words().iter().flat_map(|w| w.to_le_bytes());
                        sink.created(request, handle, Ok(words.collect()));
                    }
                    Err(reason) => sink.created(request, 0, Err(&reason)),
                }
                let end = crate::profile::now();
                crate::profile::record(62, received, end, request, u64::from(op), waited, failed);
            },
        );
        Ok(())
    }

    /// Bring new objects into the tables, before any request that could name one.
    pub(crate) fn take_created(&mut self) {
        for (handle, built) in self.maker.take_made() {
            self.install(handle, built);
        }
    }

    fn install(&mut self, handle: u64, built: Built) {
        match built {
            // Never handed over: nothing in a command stream names one.
            Built::Library(..) => {}
            Built::Compute(state, named) => {
                crate::timing::compute_pipeline(handle, &state, named);
                if let Some(mode) = &mut self.inplace {
                    mode.register_pipeline(handle);
                }
                self.compute.insert(handle, state);
            }
            Built::Render(state, named) => {
                crate::timing::render_pipeline(handle, named);
                if let Some(mode) = &mut self.inplace {
                    mode.register_pipeline(handle);
                }
                self.render.insert(handle, state);
            }
            Built::Buffer(buffer) => {
                self.buffers.insert(handle, buffer);
            }
            Built::Texture {
                texture,
                parent,
                placed,
            } => {
                self.textures.insert(handle, texture);
                if let Some(parent) = parent {
                    self.views.link(handle, parent);
                }
                if let Some(surfaces) = &self.surfaces {
                    surfaces.borrow_mut().texture(self, handle, placed);
                }
            }
            Built::Sampler(state, slot) => {
                self.samplers.insert(handle, (state, slot));
            }
            Built::Fence(fence) => {
                self.fences.insert(handle, fence);
            }
        }
    }
}

// Op 66 against the Apple GPU: real compiles, a request loop fed by several
// threads, and the events read as a game reads them.
#[cfg(all(test, target_os = "macos"))]
mod device_tests {
    use super::*;
    use crate::events::tests::read_record;
    use std::collections::BTreeSet;
    use std::os::unix::net::UnixStream;
    use std::sync::mpsc::{channel, RecvTimeoutError, Sender};
    use std::time::{Duration, Instant};

    const COMPLETED: u32 = 1;
    const CREATED: u32 = 6;
    const CLIENTS: usize = 6;
    const EACH: usize = 10;

    /// Kernels `k0..`, each a different program so that none is compiled twice.
    fn source(seed: u32) -> String {
        let mut code = String::from(
            "#include <metal_stdlib>\nusing namespace metal;\n\
             struct V { float4 position [[position]]; float2 uv; };\n\
             vertex V vs(uint id [[vertex_id]]) {\n\
             float2 p = float2((id << 1) & 2, id & 2);\n\
             return { float4(p * 2 - 1, 0, 1), p }; }\n",
        );
        for i in 0..CLIENTS * EACH {
            let value = seed.wrapping_add(i as u32);
            code.push_str(&format!(
                "kernel void k{i}(device uint *out [[buffer(0)]], uint id [[thread_position_in_grid]]) {{\n\
                 uint x = id + {value};\n"
            ));
            for step in 0..120 {
                code.push_str(&format!(
                    "x = (x ^ (x >> {})) * {}u + out[(x + {step}) & 63];\n",
                    step % 13 + 1,
                    2654435761u32.wrapping_add(value + step * 2),
                ));
            }
            code.push_str(&format!("out[64 + id] = x; out[id] = {value}; }}\n"));
        }
        for i in 0..CLIENTS {
            code.push_str(&format!(
                "fragment float4 fs{i}(V in [[stage_in]], texture2d<float> t [[texture(0)]]) {{\n\
                 constexpr sampler s(filter::linear, address::clamp_to_edge);\n\
                 return t.sample(s, in.uv) * {}.0; }}\n",
                i + 1
            ));
        }
        code
    }

    fn inner(op: u64, args: &[u64], payload: &[u8]) -> Vec<u8> {
        assert!(matches!(op, 9 | 10 | 20 | 21 | 32));
        let mut out = vec![0; 64];
        for (word, arg) in out.chunks_exact_mut(8).zip(args) {
            word.copy_from_slice(&arg.to_le_bytes());
        }
        out.extend_from_slice(payload);
        out
    }

    /// What a client thread gets back: the handle, or zero and the reason.
    type Answer = (u64, Vec<u8>);

    enum Message {
        Create(u32, Vec<u64>, Vec<u8>, Sender<Answer>),
        Submit(u64),
        Done,
    }

    struct Timing {
        latencies: Vec<Duration>,
        /// Longest the request loop spent in one creation request.
        blocked: Duration,
        wall: Duration,
        handles: Vec<u64>,
        during: usize,
    }

    fn percentile(sorted: &[Duration], percent: usize) -> Duration {
        sorted[(sorted.len() - 1) * percent / 100]
    }

    impl Renderer {
        /// Run one request loop: `CLIENTS` threads create pipelines one after
        /// another while one thread submits and times each submission.
        fn storm(
            &mut self,
            game: &mut UnixStream,
            asynchronous: bool,
            library: u64,
            buffer: u64,
            serial: &mut u64,
            request: &mut u64,
        ) -> Result<Timing> {
            let (send, requests) = channel::<Message>();
            let (completed, completions) = channel::<u64>();
            let (route, routes) = channel::<(u64, Sender<Answer>)>();
            let first = *serial;
            let mut events = game.try_clone()?;
            // The reader of a game: completions to the submitter, outcomes to
            // the thread that asked.
            let stop = Arc::new(std::sync::atomic::AtomicBool::new(false));
            let reading = stop.clone();
            events.set_read_timeout(Some(Duration::from_millis(100)))?;
            let reader = std::thread::spawn(move || {
                let mut waiting = HashMap::new();
                let mut peek = [0u8];
                while !reading.load(Ordering::Acquire) {
                    use std::os::fd::AsRawFd;
                    // SAFETY: one byte of a local, not consumed.
                    let ready = unsafe {
                        libc::recv(
                            events.as_raw_fd(),
                            peek.as_mut_ptr().cast(),
                            1,
                            libc::MSG_PEEK,
                        )
                    };
                    if ready != 1 {
                        continue;
                    }
                    let Some((kind, number, value, _, payload)) = read_record(&mut events) else {
                        break;
                    };
                    match kind {
                        COMPLETED => {
                            let _ = completed.send(number);
                        }
                        CREATED => {
                            while !waiting.contains_key(&number) {
                                let (at, to): (u64, Sender<Answer>) =
                                    routes.recv().expect("outcome of an unknown request");
                                waiting.insert(at, to);
                            }
                            let _ = waiting.remove(&number).unwrap().send((value, payload));
                        }
                        other => panic!("unexpected event {other}"),
                    }
                }
            });
            let creating = Arc::new(std::sync::atomic::AtomicUsize::new(CLIENTS));
            let mut clients = Vec::new();
            for client in 0..CLIENTS {
                let send = send.clone();
                let creating = creating.clone();
                clients.push(std::thread::spawn(move || {
                    let mut handles = Vec::new();
                    for i in 0..EACH {
                        let name = format!("k{}", client * EACH + i).into_bytes();
                        let (answer, outcome) = channel();
                        send.send(Message::Create(9, vec![library], name, answer))
                            .unwrap();
                        let (handle, payload) = outcome
                            .recv_timeout(Duration::from_secs(120))
                            .expect("creation outcome");
                        assert_ne!(handle, 0, "{}", String::from_utf8_lossy(&payload));
                        handles.push((client * EACH + i, handle));
                    }
                    creating.fetch_sub(1, Ordering::AcqRel);
                    (handles, Instant::now())
                }));
            }
            let submitting = creating.clone();
            let submitter = {
                let send = send.clone();
                std::thread::spawn(move || {
                    let (mut latencies, mut at, mut during) = (Vec::new(), first, 0);
                    loop {
                        let left = submitting.load(Ordering::Acquire);
                        if left == 0 && latencies.len() >= 50 {
                            break;
                        }
                        at += 1;
                        let start = Instant::now();
                        send.send(Message::Submit(at)).unwrap();
                        let done = completions
                            .recv_timeout(Duration::from_secs(120))
                            .expect("completion");
                        assert_eq!(done, at);
                        latencies.push(start.elapsed());
                        during += usize::from(left != 0);
                        std::thread::sleep(Duration::from_millis(2));
                    }
                    send.send(Message::Done).unwrap();
                    (latencies, at, during)
                })
            };
            let start = Instant::now();
            let mut blocked = Duration::ZERO;
            loop {
                let message = match requests.recv_timeout(Duration::ZERO) {
                    Ok(message) => message,
                    Err(RecvTimeoutError::Timeout) => {
                        self.flush();
                        requests.recv_timeout(Duration::from_secs(120))?
                    }
                    Err(error) => return Err(error.into()),
                };
                match message {
                    Message::Create(op, args, payload, answer) => {
                        let began = Instant::now();
                        if asynchronous {
                            *request += 1;
                            route.send((*request, answer)).unwrap();
                            let body = inner(u64::from(op), &args, &payload);
                            self.call(66, &[*request, u64::from(op)], &body)?;
                        } else {
                            let handle = self.call(op, &args, &payload)?.0;
                            let _ = answer.send((handle, Vec::new()));
                        }
                        blocked = blocked.max(began.elapsed());
                    }
                    Message::Submit(at) => {
                        self.submit_blit(at, 13, &[buffer, 0, 256, at & 255])?;
                    }
                    Message::Done => break,
                }
            }
            let mut handles = vec![0; CLIENTS * EACH];
            let mut wall = Duration::ZERO;
            for client in clients {
                let (made, finished) = client.join().map_err(|_| "client thread")?;
                wall = wall.max(finished.duration_since(start));
                for (at, handle) in made {
                    handles[at] = handle;
                }
            }
            let (mut latencies, last, during) =
                submitter.join().map_err(|_| "submitting thread")?;
            *serial = last;
            stop.store(true, Ordering::Release);
            reader.join().map_err(|_| "event thread")?;
            game.set_read_timeout(Some(Duration::from_secs(60)))?;
            latencies.sort_unstable();
            Ok(Timing {
                latencies,
                blocked,
                wall,
                handles,
                during,
            })
        }

        /// Dispatch every kernel once and check what it wrote.
        fn run_kernels(&mut self, handles: &[u64], seed: u32, serial: &mut u64) -> Result<()> {
            use crate::wire::COMMAND;
            let (out, _) = self.call(3, &[4096, 0], &[])?;
            for (i, &pipeline) in handles.iter().enumerate() {
                let mut records = Vec::new();
                for (op, args) in [
                    (1u32, &[][..]),
                    (5, &[pipeline]),
                    (6, &[0, out, 0, 0]),
                    (9, &[1, 1, 1, 1, 1, 1]),
                    (4, &[]),
                ] {
                    let mut record = [0; COMMAND];
                    record[..4].copy_from_slice(&op.to_le_bytes());
                    for (word, arg) in record[8..].chunks_exact_mut(8).zip(args) {
                        word.copy_from_slice(&arg.to_le_bytes());
                    }
                    records.extend(record);
                }
                *serial += 1;
                self.call(12, &[5, 2, *serial], &records)?;
                let (_, bytes) = self.call(5, &[out, 0, 4], &[])?;
                assert_eq!(
                    bytes,
                    seed.wrapping_add(i as u32).to_le_bytes(),
                    "kernel {i}"
                );
            }
            self.call(11, &[out], &[])?;
            Ok(())
        }

        pub(crate) fn exercise_creation(mut self) -> Result<()> {
            let mut game = self.open_test_session()?;
            let (mut serial, mut request) = (0u64, 0u64);
            // The next CREATED event, past any completions.
            let outcome = |game: &mut UnixStream| loop {
                let record = read_record(game).expect("event");
                if record.0 == CREATED {
                    return (record.1, record.2, record.4);
                }
            };
            let (buffer, _) = self.call(3, &[4096, 2], &[])?;

            // A source library through op 66, then one that does not compile.
            // New programs in every run, so that no cache answers for either load.
            let fresh = std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)?
                .subsec_nanos();
            let seeds = [fresh, fresh.wrapping_add(5000)];
            let mut libraries = Vec::new();
            for seed in seeds {
                request += 1;
                let body = inner(21, &[0x30000, 1], source(seed).as_bytes());
                self.call(66, &[request, 21], &body)?;
                let (number, library, payload) = outcome(&mut game);
                assert_eq!(number, request);
                assert_ne!(library, 0, "{}", String::from_utf8_lossy(&payload));
                assert!(payload.is_empty());
                libraries.push(library);
            }
            // Any request takes finished creations in.
            self.call(1, &[], &[])?;
            let live = self.maker.live();
            for (op, body) in [
                (21, inner(21, &[0x30000, 1], b"not a shader")),
                (9, inner(9, &[libraries[0]], b"missing")),
                (9, inner(9, &[u64::MAX], b"k0")),
                (9, vec![0; 63]),
                (12, inner(9, &[libraries[0]], b"k0")),
            ] {
                request += 1;
                self.call(66, &[request, op], &body)?;
                let (number, handle, reason) = outcome(&mut game);
                assert_eq!((number, handle), (request, 0));
                assert!(!reason.is_empty());
            }
            self.call(1, &[], &[])?;
            assert_eq!(self.maker.live(), live, "a failed creation kept a charge");
            assert!(self
                .call(66, &[request, 9], &inner(9, &[libraries[0]], b"k0"))
                .is_err());

            // The same load, compiled on the request thread and then off it.
            let sync = self.storm(
                &mut game,
                false,
                libraries[0],
                buffer,
                &mut serial,
                &mut request,
            )?;
            let off = self.storm(
                &mut game,
                true,
                libraries[1],
                buffer,
                &mut serial,
                &mut request,
            )?;
            for (name, timing) in [("op 9", &sync), ("op 66", &off)] {
                eprintln!(
                    "creation {name}: {} pipelines in {:?}; submissions {} ({} while creating) \
                     p50 {:?} p99 {:?} max {:?}; request loop held at most {:?}",
                    timing.handles.len(),
                    timing.wall,
                    timing.latencies.len(),
                    timing.during,
                    percentile(&timing.latencies, 50),
                    percentile(&timing.latencies, 99),
                    percentile(&timing.latencies, 100),
                    timing.blocked,
                );
            }
            assert!(off.blocked * 2 < sync.blocked);
            assert!(percentile(&off.latencies, 99) < percentile(&sync.latencies, 99));
            assert_eq!(
                off.handles.iter().collect::<BTreeSet<_>>().len(),
                CLIENTS * EACH
            );
            self.run_kernels(&off.handles, seeds[1], &mut serial)?;
            game.set_read_timeout(Some(Duration::from_millis(200)))?;
            while read_record(&mut game).is_some() {}
            game.set_read_timeout(Some(Duration::from_secs(60)))?;

            // Render states with a constexpr sampler, all in flight together,
            // and the library released before any of them is done.
            let first = request + 1;
            for i in 0..CLIENTS {
                request += 1;
                let names = format!("vsfs{i}");
                let body = inner(10, &[libraries[0], libraries[0], 2, 80], names.as_bytes());
                self.call(66, &[request, 10], &body)?;
            }
            for &library in &libraries {
                self.call(11, &[library], &[])?;
            }
            let mut made = BTreeSet::new();
            for _ in 0..CLIENTS {
                let (number, handle, payload) = outcome(&mut game);
                assert!(
                    number >= first && handle != 0,
                    "{}",
                    String::from_utf8_lossy(&payload)
                );
                assert_eq!(payload.len(), 8);
                assert!(made.insert(handle));
                let (masks, _) = self.call(54, &[handle], &[])?;
                assert_eq!(payload, masks.to_le_bytes());
            }
            for handle in made {
                self.call(11, &[handle], &[])?;
            }
            // Pipeline answers match ops 14 and 15.
            request += 1;
            let body = inner(
                21,
                &[0x30000, 1],
                source(fresh.wrapping_add(9000)).as_bytes(),
            );
            self.call(66, &[request, 21], &body)?;
            let library = outcome(&mut game).1;
            request += 1;
            self.call(66, &[request, 9], &inner(9, &[library], b"k0"))?;
            let (_, handle, payload) = outcome(&mut game);
            let mut expected = self.call(14, &[handle], &[])?.0.to_le_bytes().to_vec();
            expected.extend(self.call(15, &[handle], &[])?.0.to_le_bytes());
            assert_eq!(payload, expected);
            self.call(11, &[handle], &[])?;

            // A renderer that ends answers every creation, run or not.
            let first = request + 1;
            for i in 1..=40 {
                request += 1;
                let name = format!("k{i}");
                self.call(66, &[request, 9], &inner(9, &[library], name.as_bytes()))?;
            }
            // The option cannot be set once the peer is gone.
            game.set_read_timeout(Some(Duration::from_secs(60)))?;
            drop(self);
            let (mut answered, mut compiled) = (BTreeSet::new(), 0);
            while let Some(record) = read_record(&mut game) {
                assert_eq!(record.0, CREATED);
                assert!(record.1 >= first && answered.insert(record.1));
                compiled += usize::from(record.2 != 0);
            }
            assert_eq!(answered.len(), 40);
            eprintln!(
                "creation at teardown: {compiled} compiled, {} abandoned",
                40 - compiled
            );
            Ok(())
        }
    }
}
