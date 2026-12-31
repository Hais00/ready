// SPDX-License-Identifier: GPL-3.0-only
//! Creation of resources, from any thread.
//!
//! The runtime's device is a shared handle whose creation calls synchronize
//! themselves, so a creation needs the request thread only for what the session
//! keeps: the numbers, charges, places and indices below. Each has a lock of its
//! own, held for a lookup and never across a Vulkan call. (Growing a heap is the
//! exception, and only the request thread grows one.) Where two are held, heaps
//! come before stock.
//!
//! New objects reach the request thread's tables through `made`, which it empties
//! before every request. A client learns a handle from the call that made it and
//! names it only afterwards, so the object is always there in time.
//!
//! In process, the thread that asks Metal for a resource runs `make` itself and
//! passes by the requests still queued. The client can tell the difference only
//! by what a queued release has not given back yet: room in a heap or in a shared
//! block, device memory, an index. `make` then answers [`Later`], and the request
//! takes its place in the queue, behind those releases.
use super::*;
use crate::compile_queue::{Job, Pool};
use creation::{Behind, Built, Samplers};
use std::sync::atomic::AtomicBool;
use std::sync::{MutexGuard, RwLock};

/// The request has to wait for its turn behind what is queued.
#[derive(Debug)]
pub(crate) struct Later;

impl std::fmt::Display for Later {
    fn fmt(&self, out: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        out.write_str("nothing free before the queued releases")
    }
}

impl std::error::Error for Later {}

/// A creation's reply: its value, and words that follow it.
#[derive(Clone, Copy, Debug, Default)]
pub(crate) struct Answer {
    pub value: u64,
    words: [u64; 5],
    count: usize,
}

impl Answer {
    pub(super) fn new(value: u64, words: &[u64]) -> Self {
        let mut answer = Self {
            value,
            count: words.len(),
            ..Self::default()
        };
        answer.words[..words.len()].copy_from_slice(words);
        answer
    }

    pub fn words(&self) -> &[u64] {
        &self.words[..self.count]
    }
}

/// Handles and what they are charged with.
#[derive(Default)]
struct Stock {
    id: u64,
    charges: HashMap<u64, u64>,
    live: u64,
}

impl Stock {
    fn allocate(&mut self, charge: u64) -> Result<u64> {
        if self.charges.len() >= MAX_OBJECTS || charge > MAX_LIVE - self.live {
            return Err("session memory limit".into());
        }
        self.id = self.id.checked_add(1).ok_or("exhausted handles")?;
        self.charges.insert(self.id, charge);
        self.live += charge;
        Ok(self.id)
    }

    fn take(&mut self, handle: u64) -> Option<u64> {
        let charge = self.charges.remove(&handle)?;
        self.live -= charge;
        Some(charge)
    }
}

/// Indices of a descriptor table. One of a released object is free again once
/// the submissions received before the release are over, because its next owner
/// overwrites the descriptor.
#[derive(Default)]
pub(super) struct Indices {
    pub(super) fresh: std::ops::Range<u32>,
    pub(super) free: Vec<u32>,
    retired: VecDeque<(u64, u32)>,
}

impl Indices {
    pub(super) fn new(range: std::ops::Range<u32>) -> Self {
        Self {
            fresh: range,
            ..Self::default()
        }
    }

    pub(super) fn take(&mut self) -> Option<u32> {
        self.free.pop().or_else(|| self.fresh.next())
    }

    pub(super) fn retire(&mut self, at: u64, index: u32) {
        self.retired.push_back((at, index));
    }

    pub(super) fn reclaim(&mut self, done: u64) {
        while self.retired.front().is_some_and(|(at, _)| *at <= done) {
            let (_, index) = self.retired.pop_front().unwrap();
            self.free.push(index);
        }
    }

    pub(super) fn retiring(&self) -> bool {
        !self.retired.is_empty()
    }
}

#[derive(Default)]
struct Programs {
    libraries: HashMap<u64, rt::Library>,
    specializations: HashMap<u64, specialize::Specialization>,
}

/// What a view is made of, by the handle of its parent.
enum Known {
    Buffer(rt::Buffer),
    Texture { raw: rt::Texture, indexed: bool },
}

/// Room in shared memory for one buffer.
enum Shared {
    Made(Buffer),
    /// Over the budget, or the device has no such memory left.
    Full,
    /// The client maps nothing: the ordinary placement.
    Off,
}

pub(crate) struct Maker {
    device: rt::Device,
    bc: bool,
    pyrowave: bool,
    /// An asynchronous session: replies carry what a client would ask next.
    session: AtomicBool,
    /// Highest submission serial received, and highest whose outcome is known.
    pub(super) issued: AtomicU64,
    pub(super) done: Arc<AtomicU64>,
    stock: Mutex<Stock>,
    heaps: Mutex<heap::Heaps>,
    shares: Mutex<share::Shares>,
    pub(super) textures: Mutex<Indices>,
    pub(super) samplers: Samplers,
    programs: RwLock<Programs>,
    known: Mutex<HashMap<u64, Known>>,
    made: Mutex<Vec<(u64, Built)>>,
    /// None once the session is closing.
    compilers: Mutex<Option<Pool>>,
    /// Releases and returned reservations still queued in front of the request
    /// thread. Room is exact only without any.
    pub(crate) giving: AtomicU64,
}

fn lock<T>(mutex: &Mutex<T>) -> MutexGuard<'_, T> {
    mutex.lock().unwrap_or_else(PoisonError::into_inner)
}

/// A handle with its charge, given back unless the object was made.
struct Reservation<'a> {
    maker: &'a Maker,
    id: u64,
    kept: bool,
}

impl Reservation<'_> {
    fn keep(mut self) -> u64 {
        self.kept = true;
        self.id
    }
}

impl Drop for Reservation<'_> {
    fn drop(&mut self) {
        if !self.kept {
            lock(&self.maker.stock).take(self.id);
        }
    }
}

/// An index of the texture table, given back unless a texture took it.
struct Index<'a> {
    maker: &'a Maker,
    index: Option<u32>,
}

impl Index<'_> {
    fn keep(mut self) -> Option<u32> {
        self.index.take()
    }
}

impl Drop for Index<'_> {
    fn drop(&mut self) {
        if let Some(index) = self.index {
            lock(&self.maker.textures).free.push(index);
        }
    }
}

/// Whether a creation passes by the queue, or runs in its turn on the request
/// thread, where a refusal is final.
#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum Turn {
    Ahead,
    Own,
}

impl Turn {
    /// Nothing free: final in its own turn.
    fn full<T>(self, reason: impl Into<Box<dyn std::error::Error>>) -> Result<T> {
        match self {
            Self::Ahead => Err(Later.into()),
            Self::Own => Err(reason.into()),
        }
    }

    /// A runtime error. Memory can come back with a queued release.
    fn failed<T>(self, error: rt::Error) -> Result<T> {
        if share::out_of_memory(&error) {
            self.full(error)
        } else {
            Err(error.into())
        }
    }
}

impl Maker {
    pub(super) fn new(device: &rt::Device, bc: bool, pyrowave: bool, share_budget: u64) -> Self {
        Self {
            device: device.clone(),
            bc,
            pyrowave,
            session: AtomicBool::new(false),
            issued: AtomicU64::new(0),
            done: Arc::default(),
            stock: Mutex::default(),
            heaps: Mutex::default(),
            shares: Mutex::new(share::Shares::new(share_budget)),
            textures: Mutex::new(Indices::new(rt::IndexClass::Texture.range())),
            samplers: Samplers::new(rt::IndexClass::Sampler.range()),
            programs: RwLock::default(),
            known: Mutex::default(),
            made: Mutex::default(),
            compilers: Mutex::new(Some(Pool::default())),
            giving: AtomicU64::new(0),
        }
    }

    pub(super) fn device(&self) -> &rt::Device {
        &self.device
    }

    pub(super) fn supports_bc(&self) -> bool {
        self.bc
    }

    /// Submissions of an asynchronous session not yet completed.
    fn inflight(&self) -> u64 {
        let issued = self.issued.load(Ordering::Acquire);
        issued.saturating_sub(self.done.load(Ordering::Acquire))
    }

    pub(super) fn start_session(&self) {
        self.session.store(true, Ordering::Release);
    }

    fn asynchronous(&self) -> bool {
        self.session.load(Ordering::Acquire)
    }

    pub(super) fn shares(&self) -> MutexGuard<'_, share::Shares> {
        lock(&self.shares)
    }

    pub(crate) fn heaps(&self) -> MutexGuard<'_, heap::Heaps> {
        lock(&self.heaps)
    }

    #[cfg(test)]
    pub(super) fn live(&self) -> u64 {
        lock(&self.stock).live
    }

    fn reserve(&self, charge: u64, turn: Turn) -> Result<Reservation<'_>> {
        let id = match lock(&self.stock).allocate(charge) {
            Ok(id) => id,
            Err(error) => return turn.full(error),
        };
        Ok(Reservation {
            maker: self,
            id,
            kept: false,
        })
    }

    fn texture_index(&self, wanted: bool, turn: Turn) -> Result<Index<'_>> {
        let index = if wanted {
            let mut slots = lock(&self.textures);
            slots.reclaim(self.done.load(Ordering::Acquire));
            let Some(index) = slots.take() else {
                return turn.full(NoIndex);
            };
            Some(index)
        } else {
            None
        };
        Ok(Index { maker: self, index })
    }

    /// Hands a new object over to the request thread, and remembers what views
    /// of it are made from.
    fn deliver(&self, handle: Reservation<'_>, built: Built) -> u64 {
        let known = match &built {
            Built::Buffer(buffer) => Some(Known::Buffer(buffer.raw.clone())),
            Built::Texture { texture, .. } => Some(Known::Texture {
                raw: texture.raw.clone(),
                indexed: texture.index.is_some(),
            }),
            _ => None,
        };
        let id = handle.keep();
        if let Some(known) = known {
            lock(&self.known).insert(id, known);
        }
        lock(&self.made).push((id, built));
        id
    }

    /// The objects made since the last call, oldest first.
    pub(super) fn take_made(&self) -> Vec<(u64, Built)> {
        std::mem::take(&mut *lock(&self.made))
    }

    /// The client gave the handle up: no view of it can be asked for again.
    pub(crate) fn forget(&self, handle: u64) {
        let gone = lock(&self.known).remove(&handle);
        drop(gone);
    }

    /// The handle is gone from every table. Its charge ends, with that of the heap
    /// it was the last resource of. Returns that heap: the caller drops it.
    pub(super) fn retire(&self, handle: u64) -> Result<Option<heap::Heap>> {
        self.forget(handle);
        {
            let mut programs = self.programs.write().unwrap_or_else(PoisonError::into_inner);
            programs.libraries.remove(&handle);
            programs.specializations.remove(&handle);
        }
        let mut heaps = self.heaps();
        let mut stock = lock(&self.stock);
        let charge = stock.charges.remove(&handle).ok_or("invalid Metal object")?;
        let (ended, heap) = heaps.retire(handle, charge);
        stock.live -= ended;
        Ok(heap)
    }

    /// Requests `make` answers. Everything else needs the request thread.
    pub(crate) fn makes(op: u32) -> bool {
        matches!(op, 3 | 6 | 19 | 22 | 23 | 25..=31 | 36)
    }

    /// Requests that compile or read a library: `compile` runs them.
    pub(crate) fn compiles(op: u32) -> bool {
        matches!(op, 2 | 9 | 10 | 20 | 21 | 32)
    }

    pub(crate) fn make(
        &self,
        op: u32,
        a: [u64; 8],
        payload: &[u8],
        prepared: Option<&PreparedHeapTexture>,
        turn: Turn,
    ) -> Result<Answer> {
        match op {
            3 => self.buffer(a, turn),
            6 => self.texture(a, turn),
            19 => self.sampler(payload, turn),
            22 => Ok(Answer::new(u64::from(self.bc), &[])),
            23 => self.specialization(a, payload, turn),
            25..=28 => self.heap_request(op, a, payload, prepared, turn),
            29 | 30 => self.view(op, a, payload, turn),
            31 if payload.is_empty() && a[2..] == [0; 6] => {
                let format = rt::PixelFormat::try_from(checked32(a[0])?)?;
                let alignment = match a[1] {
                    0 => self.device.minimum_linear_texture_alignment(format)?,
                    1 => self.device.minimum_texture_buffer_alignment(format)?,
                    _ => return Err("invalid texture alignment selector".into()),
                };
                Ok(Answer::new(alignment, &[]))
            }
            36 if a == [0; 8] && payload.is_empty() => {
                let handle = self.reserve(0, turn)?;
                let fence = self.device.new_fence();
                Ok(Answer::new(self.deliver(handle, Built::Fence(fence)), &[]))
            }
            _ => Err("unknown request".into()),
        }
    }

    // ---- buffers ----

    /// Standalone Shared storage: the client maps it for the buffer's life.
    fn shared_buffer(&self, length: u64) -> Result<(Shared, u64, u64)> {
        if !self.asynchronous() || length == 0 || length > MAX_BUFFER {
            return Ok((Shared::Off, 0, 0));
        }
        if !self.shares().connected() {
            return Ok((Shared::Off, 0, 0));
        }
        let taken = share::Shares::allocate(&self.shares, &self.device, length)?;
        let Some(range) = taken else {
            return Ok((Shared::Full, 0, 0));
        };
        // The range may have held an earlier buffer of this session. A failure
        // gives it back; its block stays published.
        let raw = match self
            .device
            .new_buffer(range.block.id, range.offset, length, Some(0))
        {
            Ok(raw) => raw,
            Err(error) => {
                self.shares().undo(range);
                return Err(error.into());
            }
        };
        let (share, offset) = (range.share, range.offset);
        let buffer = Buffer {
            raw,
            _allocation: range.block.clone(),
            shared: true,
            range: Some(range),
            twin: None,
        };
        Ok((Shared::Made(buffer), share, offset))
    }

    fn buffer(&self, a: [u64; 8], turn: Turn) -> Result<Answer> {
        if !matches!(a[1], 0..=2) {
            return Err("unsupported buffer storage mode".into());
        }
        // First, so that a refusal takes no memory.
        let handle = self.reserve(a[0], turn)?;
        if a[1] == 0 {
            match self.shared_buffer(a[0])? {
                (Shared::Made(buffer), share, offset) => {
                    let address = buffer.raw.gpu_address();
                    let id = self.deliver(handle, Built::Buffer(buffer));
                    return Ok(Answer::new(id, &[share, offset, address]));
                }
                (Shared::Full, ..) if turn == Turn::Ahead => return Err(Later.into()),
                _ => {}
            }
        }
        // Keep small, frequently updated constants in coherent shared
        // memory. Large buffers and immutable geometry stay on the card.
        let class = if a[1] == 2 || a[0] >= LOCAL_THRESHOLD {
            rt::MemoryClass::Private
        } else {
            rt::MemoryClass::Shared
        };
        if a[0] == 0 || a[0] > MAX_BUFFER {
            return Err("unsupported Metal buffer size".into());
        }
        let buffer = match Buffer::place(&self.device, a[0], class) {
            Ok(buffer) => buffer,
            Err(error) => return turn.failed(error),
        };
        let address = buffer.raw.gpu_address();
        let id = self.deliver(handle, Built::Buffer(buffer));
        Ok(if self.asynchronous() {
            Answer::new(id, &[0, 0, address])
        } else {
            Answer::new(id, &[])
        })
    }

    // ---- textures, views, samplers ----

    fn described(&self, a: [u64; 8], in_heap: bool) -> Result<(Shape, rt::TextureDescriptor)> {
        describe_texture(a, in_heap, self.bc, self.pyrowave)
    }

    fn indexed(shape: &Shape, d: &rt::TextureDescriptor) -> bool {
        !matches!(shape.format, 250 | DEPTH32 | 253 | 260 | 261)
            || d.usage.is_empty()
            || d.usage
                .intersects(rt::TextureUsage::SHADER_READ | rt::TextureUsage::SHADER_WRITE)
    }

    fn sampled(&self, id: u64, bits: u64) -> Answer {
        // An asynchronous client learns resource IDs without another request.
        if self.asynchronous() {
            Answer::new(id, &[bits])
        } else {
            Answer::new(id, &[])
        }
    }

    fn texture(&self, a: [u64; 8], turn: Turn) -> Result<Answer> {
        let (shape, d) = self.described(a, false)?;
        let handle = self.reserve(shape.size(), turn)?;
        let index = self.texture_index(Self::indexed(&shape, &d), turn)?;
        let raw = match self.device.new_texture(&d, index.index) {
            Ok(raw) => raw,
            Err(error) => return turn.failed(error),
        };
        let texture = Texture {
            raw,
            index: index.keep(),
            shape,
        };
        let bits = texture.resource_bits();
        let id = self.deliver(
            handle,
            Built::Texture {
                texture,
                parent: None,
                placed: Some(false),
            },
        );
        Ok(self.sampled(id, bits))
    }

    fn view(&self, op: u32, a: [u64; 8], payload: &[u8], turn: Turn) -> Result<Answer> {
        // A clone of the parent, so that nothing is locked while the view is made.
        let parent = match lock(&self.known).get(&a[0]) {
            Some(Known::Buffer(raw)) => Known::Buffer(raw.clone()),
            Some(Known::Texture { raw, indexed }) => Known::Texture {
                raw: raw.clone(),
                indexed: *indexed,
            },
            None => return Err("unknown view parent".into()),
        };
        let (raw, index, handle) = match (op, parent) {
            (29, Known::Texture { raw, indexed }) if payload.is_empty() => {
                let view = views::TextureView::parse(a)?;
                let handle = self.reserve(0, turn)?;
                let index = self.texture_index(indexed, turn)?;
                (view.make(&raw, index.index), index, handle)
            }
            (30, Known::Buffer(buffer)) if a[3..] == [0; 5] => {
                let (shape, d) = self.described(heap::texture_args(payload)?, true)?;
                let view = views::BufferView::plan(&buffer, d, a[1], a[2])?;
                let handle = self.reserve(if view.copies { shape.size() } else { 0 }, turn)?;
                let index = self.texture_index(true, turn)?;
                (view.make(&buffer, index.index), index, handle)
            }
            (29, _) => return Err("unknown texture".into()),
            (30, _) => return Err("unknown buffer".into()),
            _ => return Err("invalid Metal texture view request".into()),
        };
        let raw = match raw {
            Ok(raw) => raw,
            Err(error) => return turn.failed(error),
        };
        let shape = views::view_shape(raw.descriptor(), self.bc)?;
        let texture = Texture {
            raw,
            index: index.keep(),
            shape,
        };
        let bits = texture.resource_bits();
        let id = self.deliver(
            handle,
            Built::Texture {
                texture,
                parent: Some(a[0]),
                placed: None,
            },
        );
        Ok(self.sampled(id, bits))
    }

    fn sampler(&self, payload: &[u8], turn: Turn) -> Result<Answer> {
        let d = state::sampler(payload)?;
        let handle = self.reserve(1, turn)?;
        self.samplers.reclaim(self.done.load(Ordering::Acquire));
        let Some(slot) = self.samplers.take() else {
            return turn.full(NoIndex);
        };
        let state = match self.device.new_sampler_state(&d, slot) {
            Ok(state) => state,
            Err(error) => {
                self.samplers.free(slot);
                return turn.failed(error);
            }
        };
        let bits = state.gpu_resource_id().to_bits();
        let id = self.deliver(handle, Built::Sampler(state, slot));
        Ok(self.sampled(id, bits))
    }

    // ---- heaps ----

    fn buffer_fit(&self, length: u64, options: u64) -> Result<rt::SizeAndAlign> {
        heap::buffer_storage(options)?;
        if length == 0 || length > MAX_BUFFER {
            return Err("unsupported Metal buffer size".into());
        }
        Ok(self.device.heap_buffer_size_and_align(length, options))
    }

    fn heap_request(
        &self,
        op: u32,
        a: [u64; 8],
        payload: &[u8],
        prepared: Option<&PreparedHeapTexture>,
        turn: Turn,
    ) -> Result<Answer> {
        match op {
            25 if payload.is_empty() && a[3..] == [0; 5] => {
                let left = MAX_LIVE - lock(&self.stock).live;
                let made = heap::Heap::new(&self.device, a[0], a[1], a[2], left, MAX_BUFFER);
                let heap = match made {
                    Ok(heap) => heap,
                    Err(error) if a[0] > 0 && a[1] <= 2 && a[2] <= 1 => return turn.full(error),
                    Err(error) => return Err(error),
                };
                // take_block rounds to the device's allocation granularity.
                let id = self.reserve(heap.charge, turn)?.keep();
                self.heaps().insert(id, heap);
                Ok(Answer::new(id, &[]))
            }
            26 if a[3..] == [0; 5] => {
                let pair = match a[0] {
                    0 if payload.is_empty() => {
                        let fit = self.buffer_fit(a[1], a[2])?;
                        [fit.size, fit.align]
                    }
                    1 if a[1] == 0 && a[2] == 0 => {
                        let (_, d) = self.described(heap::texture_args(payload)?, true)?;
                        let fit = self.device.heap_texture_size_and_align(&d)?;
                        [fit.size, fit.align]
                    }
                    // What is free counts every release that came before.
                    2 | 3 if turn == Turn::Ahead && self.giving.load(Ordering::Acquire) != 0 => {
                        return Err(Later.into())
                    }
                    2 if payload.is_empty() => self.heaps().get(a[1])?.stats(a[2])?,
                    3 if payload.is_empty() => {
                        let heaps = self.heaps();
                        let live = lock(&self.stock).live;
                        heaps.get(a[1])?.available(&self.device, a[2], live, MAX_LIVE)?
                    }
                    _ => return Err("invalid heap query".into()),
                };
                Ok(Answer::new(0, &pair))
            }
            27 if payload.is_empty() && a[4..] == [0; 4] => self.heap_buffer(a, turn),
            28 if a[2..] == [0; 6] => {
                self.heap_texture(a[0], a[1], heap::texture_args(payload)?, prepared, turn)
            }
            _ => Err("invalid Metal heap request".into()),
        }
    }

    /// Takes the bytes for a new resource. They are its own from here on, so the
    /// heap is not locked while the resource is made.
    #[allow(clippy::too_many_arguments)]
    fn place(
        &self,
        handle: u64,
        heap: u64,
        storage: u64,
        offset: u64,
        fit: rt::SizeAndAlign,
        texture: bool,
        turn: Turn,
    ) -> Result<Placed<'_>> {
        let mut heaps = self.heaps();
        let found = heaps.get_mut(heap)?;
        let p = match found.fit(heap, storage, offset, fit)? {
            Some(p) => p,
            None if turn == Turn::Ahead => return Err(Later.into()),
            None => {
                let inflight = self.inflight();
                let live = &mut lock(&self.stock).live;
                found.grow(&self.device, heap, offset, fit, texture, inflight, live, MAX_LIVE)?
            }
        };
        let placed = Placed {
            maker: self,
            handle,
            range: found.range(p),
            block: found.block(p).clone(),
            returned: found.overlaps_returned(p),
            at: p,
            kept: false,
        };
        heaps.commit(handle, p);
        Ok(placed)
    }

    fn heap_buffer(&self, a: [u64; 8], turn: Turn) -> Result<Answer> {
        let (heap, offset, length, options) = (a[0], a[1], a[2], a[3]);
        let fit = self.buffer_fit(length, options)?;
        let storage = heap::buffer_storage(options)?;
        let handle = self.reserve(0, turn)?;
        let place = self.place(handle.id, heap, storage, offset, fit, false, turn)?;
        let local = place.at.local;
        let raw = match self.device.new_heap_buffer(place.range, local, length) {
            Ok(raw) => raw,
            Err(error) => return turn.failed(error),
        };
        // A newly placed buffer may reuse uninitialized bytes. Clear only
        // its own region, without a host allocation the size of the heap.
        // Over a returned reservation the clear would run ahead of command
        // buffers that still use the old resource, and Metal promises no
        // zeros in a heap.
        if !place.returned {
            if let Some(ptr) = raw.contents() {
                // SAFETY: this is a fresh, exclusive placement in a mapped
                // block. No queued command can still be using the same bytes.
                unsafe { std::ptr::write_bytes(ptr.as_ptr(), 0, length as usize) };
            } else {
                self.device.zero_block_range(place.block.id, local, length)?;
            }
        }
        // A Shared heap's block is mapped by the client, within the budget.
        let share = if self.asynchronous() && storage == 0 {
            self.shares().publish(&place.block).unwrap_or(0)
        } else {
            0
        };
        let address = raw.gpu_address();
        let (block, p) = place.keep();
        let buffer = Buffer {
            raw,
            _allocation: block,
            shared: share != 0,
            range: None,
            twin: None,
        };
        let id = self.deliver(handle, Built::Buffer(buffer));
        Ok(if self.asynchronous() {
            Answer::new(id, &[p.offset, p.size, share, p.local, address])
        } else {
            Answer::new(id, &[p.offset, p.size])
        })
    }

    fn heap_texture(
        &self,
        heap: u64,
        offset: u64,
        a: [u64; 8],
        prepared: Option<&PreparedHeapTexture>,
        turn: Turn,
    ) -> Result<Answer> {
        let (shape, d) = self.described(a, true)?;
        let fit = match prepared.and_then(|prepared| prepared.fit_for(a)) {
            Some(fit) => fit,
            None => self.device.heap_texture_size_and_align(&d)?,
        };
        // A Shared heap on a discrete GPU uses an additional, device-
        // local image in the runtime. Only this extra storage is charged.
        let extra = if a[4] != 2 && !self.device.has_unified_memory() {
            fit.size
        } else {
            0
        };
        let handle = self.reserve(extra, turn)?;
        let index = self.texture_index(Self::indexed(&shape, &d), turn)?;
        let place = self.place(handle.id, heap, a[4], offset, fit, true, turn)?;
        let made = self
            .device
            .new_heap_texture(&d, index.index, place.range, place.at.local);
        let raw = match made {
            Ok(raw) => raw,
            Err(error) => return turn.failed(error),
        };
        let (_, p) = place.keep();
        let texture = Texture {
            raw,
            index: index.keep(),
            shape,
        };
        let bits = texture.resource_bits();
        let id = self.deliver(
            handle,
            Built::Texture {
                texture,
                parent: None,
                placed: Some(true),
            },
        );
        Ok(if self.asynchronous() {
            Answer::new(id, &[p.offset, p.size, bits])
        } else {
            Answer::new(id, &[p.offset, p.size])
        })
    }

    // ---- libraries and pipelines ----

    pub(super) fn function(&self, library: u64, name: &[u8]) -> Result<rt::StageSource> {
        let programs = self.programs.read().unwrap_or_else(PoisonError::into_inner);
        let name = symbol(name)?;
        if let Some(alias) = programs.specializations.get(&library) {
            let function = alias.function(&programs.libraries, name)?;
            return Ok(rt::StageSource::Function(function));
        }
        let library = programs
            .libraries
            .get(&library)
            .ok_or("unknown Metal library")?;
        Ok(rt::StageSource::Function(rt::FunctionDescriptor::new(
            library.function(name)?,
        )))
    }

    /// Op 2 on the request thread, whose payload needs no copy.
    pub(super) fn add_library(&self, built: Built, turn: Turn) -> Result<Answer> {
        let Built::Library(_, length, _) = built else {
            return Err("expected a compiled Metal library".into());
        };
        let handle = self.reserve(length, turn)?.keep();
        self.compiled(handle, Ok(built))
    }

    fn specialization(&self, a: [u64; 8], payload: &[u8], turn: Turn) -> Result<Answer> {
        let function = specialize::Specialization::parse(a[0], a[1], a[2], payload)?;
        let handle = self.reserve(payload.len() as u64, turn)?;
        let mut programs = self.programs.write().unwrap_or_else(PoisonError::into_inner);
        function.validate(&programs.libraries)?;
        let id = handle.keep();
        programs.specializations.insert(id, function);
        Ok(Answer::new(id, &[]))
    }

    /// Op 13: the functions of a library, each a stage, a name and a zero.
    pub(crate) fn functions(&self, library: u64) -> Result<Vec<u8>> {
        let programs = self.programs.read().unwrap_or_else(PoisonError::into_inner);
        let library = programs
            .libraries
            .get(&library)
            .ok_or("unknown Metal library")?;
        let mut names = Vec::new();
        for f in library.functions() {
            let code = match f.stage {
                FunctionStage::Vertex => 1,
                FunctionStage::Fragment => 2,
                FunctionStage::Kernel => 3,
                FunctionStage::Visible => 5,
                FunctionStage::Intersection => 6,
                FunctionStage::Mesh => 7,
                FunctionStage::Object => 8,
                _ => continue,
            };
            let name = symbol(f.name.as_bytes())?;
            if names.len() + name.len() + 2 > 4 << 20 {
                return Err("library symbol list too large".into());
            }
            names.push(code);
            names.extend_from_slice(name.as_bytes());
            names.push(0);
        }
        Ok(names)
    }

    /// Everything a compile takes from the session, resolved now, in request
    /// order: a library released after this is no longer needed.
    pub(super) fn compilation(
        self: &Arc<Self>,
        op: u32,
        a: [u64; 8],
        payload: &[u8],
        behind: Behind,
        turn: Turn,
    ) -> Result<Compilation> {
        // The compiled size of a source is unknown: hold the most it may be.
        let held = if op == 21 {
            (MAX_LIBRARY as u64).min(MAX_LIVE - lock(&self.stock).live)
        } else if op == 2 {
            payload.len() as u64
        } else {
            1
        };
        let work: Box<dyn FnOnce() -> Result<Built> + Send> = if matches!(op, 2 | 21) {
            let source = payload.to_vec();
            Box::new(move || creation::library(op, a, &source, held))
        } else {
            let build = self.plan(op, a, payload)?;
            let maker = self.clone();
            Box::new(move || build(&maker.samplers, &behind))
        };
        let handle = self.reserve(held, turn)?.keep();
        Ok(Compilation {
            maker: self.clone(),
            handle,
            bytes: payload.len(),
            // Near the limit a held maximum would refuse what comes next.
            // Compile in order then, and hold nothing longer than the compile.
            inline: op == 21 && held < MAX_LIBRARY as u64,
            work,
        })
    }

    /// The object of a compile, or its charge given back.
    fn compiled(&self, handle: u64, built: Result<Built>) -> Result<Answer> {
        let built = match built {
            Ok(built) => built,
            Err(error) => {
                lock(&self.stock).take(handle);
                return Err(error);
            }
        };
        let answer = built.answer(handle);
        match built {
            Built::Library(library, length, file) => {
                crate::timing::library(handle, file);
                {
                    let mut stock = lock(&self.stock);
                    if let Some(charge) = stock.charges.get_mut(&handle) {
                        let held = std::mem::replace(charge, length);
                        stock.live = stock.live - held + length;
                    }
                }
                let mut programs = self.programs.write().unwrap_or_else(PoisonError::into_inner);
                programs.libraries.insert(handle, library);
            }
            built => lock(&self.made).push((handle, built)),
        }
        Ok(answer)
    }

    /// Runs a compile on a thread of the pool, with a stack made for it.
    pub(super) fn submit(&self, bytes: usize, inline: bool, job: Job) {
        debug_assert!(bytes <= MAX_LIBRARY);
        let mut pool = lock(&self.compilers);
        match pool.as_mut() {
            Some(pool) if !inline => pool.submit(job),
            Some(_) => {
                drop(pool);
                Pool::new(0).submit(job);
            }
            None => {
                drop(pool);
                job.abandon();
            }
        }
    }

    /// Ends the compiling threads. What had not started is answered as abandoned.
    pub(super) fn close(&self) {
        let pool = lock(&self.compilers).take();
        drop(pool);
    }
}

/// Bytes taken in a heap, given back unless a resource took them.
struct Placed<'a> {
    maker: &'a Maker,
    handle: u64,
    range: rt::HeapRange,
    block: rt::Block,
    returned: bool,
    at: heap::Placement,
    kept: bool,
}

impl Placed<'_> {
    fn keep(mut self) -> (rt::Block, heap::Placement) {
        self.kept = true;
        (self.block.clone(), self.at)
    }
}

impl Drop for Placed<'_> {
    fn drop(&mut self) {
        if !self.kept {
            // The heap itself stays: its client is the caller.
            self.maker.heaps().retire(self.handle, 0);
        }
    }
}

/// Every index is taken. The request thread can wait for the submissions that
/// still use the released ones.
#[derive(Debug)]
pub(super) struct NoIndex;

impl std::fmt::Display for NoIndex {
    fn fmt(&self, out: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        out.write_str("no descriptor indices")
    }
}

impl std::error::Error for NoIndex {}

/// A compile that needs no more of the session than it holds.
pub(super) struct Compilation {
    maker: Arc<Maker>,
    pub(super) handle: u64,
    bytes: usize,
    inline: bool,
    work: Box<dyn FnOnce() -> Result<Built> + Send>,
}

impl Compilation {
    /// On this thread.
    pub(super) fn run(self) -> Result<Answer> {
        let built = (self.work)();
        self.maker.compiled(self.handle, built)
    }

    /// On a thread of the pool. `done` hears the outcome exactly once.
    pub(super) fn start(
        self,
        op: u32,
        begun: impl FnOnce() + Send + 'static,
        done: impl FnOnce(std::result::Result<Answer, String>) + Send + 'static,
    ) {
        let Self {
            maker,
            handle,
            bytes,
            inline,
            work,
        } = self;
        let finisher = maker.clone();
        let job = Job::new(
            bytes,
            move || {
                begun();
                // A string: an error here need not be Send.
                work().map_err(|error| crate::diagnostic::describe(op, error.as_ref()))
            },
            move |result: std::result::Result<Built, String>| {
                // In the tables' list before the client can learn the handle.
                let result = finisher
                    .compiled(handle, result.map_err(Into::into))
                    .map_err(|error| error.to_string());
                done(result);
            },
        );
        maker.submit(bytes, inline, job);
    }
}

/// Runs a request that compiles while the calling thread waits. Not on the
/// request thread, which would wait with it.
pub(crate) fn compile_ahead(
    maker: &Arc<Maker>,
    op: u32,
    a: [u64; 8],
    payload: &[u8],
) -> Result<Answer> {
    let received = crate::profile::now();
    let work = maker.compilation(op, a, payload, None, Turn::Ahead)?;
    let started = Arc::new(AtomicU64::new(0));
    let starting = started.clone();
    let (answer, outcome) = std::sync::mpsc::sync_channel(1);
    work.start(
        op,
        move || starting.store(crate::profile::now(), Ordering::Relaxed),
        move |result| {
            let _ = answer.send(result);
        },
    );
    let result = outcome.recv().map_err(|_| "compilation abandoned")?;
    let waited = started.load(Ordering::Relaxed).saturating_sub(received);
    crate::profile::record(
        62,
        received,
        crate::profile::now(),
        0,
        u64::from(op),
        waited,
        u64::from(result.is_err()),
    );
    match result {
        Ok(answer) => Ok(answer),
        // A sampler index can still come back with a queued release.
        Err(_) if maker.samplers.exhausted() => Err(Later.into()),
        Err(reason) => Err(reason.into()),
    }
}

/// Creation is asked of several threads at once: checked by the compiler, for
/// everything a maker holds.
const _: fn() = || {
    fn shared<T: Send + Sync>() {}
    shared::<Maker>();
};
