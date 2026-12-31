// SPDX-License-Identifier: GPL-3.0-only
// All public object numbers are monotonically increasing, opaque and local to
// this session. They never represent a pointer or a native Vulkan handle.
use super::*;
use crate::wire::{Request, BULK};
use metal2vulkan::library::FunctionStage;
use std::collections::{HashMap, VecDeque};
use std::fs::File;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex, OnceLock, PoisonError};

#[path = "capture.rs"]
mod capture;
#[path = "creation.rs"]
mod creation;
#[path = "maker.rs"]
pub(crate) mod maker;
#[path = "placement.rs"]
mod placement;
#[path = "surfaces.rs"]
mod surfaces;
#[path = "views.rs"]
mod views;
use crate::commands::Commands;
use maker::{Answer, Maker, NoIndex, Turn};

const MAX_OBJECTS: usize = 131072;
const MAX_BUFFER: u64 = 1 << 30;
const LOCAL_THRESHOLD: u64 = 64 << 10;
// Two 8 MiB buffers at most, in addition to the synchronous transfer buffer.
const MAX_ASYNC_UPLOAD: u64 = 8 << 20;
const MAX_COMMAND_FLIGHT: usize = 4;
// The opt-in experiment leaves small packets and deeper bursts to the runtime's batching.
const SEND_LARGE_RECORDS: u64 = 128;
const SEND_LARGE_DEPTH: u64 = 2;
// Asynchronous sessions: command buffers live on the queue, and bytes of
// upload staging whose copy has not completed.
const MAX_LIVE_COMMANDS: u32 = 256;
const MAX_STAGED: u64 = 128 << 20;
const MAX_LIBRARY: usize = 256 << 20;
use crate::texture::Shape;
const MAX_LIVE: u64 = 32 << 30;
const DEPTH32: u32 = 252;

// The guest can bind Metal slots 0..30. Keep indirect writes separate:
// writes through an address do not make an argument table itself writable.
fn write_slots(slots: Vec<(u32, rt::BindingAccess)>, indirect: bool) -> u32 {
    let mut mask = u32::from(indirect) << 31;
    for (slot, access) in slots {
        if access != rt::BindingAccess::ReadOnly {
            mask |= 1 << slot.min(31);
        }
    }
    mask
}

pub(crate) struct Buffer {
    pub raw: rt::Buffer,
    _allocation: rt::Block,
    /// The client maps these bytes and orders its own accesses to them.
    pub(crate) shared: bool,
    /// The range to give back when a standalone shared buffer ends.
    range: Option<share::Allocation>,
    /// Its copy in video memory, once a shared buffer asked for one (op 67).
    pub twin: Option<crate::twin::Twin>,
}
impl Buffer {
    fn new(device: &rt::Device, len: u64, class: rt::MemoryClass) -> Result<Self> {
        if len == 0 || len > MAX_BUFFER {
            return Err("unsupported Metal buffer size".into());
        }
        Ok(Self::place(device, len, class)?)
    }

    fn place(
        device: &rt::Device,
        len: u64,
        class: rt::MemoryClass,
    ) -> std::result::Result<Self, rt::Error> {
        let block = device.take_buffer_block(class, len)?;
        let raw = device.new_buffer(block.id, 0, len, Some(0))?;
        Ok(Self {
            raw,
            _allocation: block,
            shared: false,
            range: None,
            twin: None,
        })
    }

    fn check(&self, offset: u64, length: u64) -> Result<()> {
        if offset > self.raw.length() || length > self.raw.length() - offset || length == 0 {
            return Err("invalid Metal buffer region".into());
        }
        Ok(())
    }

    // Only the renderer touches these mappings. A synchronous command buffer
    // completion (including the runtime's invalidations) precedes every read.
    fn read(&self, offset: u64, size: usize) -> Result<&[u8]> {
        self.check(offset, size as u64)?;
        let ptr = self.raw.contents().ok_or("no host mapping")?;
        Ok(unsafe { std::slice::from_raw_parts(ptr.as_ptr().add(offset as usize), size) })
    }

    fn write(&mut self, offset: u64, bytes: &[u8]) -> Result<()> {
        self.check(offset, bytes.len() as u64)?;
        let ptr = self.raw.contents().ok_or("no host mapping")?;
        unsafe {
            std::ptr::copy_nonoverlapping(
                bytes.as_ptr(),
                ptr.as_ptr().add(offset as usize),
                bytes.len(),
            )
        };
        Ok(())
    }
}

pub(crate) struct Texture {
    pub raw: rt::Texture,
    index: Option<u32>,
    pub shape: Shape,
}

impl Texture {
    /// What a shader finds it by, zero for a texture that no shader reaches.
    fn resource_bits(&self) -> u64 {
        self.index
            .map_or(0, |_| self.raw.gpu_resource_id().to_bits())
    }
}

struct PendingUpload {
    commands: rt::CommandBuffer,
    stage: Buffer,
}

enum Submission {
    Pending(rt::CommandBuffer),
    Complete(Result<u64>),
}

impl Submission {
    fn ready(&self) -> bool {
        match self {
            Self::Pending(commands) => matches!(
                commands.status(),
                rt::CommandBufferStatus::Completed | rt::CommandBufferStatus::Error
            ),
            Self::Complete(_) => true,
        }
    }

    fn settle(&mut self, device: &rt::Device, op: u32, wait: bool) {
        if let Self::Pending(commands) = self {
            let start = crate::profile::now();
            let result = if wait {
                wait_for_completion(commands, device)
            } else {
                // Terminal status is published after GPU work, memory
                // invalidations and timestamps. We register no handlers.
                completion_result(commands, device)
            };
            crate::profile::record(
                36,
                start,
                crate::profile::now(),
                result.as_ref().copied().unwrap_or_default(),
                u64::from(result.is_err()),
                u64::from(op),
                0,
            );
            *self = Self::Complete(result);
        }
    }

    fn error(&self) -> Option<&dyn std::error::Error> {
        match self {
            Self::Complete(Err(error)) => Some(error.as_ref()),
            _ => None,
        }
    }
}

/// Staging buffers of uploads that nobody waits for, reused once their copy
/// has completed.
#[derive(Default)]
struct Staging {
    idle: Vec<Buffer>,
    copying: VecDeque<(rt::CommandBuffer, Buffer)>,
    bytes: u64,
}

impl Staging {
    fn reap(&mut self) {
        while self.copying.front().is_some_and(|(commands, _)| {
            matches!(
                commands.status(),
                rt::CommandBufferStatus::Completed | rt::CommandBufferStatus::Error
            )
        }) {
            let (_, buffer) = self.copying.pop_front().unwrap();
            self.bytes -= buffer.raw.length();
            self.idle.push(buffer);
        }
        let mut idle: u64 = self.idle.iter().map(|b| b.raw.length()).sum();
        while idle > MAX_STAGED {
            idle -= self.idle.remove(0).raw.length();
        }
    }

    /// Room for `len` bytes. Waits only for the oldest copies, and only while
    /// too much is in flight.
    fn take(&mut self, device: &rt::Device, len: u64) -> Result<Buffer> {
        let size = len.next_power_of_two().max(64 << 10);
        self.reap();
        while self.bytes + size > MAX_STAGED {
            let Some((commands, _)) = self.copying.front() else {
                break;
            };
            commands.wait_until_completed()?;
            self.reap();
        }
        let fit = (0..self.idle.len())
            .filter(|&i| self.idle[i].raw.length() >= len)
            .min_by_key(|&i| self.idle[i].raw.length());
        match fit {
            Some(i) => Ok(self.idle.swap_remove(i)),
            None => Buffer::new(device, size, rt::MemoryClass::Shared),
        }
    }
}

/// What an asynchronous session (op 59) adds. Serials and tickets are the
/// client's numbers, and every one received gets exactly one event.
struct Session {
    creations: creation::Creations,
    // Dropped before the event stream, to which it writes.
    presenter: Option<present::Presenter>,
    /// Highest submission serial and presentation ticket received.
    issued: u64,
    tickets: u64,
    /// Highest serial whose outcome is known.
    done: Arc<AtomicU64>,
    /// The first failure. Later work may depend on what failed, so it is sticky.
    failure: Arc<OnceLock<String>>,
    /// The last command buffer committed without a wait, and whether the
    /// runtime may still hold it back.
    last: Option<rt::CommandBuffer>,
    unflushed: bool,
    staging: Staging,
    sink: events::Sink,
    _events: events::Events,
}

const FRAME_COST_INTERVAL_NS: u64 = 750_000_000;

#[derive(Default)]
struct FrameCosts {
    previous: Option<(u64, [u64; 16])>,
}

impl FrameCosts {
    fn sample(&mut self, now: u64, read: impl FnOnce() -> [u64; 16]) -> Option<(u64, [u64; 16])> {
        if now == 0 {
            self.previous = None;
            return None;
        }
        if let Some((then, _)) = self.previous {
            if now.checked_sub(then).is_some_and(|elapsed| elapsed < FRAME_COST_INTERVAL_NS) {
                return None;
            }
        }
        let values = read();
        let (then, previous) = self.previous.replace((now, values))?;
        if now <= then || values.iter().zip(previous).any(|(&n, old)| n < old) {
            return None;
        }
        let delta = std::array::from_fn(|index| values[index] - previous[index]);
        Some((then, delta))
    }
}

pub(crate) struct Renderer {
    session: Option<Session>,
    /// What makes the objects of the tables below.
    maker: Arc<Maker>,
    pub output: output::Output,
    pub device: rt::Device,
    pub queue: rt::CommandQueue,
    pub buffers: HashMap<u64, Buffer>,
    pub textures: HashMap<u64, Texture>,
    pub compute: HashMap<u64, rt::ComputePipelineState>,
    pub render: HashMap<u64, rt::RenderPipelineState>,
    pub samplers: HashMap<u64, (rt::SamplerState, u32)>,
    pub fences: HashMap<u64, rt::Fence>,
    views: views::Views,
    reply: [u8; 40],
    pub twins: crate::twin::Twins,
    /// The runtime's early counters at the last profile row.
    early_counted: Arc<Mutex<[u64; 4]>>,
    staging: Option<Buffer>,
    upload_stage: Option<Buffer>,
    pending_upload: Option<PendingUpload>,
    submissions: VecDeque<Submission>,
    submission_error: Option<String>,
    readbacks: readback::Readbacks,
    readback_traffic: readback::Traffic,
    gpu_readbacks: gpu_readback::GpuReadbacks,
    info: [u8; 280],
    names: Vec<u8>,
    placement: Option<std::cell::RefCell<placement::Collector>>,
    surfaces: Option<std::cell::RefCell<surfaces::Collector>>,
    capture: Option<std::cell::RefCell<capture::Collector>>,
    pub(crate) inplace: Option<crate::inplace::Mode>,
    frame_costs: FrameCosts,
    transfer_clock: Option<crate::transfer_clock::TransferClock>,
}

fn describe_texture(
    a: [u64; 8],
    in_heap: bool,
    bc: bool,
    pyrowave: bool,
) -> Result<(Shape, rt::TextureDescriptor)> {
    let w = checked32(a[0])?;
    let h = checked32(a[1])?;
    let fmt = checked32(a[2])?;
    if a[4] > 2 {
        return Err("unsupported Metal texture storage mode".into());
    }
    let [kind, levels, layers] = if a[5..] == [0, 0, 0] {
        [2, 1, 1]
    } else {
        [checked32(a[5])?, checked32(a[6])?, checked32(a[7])?]
    };
    let shape = Shape::new(w, h, fmt, kind, levels, layers, bc)?;
    let format = rt::PixelFormat::try_from(fmt)?;
    let mut d = rt::TextureDescriptor::new(rt::TextureType::try_from(kind)?, format, w, h);
    d.depth = shape.depth;
    d.array_length = if kind == 7 { 1 } else { layers };
    d.mipmap_level_count = levels;
    d.storage_mode = match (in_heap, a[4]) {
        (true, 0) => rt::StorageMode::Shared,
        (true, 1) => rt::StorageMode::Managed,
        _ => rt::StorageMode::Private,
    };
    d.usage = rt::TextureUsage::try_from(checked32(a[3])?)?;
    // A framebufferOnly drawable may still be sampled by Ready's
    // presentation pass. It stays render-only in the public Metal API.
    if pyrowave && fmt == 80 && d.usage.contains(rt::TextureUsage::RENDER_TARGET) {
        d.usage |= rt::TextureUsage::SHADER_READ;
    }
    Ok((shape, d))
}

/// The wire reader can ask the device for a heap texture's size and alignment.
/// No session state, backing memory, resource handle or descriptor index is shared.
pub(crate) struct HeapTexturePreflight {
    device: rt::Device,
    bc: bool,
    pyrowave: bool,
}

/// A read-only answer for the descriptor carried by a particular FIFO packet.
pub(crate) struct PreparedHeapTexture {
    descriptor: [u64; 8],
    fit: rt::SizeAndAlign,
}

impl PreparedHeapTexture {
    fn fit_for(&self, descriptor: [u64; 8]) -> Option<rt::SizeAndAlign> {
        (self.descriptor == descriptor).then_some(self.fit)
    }
}

impl HeapTexturePreflight {
    fn descriptor(req: &Request, payload: &[u8]) -> Option<[u64; 8]> {
        if req.op != 28 || req.size != payload.len() || req.args[0] == 0 || req.args[2..] != [0; 6] {
            return None;
        }
        heap::texture_args(payload).ok()
    }

    pub(crate) fn prepare(&self, req: &Request, payload: &[u8]) -> Option<PreparedHeapTexture> {
        let descriptor = Self::descriptor(req, payload)?;
        let start = crate::profile::now();
        let fit = describe_texture(descriptor, true, self.bc, self.pyrowave)
            .ok()
            .and_then(|(_, texture)| self.device.heap_texture_size_and_align(&texture).ok());
        let bytes = fit.as_ref().map_or(0, |fit| fit.size);
        crate::profile::record(
            65,
            start,
            crate::profile::now(),
            u64::from(req.op),
            req.size as u64,
            bytes,
            u64::from(fit.is_some()),
        );
        fit.map(|fit| PreparedHeapTexture { descriptor, fit })
    }
}

enum ArgumentQuery {
    Resource(u64),
    BufferAddress(u64),
    Limits,
}

impl ArgumentQuery {
    fn parse(a: [u64; 8], size: usize) -> Result<Self> {
        if size != 0 || a[2..].iter().any(|&v| v != 0) {
            return Err("invalid argument buffer query".into());
        }
        match (a[0], a[1]) {
            (id, 0) if id != 0 => Ok(Self::Resource(id)),
            (id, 1) if id != 0 => Ok(Self::BufferAddress(id)),
            (0, 2) => Ok(Self::Limits),
            _ => Err("invalid argument buffer query".into()),
        }
    }
}

fn argument_limits(tier: rt::ArgumentBuffersTier) -> u64 {
    // The device grants this entire range to this renderer. Zero is
    // reserved for nil; constexpr samplers share the same index space.
    let range = rt::IndexClass::Sampler.range();
    (u64::from(range.end - range.start) << 32) | u64::from(u32::from(tier))
}

pub(crate) fn symbol(bytes: &[u8]) -> Result<&str> {
    if bytes.is_empty() || bytes.len() > 4096 || bytes.contains(&0) {
        return Err("invalid Metal function".into());
    }
    Ok(std::str::from_utf8(bytes)?)
}

pub(crate) fn checked32(value: u64) -> Result<u32> {
    Ok(u32::try_from(value)?)
}
pub(crate) fn finish(commands: rt::CommandBuffer, device: &rt::Device) -> Result<u64> {
    let start = crate::profile::now();
    let result = commands
        .commit()
        .map_err(Into::into)
        .and_then(|()| wait_for_completion(&commands, device));
    crate::profile::record(
        34,
        start,
        crate::profile::now(),
        result.as_ref().copied().unwrap_or_default(),
        u64::from(result.is_err()),
        0,
        0,
    );
    result
}

fn wait_for_completion(commands: &rt::CommandBuffer, device: &rt::Device) -> Result<u64> {
    commands.wait_until_completed()?;
    completion_result(commands, device)
}

pub(crate) fn completion_result(commands: &rt::CommandBuffer, device: &rt::Device) -> Result<u64> {
    if commands.status() != rt::CommandBufferStatus::Completed {
        // Waiting for the final status can itself succeed even if execution
        // failed. Record only the typed outcome and Vulkan status. Device
        // fault records may contain addresses and are never logged.
        let reason = match commands.error() {
            Some(rt::CommandBufferError::DeviceLost { in_flight: true }) => "device lost in flight",
            Some(rt::CommandBufferError::DeviceLost { in_flight: false }) => {
                "device lost before execution"
            }
            Some(rt::CommandBufferError::NotRun) => "not run",
            Some(rt::CommandBufferError::OutOfMemory) => "out of memory",
            Some(rt::CommandBufferError::InvalidResource) => "invalid resource",
            _ => "unknown failure",
        };
        let mut message = format!("Metal command buffer failed ({reason})");
        if let Some(loss) = device.loss() {
            message.push_str(&format!(" {} result={}", loss.call, loss.result.as_raw()));
        }
        static FIRST_ERROR: std::sync::Once = std::sync::Once::new();
        FIRST_ERROR.call_once(|| eprintln!("READY_NATIVE_METAL {message}"));
        return Err(message.into());
    }
    Ok(commands
        .gpu_end_time()
        .saturating_sub(commands.gpu_start_time()))
}

impl Renderer {
    pub fn new(
        instance: &rt::Instance,
        physical: &rt::PhysicalDevice,
        device: &rt::Device,
        output: output::Output,
    ) -> Result<Self> {
        let api = instance.raw().1;
        let mut group = vk::PhysicalDeviceSubgroupProperties::default();
        let mut props = vk::PhysicalDeviceProperties2::default().push_next(&mut group);
        // Both handles come from the owner-selected instance and are live here.
        unsafe { api.get_physical_device_properties2(physical.raw(), &mut props) };
        let p = props.properties;
        let memory = unsafe { api.get_physical_device_memory_properties(physical.raw()) };
        let local = memory
            .memory_heaps_as_slice()
            .iter()
            .filter(|h| h.flags.contains(vk::MemoryHeapFlags::DEVICE_LOCAL))
            .map(|h| h.size)
            .sum::<u64>();
        let registry = std::env::var("READY_LINUX_GPU_PCI_ID")
            .ok()
            .and_then(|s| s.parse::<u64>().ok())
            .unwrap_or_default();
        let name = p.device_name_as_c_str()?.to_bytes();
        let mut info = [0u8; 280];
        info[..8].copy_from_slice(&registry.to_le_bytes());
        info[8..16].copy_from_slice(&local.to_le_bytes());
        info[16..20].copy_from_slice(&p.limits.max_compute_work_group_invocations.to_le_bytes());
        info[20..24].copy_from_slice(&group.subgroup_size.to_le_bytes());
        info[24..24 + name.len()].copy_from_slice(name);
        // Shared blocks come out of the heap of the Shared memory type, and
        // leave the renderer room in it.
        let shared = device.memory_types().shared as usize;
        let heap = memory.memory_types[shared].heap_index as usize;
        let share_budget = memory.memory_heaps[heap].size / 8 * 5;
        let inplace = crate::inplace::Mode::from_marker();
        if inplace.is_some() {
            device.counters().set_ready_descriptor_diagnostics(true);
        }
        let bc = unsafe { api.get_physical_device_features(physical.raw()) }.texture_compression_bc
            == vk::TRUE;
        Ok(Self {
            session: None,
            maker: Arc::new(Maker::new(device, bc, output.mode() == 2, share_budget)),
            output,
            device: device.clone(),
            queue: device.new_command_queue(crate::timing::live_commands(MAX_LIVE_COMMANDS))?,
            buffers: HashMap::new(),
            textures: HashMap::new(),
            samplers: HashMap::new(),
            fences: HashMap::new(),
            compute: HashMap::new(),
            render: HashMap::new(),
            views: views::Views::default(),
            reply: [0; 40],
            placement: placement::Collector::from_marker(),
            surfaces: surfaces::Collector::from_marker(),
            capture: capture::Collector::from_marker(),
            inplace,
            frame_costs: FrameCosts::default(),
            transfer_clock: crate::transfer_clock::TransferClock::from_marker(),
            twins: crate::twin::Twins::new(crate::twin::allowed(
                std::env::var("READY_NATIVE_TWIN").ok().as_deref(),
                device.has_unified_memory(),
            )),
            early_counted: Default::default(),
            staging: None,
            upload_stage: None,
            pending_upload: None,
            submissions: VecDeque::with_capacity(MAX_COMMAND_FLIGHT),
            submission_error: None,
            readbacks: readback::Readbacks::default(),
            readback_traffic: readback::Traffic::default(),
            gpu_readbacks: gpu_readback::GpuReadbacks::default(),
            info,
            names: Vec::new(),
        })
    }

    /// Takes the object out of its table. Its charge, place and index end with it.
    fn release_leaf(&mut self, handle: u64) -> Result<()> {
        if let Some(texture) = self.textures.remove(&handle) {
            let index = texture.index;
            drop(texture);
            if let Some(index) = index {
                // A submission received before the release may still be running,
                // and the next owner of the index overwrites its descriptor.
                let at = self.outstanding();
                let mut slots = (self.maker.textures.lock()).unwrap_or_else(PoisonError::into_inner);
                slots.retire(at, index);
            }
        } else {
            if let Some((sampler, index)) = self.samplers.remove(&handle) {
                drop(sampler);
                self.maker.samplers.retire(self.outstanding(), index);
            }
            self.fences.remove(&handle);
            self.forget_refresh(handle)?;
            if let Some(mut buffer) = self.buffers.remove(&handle) {
                if let Some(twin) = buffer.twin.take() {
                    self.twins.free(twin);
                }
                self.readbacks.forget(handle);
                self.gpu_readbacks.forget(handle);
                let range = buffer.range.take();
                // The buffer goes before its bytes can be handed out again.
                drop(buffer);
                if let Some(range) = range {
                    let gone = self.maker.shares().free(range);
                    self.unshare(gone);
                }
            }
            if let Some(mode) = &mut self.inplace {
                mode.forget_pipeline(handle);
            }
            self.compute.remove(&handle);
            self.render.remove(&handle);
        }
        if let Some(heap) = self.maker.retire(handle)? {
            for block in heap.blocks() {
                let id = self.maker.shares().retire(block);
                if let (Some(id), Some(session)) = (id, &self.session) {
                    session.sink.unshared(id);
                }
            }
        }
        let stray = self.maker.shares().take_stray();
        self.unshare(stray);
        Ok(())
    }

    /// Tells the client before the blocks go.
    fn unshare(&self, gone: impl IntoIterator<Item = share::Gone>) {
        for block in gone {
            if let Some(session) = &self.session {
                session.sink.unshared(block.id);
            }
        }
    }

    /// The serial that has to complete before what a submission used is free.
    fn outstanding(&self) -> u64 {
        self.session.as_ref().map_or(0, |s| s.issued)
    }

    fn reclaim_slots(&mut self) {
        let done = self.maker.done.load(Ordering::Acquire);
        self.maker.samplers.reclaim(done);
        let mut slots = (self.maker.textures.lock()).unwrap_or_else(PoisonError::into_inner);
        slots.reclaim(done);
    }

    /// A creation in its turn, behind every earlier request.
    pub(crate) fn make_now(
        &mut self,
        op: u32,
        a: [u64; 8],
        payload: &[u8],
        prepared: Option<&PreparedHeapTexture>,
    ) -> Result<Answer> {
        let maker = self.maker.clone();
        let mut made = maker.make(op, a, payload, prepared, Turn::Own);
        if made.as_ref().is_err_and(|error| error.is::<NoIndex>()) {
            // Every index left is waiting for its submissions.
            self.wait_last();
            made = maker.make(op, a, payload, prepared, Turn::Own);
        }
        // Even after a refusal: a part of it may have been made.
        self.take_created();
        made
    }

    pub(crate) fn maker(&self) -> &Arc<Maker> {
        &self.maker
    }

    fn stage(&mut self, size: u64) -> Result<()> {
        if size == 0 || size > BULK as u64 {
            return Err("invalid transfer size".into());
        }
        if self.staging.as_ref().is_none_or(|b| b.raw.length() < size) {
            let len = size.next_multiple_of(65536);
            self.staging = Some(Buffer::new(&self.device, len, rt::MemoryClass::Shared)?);
        }
        Ok(())
    }

    pub fn buffer(&self, id: u64) -> Result<&rt::Buffer> {
        self.buffers
            .get(&id)
            .map(|b| &b.raw)
            .ok_or_else(|| "unknown buffer".into())
    }
    /// The buffer a texture's texels lie in, where it is a view of one.
    pub(crate) fn texture_buffer(&self, id: u64) -> Option<u64> {
        let root = self.views.root(id);
        (root != id && self.buffers.contains_key(&root)).then_some(root)
    }

    pub fn texture(&self, id: u64) -> Result<&rt::Texture> {
        self.textures
            .get(&id)
            .map(|t| &t.raw)
            .ok_or_else(|| "unknown texture".into())
    }

    fn upload_spans(&mut self, a: [u64; 8], bytes: &[u8]) -> Result<()> {
        let id = a[0];
        let target = self.buffers.get(&id).ok_or("unknown upload buffer")?;
        let spans = upload::parse(a, bytes, target.raw.length())?;
        self.upload_buffer(id, bytes, &spans)
    }

    pub(crate) fn drain_upload(&mut self) -> Result<()> {
        if let Some(pending) = &self.pending_upload {
            // Retain a failed upload so subsequent requests cannot consume
            // incomplete buffer contents or depend on an invalid mirror.
            let start = crate::profile::now();
            let was_complete = pending.commands.status() == rt::CommandBufferStatus::Completed;
            let result = wait_for_completion(&pending.commands, &self.device);
            crate::profile::record(
                35,
                start,
                crate::profile::now(),
                result.as_ref().copied().unwrap_or_default(),
                u64::from(result.is_err()),
                u64::from(was_complete),
                pending.stage.raw.length(),
            );
            result?;
            let completed = self.pending_upload.take().unwrap().stage;
            if self
                .upload_stage
                .as_ref()
                .is_none_or(|b| b.raw.length() < completed.raw.length())
            {
                self.upload_stage = Some(completed);
            }
        }
        Ok(())
    }

    pub(crate) fn drain_work(&mut self) -> Result<()> {
        let commands = self.drain_commands(0);
        let upload = self.drain_upload();
        commands.and(upload).and(self.wait_session(0))
    }

    fn drain_commands(&mut self, op: u32) -> Result<()> {
        if !self.submissions.is_empty() {
            let start = crate::profile::now();
            let mut pending = 0;
            for submission in &mut self.submissions {
                if matches!(submission, Submission::Pending(_)) {
                    pending += 1;
                    submission.settle(&self.device, op, true);
                    if let Some(error) = submission.error() {
                        self.submission_error
                            .get_or_insert_with(|| error.to_string());
                    }
                }
            }
            crate::profile::record(
                32,
                start,
                crate::profile::now(),
                u64::from(op),
                self.submissions.len() as u64,
                pending,
                u64::from(self.submission_error.is_some()),
            );
        }
        self.check_submission_error()
    }

    fn check_submission_error(&self) -> Result<()> {
        let failed = self.session.as_ref().and_then(|s| s.failure.get());
        match self.submission_error.as_ref().or(failed) {
            Some(error) => Err(error.clone().into()),
            None => Ok(()),
        }
    }

    fn receive_submission(&mut self, wait: bool) -> Result<u64> {
        let start = crate::profile::now();
        let depth = self.submissions.len() as u64;
        if !wait
            && self
                .submissions
                .front()
                .is_some_and(|submission| !submission.ready())
        {
            crate::profile::record(38, start, crate::profile::now(), depth, 0, 0, 0);
            return Ok(u64::MAX);
        }
        let mut submission = self
            .submissions
            .pop_front()
            .ok_or("no deferred Metal submission")?;
        submission.settle(&self.device, 58, wait);
        if let Some(error) = submission.error() {
            self.submission_error
                .get_or_insert_with(|| error.to_string());
        }
        let Submission::Complete(result) = submission else {
            unreachable!("settled submission has no completion");
        };
        crate::profile::record(
            33,
            start,
            crate::profile::now(),
            depth,
            result.as_ref().copied().unwrap_or_default(),
            u64::from(result.is_err()),
            u64::from(!wait),
        );
        result
    }

    fn submit(&mut self, work: Commands<'_>, deferred: bool) -> Result<u64> {
        self.check_submission_error()?;
        let depth = self.submissions.len();
        if deferred && depth == MAX_COMMAND_FLIGHT {
            return Err("too many deferred Metal submissions".into());
        }
        let commands =
            self.encode_profiled(work, u64::from(deferred), depth as u64, None, None)?;
        if !deferred {
            let result = finish(commands, &self.device);
            self.twins.settle(true);
            return result;
        }
        let start = crate::profile::now();
        let committed = commands.commit();
        self.twins.settle(committed.is_ok());
        committed?;
        // The runtime owns the Vulkan submission and its timeline
        // semaphore completion point. Keep the handle until it settles.
        self.queue.send_now(&commands);
        self.submissions.push_back(Submission::Pending(commands));
        crate::profile::record(
            31,
            start,
            crate::profile::now(),
            work.count(),
            work.size() as u64,
            (depth + 1) as u64,
            0,
        );
        Ok(0)
    }

    fn encode_profiled(
        &self,
        work: Commands<'_>,
        mode: u64,
        depth: u64,
        timed: Option<&mut crate::timing::Parts>,
        inplace: Option<&mut crate::inplace::Sample>,
    ) -> Result<rt::CommandBuffer> {
        let start = crate::profile::now();
        let commands = match (timed, inplace) {
            (Some(parts), _) => parts.encode(self, work),
            (None, Some(sample)) => self.encode_commands_inplace(work, sample),
            (None, None) => self.encode_commands(work),
        };
        let end = crate::profile::now();
        let (count, size) = (work.count(), work.size() as u64);
        crate::profile::record(30, start, end, count, size, mode, depth);
        if commands.is_err() {
            self.twins.encoded_nothing();
        }
        let commands = commands?;
        if let Some(placement) = &self.placement {
            placement.borrow_mut().submission(self, work.records);
        }
        if let Some(surfaces) = &self.surfaces {
            surfaces.borrow_mut().submission(self, work.records);
        }
        if let Some(capture) = &self.capture {
            capture.borrow_mut().submission(work, mode);
        }
        if start != 0 && end >= start {
            let (mut draws, mut dispatches, mut passes) = (0, 0, 0);
            for record in work.records {
                match crate::wire::u32le(record) {
                    10 | 11 | 39 | 40 => draws += 1,
                    9 | 38 => dispatches += 1,
                    2 | 31 => passes += 1,
                    _ => {}
                }
            }
            crate::profile::record(37, start, end, draws, dispatches, passes, count);
        }
        Ok(commands)
    }

    pub(crate) fn event_sink(&self) -> Option<&events::Sink> {
        self.session.as_ref().map(|session| &session.sink)
    }

    pub(crate) fn open_events(&mut self, out: &mut File) -> Result<()> {
        if self.session.is_some() {
            return Err("duplicate event setup".into());
        }
        match events::Events::open(out)? {
            Some(events) => self.start_session(events),
            None => Ok(()),
        }
    }

    pub(crate) fn start_session(&mut self, events: events::Events) -> Result<()> {
        let sink = events.sink();
        let presenter = if self.output.mode() == 2 {
            Some(present::Presenter::start(
                &self.device,
                &self.queue,
                self.output.callbacks(),
                sink.clone(),
            )?)
        } else {
            None
        };
        self.maker.start_session();
        self.session = Some(Session {
            creations: Default::default(),
            presenter,
            issued: 0,
            tickets: 0,
            done: self.maker.done.clone(),
            failure: Arc::default(),
            last: None,
            unflushed: false,
            staging: Staging::default(),
            sink,
            _events: events,
        });
        Ok(())
    }

    /// The game is in this process: events are calls, and its pointers into
    /// shared memory are the runtime's own.
    pub(crate) fn start_local(&mut self, events: events::LocalEvents) -> Result<()> {
        self.maker.shares().connect_here(move |id, address, length| {
            events.shared(id, address, length);
        });
        self.start_session(events::Events::local(events))
    }

    pub(crate) fn info(&self) -> &[u8] {
        &self.info
    }

    pub(crate) fn argument_limits(&self) -> u64 {
        argument_limits(self.device.argument_buffers_support())
    }

    /// Whether the client can still hold pointers into shared blocks.
    pub(crate) fn lends_memory(&mut self) -> bool {
        self.take_created();
        self.buffers.values().any(|buffer| buffer.shared) || self.views.lends_memory()
    }

    /// Tells the client about the blocks that are left, all without a buffer.
    pub(crate) fn withdraw_blocks(&self) {
        let left = self.maker.shares().published();
        for id in left {
            if let Some(session) = &self.session {
                session.sink.unshared(id);
            }
        }
    }

    pub(crate) fn unflushed(&self) -> bool {
        self.session.as_ref().is_some_and(|s| s.unflushed)
    }

    /// Send what the runtime still holds back of the committed work.
    pub(crate) fn flush(&mut self) {
        if let Some(session) = self.session.as_mut() {
            if let (true, Some(last)) = (session.unflushed, &session.last) {
                self.queue.send_now(last);
            }
            session.unflushed = false;
        }
    }

    /// The highest submission serial received, and the highest whose outcome is known.
    pub(crate) fn serials(&self) -> Option<(u64, u64)> {
        let session = self.session.as_ref()?;
        Some((session.issued, session.done.load(Ordering::Acquire)))
    }

    #[cfg(test)]
    pub(crate) fn test_last(&self) -> Option<rt::CommandBuffer> {
        self.session.as_ref().and_then(|s| s.last.clone())
    }

    // Completion is in queue order, handlers included: once the last command
    // buffer has completed, every outcome before it was reported.
    pub(crate) fn wait_last(&self) {
        if let Some(last) = self.session.as_ref().and_then(|s| s.last.as_ref()) {
            // It can refuse only on a runtime thread, and this is none.
            let _ = last.wait_until_completed();
        }
    }

    fn wait_session(&mut self, op: u32) -> Result<()> {
        let Some(session) = self.session.as_ref() else {
            return Ok(());
        };
        let pending = session.issued - session.done.load(Ordering::Acquire);
        let start = crate::profile::now();
        self.wait_last();
        let failed = self.check_submission_error();
        crate::profile::record(
            32,
            start,
            crate::profile::now(),
            u64::from(op),
            pending,
            pending,
            u64::from(failed.is_err()),
        );
        failed
    }

    fn drain_presenter(&mut self) {
        if let Some(presenter) = self.session.as_mut().and_then(|s| s.presenter.as_mut()) {
            presenter.drain();
        }
    }

    pub(crate) fn submit_async(&mut self, work: Commands<'_>, serial: u64) -> Result<()> {
        let count = work.count();
        let session = self
            .session
            .as_mut()
            .ok_or("no asynchronous Metal session")?;
        if serial <= session.issued {
            return Err("Metal submission serial out of order".into());
        }
        let depth = session.issued - session.done.load(Ordering::Acquire);
        session.issued = serial;
        self.maker.issued.store(serial, Ordering::Release);
        let receipt = events::Receipt::new(session.sink.clone(), serial, session.done.clone());
        if let Err(error) = self.check_submission_error() {
            let refreshed = self.refresh_now();
            self.fail_receipt(receipt, serial, error.to_string());
            return refreshed.and(Err(error));
        }
        // Preserve normal command buffers even on unsampled submissions in this mode.
        let (mut timed, mut inplace) = match &mut self.inplace {
            Some(mode) => (None, mode.sample(serial, work)),
            None => (crate::timing::Parts::wanted(serial), None),
        };
        if timed.is_some() {
            // Held back work must go, so that its command buffers come free.
            self.flush();
        }
        static SEND_LARGE_NOW: OnceLock<bool> = OnceLock::new();
        let send_large = timed.is_none()
            && count >= SEND_LARGE_RECORDS
            && depth == SEND_LARGE_DEPTH
            && *SEND_LARGE_NOW.get_or_init(|| crate::profile::marker(c"send-large-now"));
        match self.encode_profiled(work, 2, depth, timed.as_mut(), inplace.as_mut()) {
            Ok(commands) => {
                let start = crate::profile::now();
                let committed = self.commit_receipt(commands, receipt, serial, None, timed, inplace);
                self.twins.settle(committed.is_ok());
                committed?;
                if send_large {
                    self.flush();
                }
                crate::profile::record(
                    31,
                    start,
                    crate::profile::now(),
                    count,
                    work.size() as u64,
                    depth + 1,
                    u64::from(send_large),
                );
                Ok(())
            }
            Err(error) => {
                if let Some(sample) = inplace {
                    sample.encode_failed();
                }
                // Nothing of it ran. As in Metal, only this command buffer
                // fails; its event says so, and the session goes on. The
                // refresh records are still owed: once the event is out the
                // client may reuse the bytes they read.
                let refreshed = self.refresh_now();
                let reason = crate::diagnostic::describe(12, error.as_ref());
                // In its turn, also when that failed: dropped, the receipt would
                // report ahead of the submissions still running.
                self.fail_receipt(receipt, serial, reason);
                refreshed
            }
        }
    }

    // Outcomes are reported in serial order, so a refused submission takes its
    // place in the queue behind the ones still running.
    fn fail_receipt(&mut self, receipt: events::Receipt, serial: u64, reason: String) {
        match self.queue.command_buffer() {
            // A failed commit reports the receipt itself.
            Ok(commands) => {
                drop(self.commit_receipt(commands, receipt, serial, Some(reason), None, None));
            }
            Err(_) => {
                self.wait_last();
                receipt.finish(Err(reason));
            }
        }
    }

    // Commit without waiting. The completion handler reports the outcome, or
    // `refusal` for the empty command buffer of a submission never encoded.
    fn commit_receipt(
        &mut self,
        commands: rt::CommandBuffer,
        receipt: events::Receipt,
        serial: u64,
        refusal: Option<String>,
        mut timed: Option<crate::timing::Parts>,
        inplace: Option<crate::inplace::Sample>,
    ) -> Result<()> {
        let selection = inplace.as_ref().map(crate::inplace::Sample::selection);
        let failure = self
            .session
            .as_ref()
            .ok_or("no asynchronous Metal session")?
            .failure
            .clone();
        let device = self.device.clone();
        // Held here too: a commit that fails must still report in order.
        let receipt = Arc::new(Mutex::new(Some(receipt)));
        let handled = receipt.clone();
        let report = failure.clone();
        let ahead = match timed.as_mut() {
            Some(parts) => parts.commit(&device, &failure),
            None => Ok(()),
        };
        let counted = self.early_counted.clone();
        let start = crate::profile::now();
        static SUBMIT_CLOCK: OnceLock<bool> = OnceLock::new();
        let submitted_at = if start != 0
            && timed.is_none()
            && refusal.is_none()
            && *SUBMIT_CLOCK.get_or_init(|| crate::profile::marker(c"submit-clock"))
        {
            let at = Arc::new(AtomicU64::new(0));
            let on_submit = at.clone();
            // The submit thread runs this hook after the last segment passes vkQueueSubmit2.
            // Read the asynchronous profiler's cached clock; leave the row to completion.
            commands
                .add_submitted_handler(move |_| {
                    on_submit.store(crate::profile::now(), Ordering::Relaxed);
                })
                .ok()
                .map(|()| at)
        } else {
            None
        };
        let committed = ahead
            .and_then(|()| {
                commands.add_completed_handler(move |commands| {
                    let taken = handled
                        .lock()
                        .unwrap_or_else(PoisonError::into_inner)
                        .take();
                    let Some(receipt) = taken else { return };
                    let result = match refusal {
                        Some(reason) => Err(reason),
                        None => {
                            let result =
                                completion_result(commands, &device).map_err(|e| e.to_string());
                            if timed.is_none() {
                                crate::timing::gpu_row(&device, commands, serial, 0);
                            }
                            // The GPU lost work that later submissions may read.
                            if let Err(reason) = &result {
                                let _ = report.set(reason.clone());
                            }
                            match &timed {
                                Some(parts) => parts.finish(&device, commands, start, result),
                                None => result,
                            }
                        }
                    };
                    crate::profile::record(
                        36,
                        start,
                        crate::profile::now(),
                        result.as_ref().copied().unwrap_or_default(),
                        u64::from(result.is_err()),
                        serial,
                        submitted_at.as_ref().map_or(0, |at| at.load(Ordering::Relaxed)),
                    );
                    if let Some(sample) = inplace {
                        sample.completed(commands, result.is_ok(), crate::profile::now());
                    }
                    crate::twin::early_row(&device, &counted);
                    receipt.finish(result);
                })
            })
            .and_then(|()| commands.commit());
        if let Err(error) = committed {
            self.wait_last();
            let taken = receipt
                .lock()
                .unwrap_or_else(PoisonError::into_inner)
                .take();
            if let Some(receipt) = taken {
                if let Some(selection) = selection {
                    selection.failed();
                }
                let _ = failure.set(error.to_string());
                receipt.finish(Err(error.to_string()));
            }
            return Err(error.into());
        }
        self.committed(commands);
        Ok(())
    }

    // A refresh pass of its own. Nothing is waited for.
    pub(crate) fn commit_refresh(&mut self, commands: rt::CommandBuffer) -> Result<()> {
        let failure = self.session.as_ref().map(|s| s.failure.clone());
        let device = self.device.clone();
        let counted = self.early_counted.clone();
        commands.add_completed_handler(move |commands| {
            crate::twin::early_row(&device, &counted);
            if let (Err(error), Some(failure)) = (completion_result(commands, &device), &failure)
            {
                let _ = failure.set(error.to_string());
            }
        })?;
        commands.commit()?;
        self.committed(commands);
        Ok(())
    }

    fn committed(&mut self, commands: rt::CommandBuffer) {
        if let Some(session) = self.session.as_mut() {
            session.last = Some(commands);
            session.unflushed = true;
        }
    }

    fn present_async(&mut self, a: [u64; 8]) -> Result<()> {
        let [texture, width, height, ticket, ..] = a;
        let session = self
            .session
            .as_mut()
            .ok_or("no asynchronous Metal session")?;
        if ticket <= session.tickets {
            return Err("Metal presentation ticket out of order".into());
        }
        session.tickets = ticket;
        if let Err(error) = self.refresh_now() {
            // The ticket was accepted: it is still owed its event.
            self.fail_present(ticket, &error.to_string());
            return Err(error);
        }
        // The presenter may wait for a slot, and nothing is sent meanwhile.
        self.flush();
        let usable = self.check_submission_error().and_then(|()| {
            if self.output.mode() != 2 {
                return Err("output not available".into());
            }
            self.texture(texture).map(drop)
        });
        if let Err(error) = usable {
            self.fail_present(ticket, &error.to_string());
            return Err(error);
        }
        let session = self.session.as_mut().unwrap();
        session
            .presenter
            .as_mut()
            .ok_or("output not available")?
            .present(
                &self.textures[&texture].raw,
                width,
                height,
                ticket,
                session.last.clone(),
            );
        Ok(())
    }

    // Behind every ticket the presenter still has to answer.
    fn fail_present(&mut self, ticket: u64, reason: &str) {
        self.drain_presenter();
        if let Some(session) = &self.session {
            session.sink.present_failed(ticket, reason);
        }
    }

    /// A request the session no longer runs, after an earlier posted one
    /// failed. Submissions and presents are still owed their event.
    pub(crate) fn refuse(&mut self, req: &Request, reason: &str) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        match (req.op, req.args[1]) {
            (12, 2) if req.args[2] > session.issued => {
                let serial = req.args[2];
                session.issued = serial;
                let receipt =
                    events::Receipt::new(session.sink.clone(), serial, session.done.clone());
                self.fail_receipt(receipt, serial, reason.into());
            }
            (66, _) => session.creations.refuse(&session.sink, req.args[0], reason),
            (65, _) if req.args[3] > session.tickets => {
                session.tickets = req.args[3];
                self.fail_present(req.args[3], reason);
            }
            _ => {}
        }
    }

    // A copy from a pooled staging buffer, committed without a wait.
    fn commit_staged(&mut self, commands: rt::CommandBuffer, stage: Buffer) -> Result<()> {
        let session = self
            .session
            .as_mut()
            .ok_or("no asynchronous Metal session")?;
        let failure = session.failure.clone();
        let device = self.device.clone();
        let committed = commands
            .add_completed_handler(move |commands| {
                if let Err(error) = completion_result(commands, &device) {
                    let _ = failure.set(error.to_string());
                }
            })
            .and_then(|()| commands.commit());
        if let Err(error) = committed {
            session.staging.idle.push(stage);
            return Err(error.into());
        }
        session.staging.bytes += stage.raw.length();
        session.staging.copying.push_back((commands.clone(), stage));
        self.committed(commands);
        Ok(())
    }

    fn staged(&mut self, bytes: &[u8]) -> Result<Buffer> {
        let session = self
            .session
            .as_mut()
            .ok_or("no asynchronous Metal session")?;
        let mut stage = session.staging.take(&self.device, bytes.len() as u64)?;
        stage.write(0, bytes)?;
        Ok(stage)
    }

    // A lost upload leaves contents that later work would read.
    fn upload_failed(&mut self, error: &dyn std::error::Error) {
        if let Some(session) = &self.session {
            let _ = session.failure.set(error.to_string());
        }
    }

    fn upload_buffer(&mut self, id: u64, bytes: &[u8], spans: &[upload::Span]) -> Result<()> {
        self.check_submission_error()?;
        if self.buffers[&id].raw.contents().is_some() {
            // Gap bytes inside merged spans must not race with GPU writes.
            if !self.buffers[&id].shared {
                self.wait_session(4)?;
            }
            self.drain_commands(4)?;
            self.drain_upload()?;
            let buffer = self.buffers.get_mut(&id).unwrap();
            for s in spans {
                let input = &bytes[s.source.clone()];
                buffer.write(s.offset, input)?;
                self.readbacks.uploaded(id, s.offset, input);
            }
            // These bytes of a master changed as if the game had written them. Any
            // length, so not through op 68's checks.
            if buffer.twin.is_some() {
                self.twins
                    .pending
                    .extend(spans.iter().map(|s| crate::twin::Refresh {
                        source: id,
                        destination: id,
                        source_offset: s.offset,
                        destination_offset: s.offset,
                        length: s.source.len() as u64,
                    }));
            }
            return Ok(());
        }

        let len = bytes.len() as u64;
        if self.session.is_some() {
            let stage = self.staged(bytes)?;
            let commands = self.encode_upload(id, &stage, spans)?;
            return self.commit_staged(commands, stage);
        }
        if len <= MAX_ASYNC_UPLOAD {
            let mut stage = self.upload_stage.take();
            if stage.as_ref().is_none_or(|b| b.raw.length() < len) {
                drop(stage.take());
                stage = Buffer::new(
                    &self.device,
                    len.next_multiple_of(65536),
                    rt::MemoryClass::Shared,
                )
                .ok();
            }
            if let Some(mut stage) = stage {
                // Pack and encode using a different staging allocation while
                // the previous upload is still executing. Complete the old
                // upload before committing this one to the same queue.
                stage.write(0, bytes)?;
                let commands = self.encode_upload(id, &stage, spans)?;
                self.drain_upload()?;
                commands.commit()?;
                self.queue.send_now(&commands);
                self.pending_upload = Some(PendingUpload { commands, stage });
                return Ok(());
            }
        }

        self.drain_upload()?;
        self.stage(len)?;
        let stage = self.staging.as_mut().unwrap();
        stage.write(0, bytes)?;
        let commands = self.encode_upload(id, self.staging.as_ref().unwrap(), spans)?;
        finish(commands, &self.device)?;
        Ok(())
    }

    fn encode_upload(
        &self,
        id: u64,
        stage: &Buffer,
        spans: &[upload::Span],
    ) -> Result<rt::CommandBuffer> {
        let target = &self.buffers[&id].raw;
        let commands = self.queue.command_buffer()?;
        let mut copy = commands.blit_command_encoder()?;
        for s in spans {
            let from = s.source.start as u64;
            let len = s.source.len() as u64;
            copy.copy_from_buffer_to_buffer(&stage.raw, from, target, s.offset, len)?;
            // Keep the private mirror in sync with edits the caller already knows.
            // A GPU write reverting an edit must be visible in the next delta.
            self.gpu_readbacks
                .encode_upload(id, s.offset, len, &stage.raw, from, &mut copy)?;
        }
        copy.end_encoding();
        Ok(commands)
    }

    fn read_buffer(&mut self, id: u64, offset: u64, len: u64) -> Result<&[u8]> {
        self.check_buffer_transfer(id, offset, len)?;
        if self.buffers[&id].raw.contents().is_some() {
            self.wait_session(5)?;
            return self.buffers[&id].read(offset, len as usize);
        }
        self.stage(len)?;
        let target = &self.buffers[&id].raw;
        let stage = self.staging.as_ref().unwrap();
        let commands = self.queue.command_buffer()?;
        let mut copy = commands.blit_command_encoder()?;
        copy.copy_from_buffer_to_buffer(target, offset, &stage.raw, 0, len)?;
        copy.end_encoding();
        finish(commands, &self.device)?;
        // The copy completed after everything before it.
        self.check_submission_error()?;
        stage.read(0, len as usize)
    }

    fn check_buffer_transfer(&self, id: u64, offset: u64, len: u64) -> Result<()> {
        if len == 0 || len > BULK as u64 {
            return Err("invalid buffer transfer".into());
        }
        self.buffers
            .get(&id)
            .ok_or("unknown buffer")?
            .check(offset, len)
    }

    fn transfer_texture(&mut self, a: [u64; 8], input: Option<&[u8]>) -> Result<&[u8]> {
        let (x, y, w, h) = (
            checked32(a[1])?,
            checked32(a[2])?,
            checked32(a[3])?,
            checked32(a[4])?,
        );
        let t = self.textures.get(&a[0]).ok_or("unknown texture")?;
        if a[5] != 0 && a[5] != u64::from(t.shape.format) {
            return Err("unexpected pixel format".into());
        }
        let at = t.shape.place(checked32(a[6])?, checked32(a[7])?, x, y);
        let [pitch, rows] = t.shape.region(at, [w, h, 1])?;
        let len = pitch * rows;
        if input.is_some_and(|b| b.len() != len as usize) {
            return Err("invalid transfer size".into());
        }
        let layout = rt::BufferLayout {
            offset: 0,
            bytes_per_row: pitch,
            bytes_per_image: len,
        };
        if let (Some(bytes), true) = (input, self.session.is_some()) {
            self.check_submission_error()?;
            let stage = self.staged(bytes)?;
            let commands = self.queue.command_buffer()?;
            let mut copy = commands.blit_command_encoder()?;
            let target = &self.textures[&a[0]].raw;
            copy.copy_from_buffer(&stage.raw, layout, [w, h, 1], target, at)?;
            copy.end_encoding();
            self.commit_staged(commands, stage)?;
            return Ok(&[]);
        }
        self.stage(len)?;
        let target = &self.textures[&a[0]].raw;
        let stage = self.staging.as_mut().unwrap();
        let commands = self.queue.command_buffer()?;
        let mut copy = commands.blit_command_encoder()?;
        if let Some(bytes) = input {
            stage.write(0, bytes)?;
            copy.copy_from_buffer(&stage.raw, layout, [w, h, 1], target, at)?;
        } else {
            copy.copy_from_texture_to_buffer(target, at, [w, h, 1], &stage.raw, layout)?;
        }
        copy.end_encoding();
        finish(commands, &self.device)?;
        // As above. The staging borrow excludes check_submission_error.
        if let Some(error) = self.session.as_ref().and_then(|s| s.failure.get()) {
            return Err(error.clone().into());
        }
        if input.is_some() {
            Ok(&[])
        } else {
            stage.read(0, len as usize)
        }
    }

    /// A reply with little-endian words as its payload.
    fn respond(&mut self, value: u64, words: &[u64]) -> (u64, &[u8]) {
        for (bytes, word) in self.reply.chunks_exact_mut(8).zip(words) {
            bytes.copy_from_slice(&word.to_le_bytes());
        }
        (value, &self.reply[..8 * words.len()])
    }

    pub(crate) fn heap_texture_preflight(&self) -> HeapTexturePreflight {
        HeapTexturePreflight {
            device: self.device.clone(),
            bc: self.maker.supports_bc(),
            pyrowave: self.output.mode() == 2,
        }
    }

    pub fn process(&mut self, req: Request, payload: &[u8]) -> Result<(u64, &[u8])> {
        self.process_preflight(req, payload, None)
    }

    pub(crate) fn process_preflight(
        &mut self,
        req: Request,
        payload: &[u8],
        prepared: Option<&PreparedHeapTexture>,
    ) -> Result<(u64, &[u8])> {
        let a = req.args;
        // A client uses a handle only after it learned it, which follows the
        // object into that list.
        self.take_created();
        if matches!(req.op, 17 | 18 | 65) {
            if let Some(placement) = &self.placement {
                placement.borrow_mut().frame(self);
            }
            if let Some(surfaces) = &self.surfaces {
                surfaces.borrow_mut().frame(self);
            }
            if let Some(capture) = &self.capture {
                capture.borrow_mut().frame();
            }
        }
        // Asynchronous work (modes 2 and 65) is ordered by the runtime queue
        // and waits for nothing. In an asynchronous session the renderer waits
        // for all earlier work only here, before synchronous submissions,
        // receipts and presents, and where the host touches a mapped buffer
        // that the client does not order itself (upload_buffer, read_buffer
        // and op 55). Creation, release, heap operations and staged copies do
        // not wait.
        match (req.op, a[1]) {
            (12, 2) => {
                match Commands::split(a[0], payload) {
                    Ok(work) => self.submit_async(work, a[2])?,
                    // As a submission that fails to encode: it alone fails.
                    Err(error) => {
                        let refreshed = self.refresh_now();
                        self.refuse(&req, &crate::diagnostic::describe(12, error.as_ref()));
                        refreshed?;
                    }
                }
                return Ok((0, &[]));
            }
            (65, _) => {
                self.present_async(a)?;
                if let Some(clock) = self.transfer_clock.as_mut() {
                    clock.poll(&self.device, false);
                }
                if self.inplace.is_some() {
                    let now = crate::profile::now();
                    let device = &self.device;
                    if let Some((then, costs)) = self.frame_costs.sample(now, || {
                        let counters = device.counters();
                        let [folded, previous, written, bound, slots, skipped] = counters.ready_frame_costs();
                        let [cold, uniform, inline, other, older, address] = counters.ready_descriptor_costs();
                        let [rebases, clears, home, joined] = counters.ready_render_optimization_hits();
                        [folded, previous, written, bound, slots, skipped, cold, uniform, inline,
                         other, older, address, rebases, clears, home, joined]
                    }) {
                        let [folded, previous, written, bound, slots, skipped, cold, uniform,
                             inline, other, older, address, rebases, clears, home, joined] = costs;
                        crate::profile::record(78, then, now, folded, previous, written, bound);
                        if skipped <= slots {
                            crate::profile::record(79, then, now, slots, skipped, 0, 0);
                        }
                        // Independently loaded atomics can straddle publication. Consumers
                        // should treat these as advisory counts, and check the same interval.
                        crate::profile::record(86, then, now, cold, uniform, inline, other);
                        crate::profile::record(87, then, now, older, address, 0, 0);
                        crate::profile::record(91, then, now, rebases, clears, home, joined);
                    }
                }
                return Ok((0, &[]));
            }
            // Waits for nothing, and nothing waits for its compile.
            (66, _) => {
                self.create_async(a, payload)?;
                return Ok((0, &[]));
            }
            (12, 0 | 1) | (17 | 18 | 58, _) => {
                self.wait_session(req.op)?;
                self.drain_presenter();
            }
            _ => {}
        }
        if req.op == 58 && a[0] <= 1 && a[1..] == [0; 7] && payload.is_empty() {
            return Ok((self.receive_submission(a[0] == 0)?, &[]));
        }
        // Deferred submissions (mode 1) keep their own rules. A private upload
        // is ordered by the runtime queue. A mapped upload drains in
        // upload_buffer, before touching the host mapping. Resource changes,
        // readbacks and presents settle all earlier GPU work first.
        if !(matches!(req.op, 1 | 4 | 13..=16 | 22 | 24 | 26 | 47 | 54 | 56)
            || (req.op == 12 && a[1] == 1))
        {
            self.drain_commands(req.op)?;
        }
        if !matches!(req.op, 4 | 56) {
            self.drain_upload()?;
        }
        // Refresh records go ahead of whatever is submitted next. A submission
        // (op 12) and a present take them with them.
        if matches!(req.op, 4 | 7 | 56) {
            self.refresh_now()?;
        }
        let result = match req.op {
            1 => return Ok((0, &self.info)),
            op if Maker::compiles(op) => self.create_now(op, a, payload)?.value,
            op if Maker::makes(op) => {
                let answer = self.make_now(op, a, payload, prepared)?;
                return Ok(self.respond(answer.value, answer.words()));
            }
            4 | 56 => {
                let upload = if req.op == 56 {
                    self.upload_spans(a, payload)
                } else {
                    if a[2] != payload.len() as u64 {
                        return Err("invalid buffer transfer".into());
                    }
                    self.check_buffer_transfer(a[0], a[1], a[2])?;
                    let span = upload::Span {
                        offset: a[1],
                        source: 0..payload.len(),
                    };
                    self.upload_buffer(a[0], payload, &[span])
                };
                if let Err(error) = upload {
                    self.upload_failed(error.as_ref());
                    self.drain_upload()?;
                    self.readbacks.forget(a[0]);
                    self.gpu_readbacks.forget(a[0]);
                    return Err(error);
                }
                0
            }
            55 if payload.is_empty() => {
                readback::validate(a)?;
                let buffer = self.buffers.get(&a[0]).ok_or("unknown readback buffer")?;
                buffer.check(a[1], a[2])?;
                if a[2] != (buffer.raw.length() - a[1]).min(readback::WINDOW as u64) {
                    return Err("truncated readback window".into());
                }
                if buffer.raw.contents().is_none() {
                    self.stage(a[2])?;
                    let reply = self.gpu_readbacks.read(
                        &self.device,
                        &self.queue,
                        a[0],
                        &self.buffers[&a[0]].raw,
                        a[1],
                        a[2],
                        &self.staging.as_ref().unwrap().raw,
                    )?;
                    self.readback_traffic.record(true, a[2], reply);
                    // The copy completed after everything before it.
                    if let Some(error) = self.session.as_ref().and_then(|s| s.failure.get()) {
                        return Err(error.clone().into());
                    }
                    return Ok(reply);
                }
                self.wait_session(55)?;
                let bytes = self.buffers[&a[0]].read(a[1], a[2] as usize)?;
                let reply = self.readbacks.read(a[0], a[1], bytes);
                self.readback_traffic.record(false, a[2], reply);
                return Ok(reply);
            }
            5 => {
                self.readbacks.forget(a[0]);
                self.gpu_readbacks.forget(a[0]);
                return Ok((0, self.read_buffer(a[0], a[1], a[2])?));
            }
            53 => {
                // A standalone Stencil8 image has separate storage in the
                // runtime. Do not retain it outside the normal heap budget.
                let separate = match self.textures.get(&a[1]) {
                    Some(image) => {
                        image.shape.format == 253
                            || image.raw.descriptor().texture_type == rt::TextureType::TextureBuffer
                    }
                    None if self.buffers.contains_key(&a[1]) => false,
                    None => return Err("unknown heap resource".into()),
                };
                if separate || a[2..] != [0; 6] || !payload.is_empty() {
                    return Err("unsupported Metal heap alias".into());
                }
                self.maker.heaps().alias(a[0], a[1])?;
                1
            }
            7 | 8 => {
                if self.maker.heaps().cpu_blocked(self.views.root(a[0])) {
                    return Err("CPU access to aliased texture storage".into());
                }
                let input = (req.op == 7).then_some(payload);
                if let (Some(_), true) = (input, self.session.is_some()) {
                    if let Err(error) = self.transfer_texture(a, input).map(drop) {
                        self.upload_failed(error.as_ref());
                        return Err(error);
                    }
                    return Ok((0, &[]));
                }
                return Ok((0, self.transfer_texture(a, input)?));
            }
            11 => {
                self.release(a[0])?;
                0
            }
            12 if a[1] <= 1 && a[2..] == [0; 6] => {
                self.submit(Commands::split(a[0], payload)?, a[1] == 1)?
            }
            13 => {
                self.names = self.maker.functions(a[0])?;
                return Ok((0, &self.names));
            }
            14 => {
                creation::compute_limits(self.compute.get(&a[0]).ok_or("unknown compute pipeline")?)
            }
            15 => {
                creation::compute_writes(self.compute.get(&a[0]).ok_or("unknown compute pipeline")?)
            }
            54 => creation::render_writes(self.render.get(&a[0]).ok_or("unknown render pipeline")?),
            16 => u64::from(self.output.mode()),
            47 if a[1..] == [0; 7] && payload.is_empty() => u64::from(if a[0] == 0 {
                self.device.max_threadgroup_memory_length()
            } else {
                self.compute
                    .get(&a[0])
                    .ok_or("unknown compute pipeline")?
                    .static_threadgroup_memory_length()
            }),
            // Resource IDs are the translator's two packed words, never the
            // session handle. Buffer addresses are GPU addresses of live
            // session buffers, not addresses of their host-visible mappings.
            24 => match ArgumentQuery::parse(a, req.size.max(payload.len()))? {
                ArgumentQuery::Resource(id) => {
                    let resource = if let Some((sampler, _)) = self.samplers.get(&id) {
                        sampler.gpu_resource_id()
                    } else {
                        self.texture(id)?.gpu_resource_id()
                    };
                    resource.to_bits()
                }
                // What gpuAddress names: the twin, where there is one.
                ArgumentQuery::BufferAddress(id) => {
                    let master = self.buffer(id)?.gpu_address();
                    let twin = self.buffers[&id].twin.as_ref();
                    twin.map_or(master, |t| t.raw.gpu_address())
                }
                ArgumentQuery::Limits => argument_limits(self.device.argument_buffers_support()),
            },
            17 | 18 => {
                let target = self.textures.get(&a[0]).ok_or("unknown drawable")?;
                return Ok((
                    0,
                    self.output.present(&target.raw, a[1], a[2], req.op - 16)?,
                ));
            }
            67 if a[1..] == [0; 7] && payload.is_empty() => {
                if self.session.is_none() {
                    return Err("no asynchronous Metal session".into());
                }
                self.make_twin(a[0])?
            }
            68 if a[1..] == [0; 7] => {
                if self.session.is_none() {
                    return Err("no asynchronous Metal session".into());
                }
                self.queue_refresh(crate::twin::parse(a[0], payload)?)?;
                0
            }
            // The reply is a share's connection state, not an error.
            60 => {
                if self.session.is_none() {
                    return Err("no asynchronous Metal session".into());
                }
                u64::from(self.maker.shares().connect(payload, a[0]))
            }
            _ => return Err("unknown request".into()),
        };
        Ok((result, &[]))
    }
}

// A renderer that ends reports every outcome and closes the event stream
// while the device and the output are still alive.
impl Drop for Renderer {
    fn drop(&mut self) {
        self.wait_last();
        self.drain_presenter();
        if let Some(clock) = self.transfer_clock.as_mut() {
            clock.poll(&self.device, true);
        }
        crate::twin::early_row(&self.device, &self.early_counted);
        if let Some(placement) = &self.placement {
            placement.borrow_mut().report(self, true);
        }
        if let Some(surfaces) = &self.surfaces {
            surfaces.borrow_mut().report(self);
        }
        // Compiling threads write to the event stream too.
        self.maker.close();
        self.session = None;
    }
}

#[cfg(all(test, target_os = "macos"))]
impl Renderer {
    pub(crate) fn exercise_async_uploads(&mut self) -> Result<()> {
        let request = |op, args, size| Request { op, args, size };
        let mut args = [0; 8];
        args[..2].copy_from_slice(&[65536, 2]);
        let id = self.process(request(3, args, 0), &[])?.0;

        args[..3].copy_from_slice(&[id, 0, 256]);
        self.process(request(4, args, 256), &[1; 256])?;
        assert!(self.pending_upload.is_some());

        let mut expected = [1; 256];
        let mut packet = Vec::new();
        for word in [32u64, 32, 96, 16] {
            packet.extend(word.to_le_bytes());
        }
        packet.extend([2; 32]);
        packet.extend([3; 16]);
        expected[32..64].fill(2);
        expected[96..112].fill(3);
        args[..3].copy_from_slice(&[id, 2, 0]);
        self.process(request(56, args, packet.len()), &packet)?;
        assert!(self.pending_upload.is_some());
        assert!(self.upload_stage.is_some());

        args[..3].copy_from_slice(&[id, 0, 256]);
        let (_, actual) = self.process(request(5, args, 0), &[])?;
        assert_eq!(actual, expected);
        assert!(self.pending_upload.is_none());

        // Release drains an in-flight upload before freeing the target.
        self.process(request(4, args, 256), &[4; 256])?;
        self.process(request(11, [id, 0, 0, 0, 0, 0, 0, 0], 0), &[])?;
        assert!(self.pending_upload.is_none());
        assert!(!self.buffers.contains_key(&id));
        self.exercise_heap_charge()?;
        self.exercise_command_flight()
    }

    // A further block is charged when it is taken and ends with the heap.
    fn exercise_heap_charge(&mut self) -> Result<()> {
        let request = |op, args| Request { op, args, size: 0 };
        let before = self.maker.live();
        let heap = self
            .process(request(25, [1 << 20, 2, 0, 0, 0, 0, 0, 0]), &[])?
            .0;
        let created = self.maker.live();
        let args = [heap, u64::MAX, 512 << 10, 2 << 4, 0, 0, 0, 0];
        let mut buffers = Vec::new();
        for _ in 0..3 {
            buffers.push(self.process(request(27, args), &[])?.0);
        }
        assert_eq!(self.maker.live(), created + (512 << 10));
        assert!(self.process(request(27, args), &[]).is_err());
        for handle in [heap].into_iter().chain(buffers) {
            self.process(request(11, [handle, 0, 0, 0, 0, 0, 0, 0]), &[])?;
        }
        assert_eq!(self.maker.live(), before);
        Ok(())
    }

    fn exercise_command_flight(&mut self) -> Result<()> {
        let id = self
            .process(
                Request {
                    op: 3,
                    args: [4096, 2, 0, 0, 0, 0, 0, 0],
                    size: 0,
                },
                &[],
            )?
            .0;
        let make_fill = |value| {
            let mut records = [0; 3 * crate::wire::COMMAND];
            for (record, op) in records
                .chunks_exact_mut(crate::wire::COMMAND)
                .zip([3u32, 13, 4])
            {
                record[..4].copy_from_slice(&op.to_le_bytes());
                if op == 13 {
                    for (word, arg) in record[8..].chunks_exact_mut(8).zip([id, 0, 256, value]) {
                        word.copy_from_slice(&arg.to_le_bytes());
                    }
                }
            }
            records
        };
        let submit = |size| Request {
            op: 12,
            args: [3, 1, 0, 0, 0, 0, 0, 0],
            size,
        };
        let receive = |poll| Request {
            op: 58,
            args: [u64::from(poll), 0, 0, 0, 0, 0, 0, 0],
            size: 0,
        };
        for value in 1..=MAX_COMMAND_FLIGHT as u64 {
            let records = make_fill(value);
            assert_eq!(self.process(submit(records.len()), &records)?.0, 0);
        }
        assert_eq!(self.submissions.len(), MAX_COMMAND_FLIGHT);
        let records = make_fill(99);
        assert!(self.process(submit(records.len()), &records).is_err());
        if self.process(receive(true), &[])?.0 == u64::MAX {
            assert_eq!(self.submissions.len(), MAX_COMMAND_FLIGHT);
            self.process(receive(false), &[])?;
        }
        assert_eq!(self.submissions.len(), MAX_COMMAND_FLIGHT - 1);
        let (_, actual) = self.process(
            Request {
                op: 5,
                args: [id, 0, 256, 0, 0, 0, 0, 0],
                size: 0,
            },
            &[],
        )?;
        assert_eq!(actual, [MAX_COMMAND_FLIGHT as u8; 256]);
        assert!(self
            .submissions
            .iter()
            .all(|item| matches!(item, Submission::Complete(Ok(_)))));
        for _ in 1..MAX_COMMAND_FLIGHT {
            assert_ne!(self.process(receive(true), &[])?.0, u64::MAX);
        }
        assert!(self.process(receive(false), &[]).is_err());

        self.process(submit(records.len()), &records)?;
        self.process(
            Request {
                op: 11,
                args: [id, 0, 0, 0, 0, 0, 0, 0],
                size: 0,
            },
            &[],
        )?;
        assert!(!self.buffers.contains_key(&id));
        self.process(receive(false), &[])?;
        Ok(())
    }
}

// The asynchronous path without the wire, events read from their socket.
#[cfg(all(test, target_os = "macos"))]
impl Renderer {
    pub(crate) fn open_test_session(&mut self) -> Result<std::os::unix::net::UnixStream> {
        let (ours, game) = std::os::unix::net::UnixStream::pair()?;
        game.set_read_timeout(Some(Duration::from_secs(20)))?;
        self.start_session(events::Events::over(ours))?;
        Ok(game)
    }

    pub(crate) fn call(&mut self, op: u32, head: &[u64], payload: &[u8]) -> Result<(u64, Vec<u8>)> {
        let mut args = [0; 8];
        args[..head.len()].copy_from_slice(head);
        let request = Request {
            op,
            args,
            size: payload.len(),
        };
        let (value, reply) = self.process(request, payload)?;
        Ok((value, reply.to_vec()))
    }

    // One blit pass: (op, arguments).
    fn submit_blit(&mut self, serial: u64, op: u32, args: &[u64]) -> Result<()> {
        let mut records = [0; 3 * crate::wire::COMMAND];
        for (record, op) in records
            .chunks_exact_mut(crate::wire::COMMAND)
            .zip([3, op, 4])
        {
            record[..4].copy_from_slice(&op.to_le_bytes());
        }
        let body = &mut records[crate::wire::COMMAND + 8..];
        for (word, arg) in body.chunks_exact_mut(8).zip(args) {
            word.copy_from_slice(&arg.to_le_bytes());
        }
        self.call(12, &[3, 2, serial], &records).map(drop)
    }

    pub(crate) fn exercise_session(mut self) -> Result<()> {
        use crate::events::tests::read_record;
        const COMPLETED: u32 = 1;
        const FAILED: u32 = 2;
        const PRESENT_FAILED: u32 = 4;
        const FILL: u32 = 13;
        const COPY: u32 = 12;
        extern "C" {
            static bootstrap_port: u32;
            fn bootstrap_check_in(bootstrap: u32, name: *const u8, port: *mut u32) -> i32;
        }

        let mut game = self.open_test_session()?;
        // A receive right of our own: the few block messages just queue.
        let name = format!("app.ready.test.core.{}\0", std::process::id());
        let mut port = 0;
        // SAFETY: a NUL-terminated name and a writable port.
        let registered = unsafe { bootstrap_check_in(bootstrap_port, name.as_ptr(), &mut port) };
        assert_eq!(registered, 0);
        assert_eq!(
            self.call(60, &[77], &name.as_bytes()[..name.len() - 1])?.0,
            1
        );

        let words = |reply: &[u8]| -> Vec<u64> {
            reply
                .chunks_exact(8)
                .map(|w| u64::from_le_bytes(w.try_into().unwrap()))
                .collect()
        };
        let (private, reply) = self.call(3, &[4096, 2], &[])?;
        assert_eq!(words(&reply)[..2], [0, 0]);
        let (shared, reply) = self.call(3, &[4096, 0], &[])?;
        let answer = words(&reply);
        assert!(answer[0] != 0 && answer[2] == self.buffer(shared)?.gpu_address());
        let host = self
            .buffer(shared)?
            .contents()
            .ok_or("unmapped shared buffer")?
            .as_ptr();
        // SAFETY: 4096 mapped bytes, no GPU work has named them yet.
        assert!(unsafe { std::slice::from_raw_parts(host, 4096) }
            .iter()
            .all(|&b| b == 0));

        // A burst with an upload in the middle: completions in serial order.
        for serial in 1..=100 {
            if serial == 51 {
                self.call(4, &[private, 256, 256], &[7; 256])?;
            }
            self.submit_blit(serial, FILL, &[private, 0, 256, serial])?;
        }
        self.flush();
        for serial in 1..=100 {
            let record = read_record(&mut game).ok_or("lost completion")?;
            assert_eq!((record.0, record.1), (COMPLETED, serial));
        }
        let (_, bytes) = self.call(5, &[private, 0, 512], &[])?;
        assert_eq!(bytes[..256], [100; 256]);
        assert_eq!(bytes[256..], [7; 256]);

        // The CPU writes one range of a shared buffer while the GPU writes another.
        self.submit_blit(101, FILL, &[shared, 0, 256, 9])?;
        // SAFETY: a range that no submitted command names.
        unsafe { host.add(256).write_bytes(5, 256) };
        self.submit_blit(102, COPY, &[shared, 256, private, 512, 256])?;
        let (_, bytes) = self.call(5, &[private, 512, 256], &[])?;
        assert_eq!(bytes, [5; 256]);
        // SAFETY: the read above completed after both submissions.
        assert_eq!(unsafe { std::slice::from_raw_parts(host, 256) }, [9; 256]);
        for serial in 101..=102 {
            let record = read_record(&mut game).ok_or("lost completion")?;
            assert_eq!((record.0, record.1), (COMPLETED, serial));
        }

        // A staged texture upload is ordered and read back.
        let (image, reply) = self.call(6, &[16, 16, 70, 1, 2], &[])?;
        assert_eq!(words(&reply).len(), 1);
        let pixels: Vec<u8> = (0..16 * 16 * 4).map(|i| i as u8).collect();
        self.call(7, &[image, 0, 0, 16, 16], &pixels)?;
        assert_eq!(self.call(8, &[image, 0, 0, 16, 16], &[])?.1, pixels);

        // The only index slot is released while a submission is still running:
        // the next texture waits for it. A handler that stays holds the
        // queue's later completions.
        self.call(11, &[image], &[])?;
        self.reclaim_slots();
        {
            let mut slots = self.maker.textures.lock().unwrap();
            slots.free.truncate(1);
            slots.fresh = 0..0;
        }
        let (first, _) = self.call(6, &[16, 16, 70, 1, 2], &[])?;
        let slot = self.textures[&first].index;
        let (open, held) = std::sync::mpsc::channel::<()>();
        let gate = self.queue.command_buffer()?;
        gate.add_completed_handler(move |_| {
            let _ = held.recv_timeout(Duration::from_secs(20));
        })?;
        gate.commit()?;
        self.submit_blit(103, FILL, &[private, 0, 256, 1])?;
        self.call(11, &[first], &[])?;
        assert!(self.maker.textures.lock().unwrap().free.is_empty());
        let opener = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(50));
            let _ = open.send(());
        });
        let (second, _) = self.call(6, &[16, 16, 70, 1, 2], &[])?;
        assert_eq!(self.textures[&second].index, slot);
        let session = self.session.as_ref().unwrap();
        assert_eq!(session.done.load(Ordering::Acquire), 103);
        opener.join().map_err(|_| "gate thread")?;
        assert_eq!(read_record(&mut game).ok_or("lost completion")?.1, 103);

        // No PyroWave route here: the ticket is still answered.
        assert!(self.call(65, &[second, 16, 16, 1], &[]).is_err());
        let record = read_record(&mut game).ok_or("lost present outcome")?;
        assert_eq!((record.0, record.1), (PRESENT_FAILED, 1));

        // An encoding error yields one FAILED, behind the work before it, and
        // fails nothing else. A submission refused by the wire yields one too.
        self.submit_blit(104, FILL, &[private, 0, 256, 2])?;
        self.submit_blit(105, 99, &[])?;
        self.submit_blit(106, FILL, &[private, 0, 256, 3])?;
        let refused = Request {
            op: 12,
            args: [0, 2, 107, 0, 0, 0, 0, 0],
            size: 0,
        };
        self.refuse(&refused, "refused after a posted failure");
        // Nor does the refresh it leaves owed change its turn, when that fails too.
        let (open, held) = std::sync::mpsc::channel::<()>();
        let gate = self.queue.command_buffer()?;
        gate.add_completed_handler(move |_| {
            let _ = held.recv_timeout(Duration::from_secs(20));
        })?;
        gate.commit()?;
        self.submit_blit(108, FILL, &[private, 0, 256, 4])?;
        self.twins.refuse_refresh = true;
        assert!(self.submit_blit(109, 99, &[]).is_err());
        open.send(())?;
        drop(self);
        let outcomes: Vec<_> = std::iter::from_fn(|| read_record(&mut game))
            .map(|r| (r.0, r.1))
            .collect();
        assert_eq!(
            outcomes,
            [
                (COMPLETED, 104),
                (FAILED, 105),
                (COMPLETED, 106),
                (FAILED, 107),
                (COMPLETED, 108),
                (FAILED, 109)
            ]
        );
        Ok(())
    }

    /// A renderer that goes with work in flight still reports all of it.
    pub(crate) fn exercise_drop_in_flight(mut self) -> Result<()> {
        use crate::events::tests::read_record;
        let mut game = self.open_test_session()?;
        let (buffer, _) = self.call(3, &[64 << 20, 2], &[])?;
        for serial in 1..=20 {
            self.submit_blit(serial, 13, &[buffer, 0, 64 << 20, serial])?;
        }
        drop(self);
        for serial in 1..=20 {
            let record = read_record(&mut game).ok_or("lost completion")?;
            assert_eq!((record.0, record.1), (1, serial));
        }
        assert!(read_record(&mut game).is_none());
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn frame_costs_do_not_read_early_or_span_a_reset_or_pause() {
        let mut sample = FrameCosts::default();
        let interval = FRAME_COST_INTERVAL_NS;
        assert_eq!(sample.sample(1, || [3, 5, 7, 9, 10, 4, 10, 10, 10, 10, 10, 10, 0, 0, 0, 0]), None);
        assert_eq!(sample.sample(interval, || panic!("sample before cadence")), None);
        assert_eq!(sample.sample(interval + 1, || [4, 7, 10, 13, 30, 14, 10, 10, 10, 10, 10, 10, 0, 0, 0, 0]), Some((1, [1, 2, 3, 4, 20, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0])));
        assert_eq!(sample.sample(2 * interval + 1, || [5, 0, 12, 14, 31, 15, 10, 10, 10, 10, 10, 10, 0, 0, 0, 0]), None);
        assert_eq!(sample.sample(3 * interval + 1, || [6, 1, 13, 15, 32, 16, 10, 10, 10, 10, 10, 10, 0, 0, 0, 0]), Some((2 * interval + 1, [1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0])));
        assert_eq!(sample.sample(0, || panic!("sample while paused")), None);
        assert_eq!(sample.sample(4 * interval + 1, || [7, 2, 14, 16, 33, 17, 10, 10, 10, 10, 10, 10, 0, 0, 0, 0]), None);
        assert_eq!(sample.sample(1, || [8, 3, 15, 17, 34, 18, 10, 10, 10, 10, 10, 10, 0, 0, 0, 0]), None);
        assert_eq!(sample.sample(interval + 1, || [9, 4, 16, 18, 35, 19, 10, 10, 10, 10, 10, 10, 0, 0, 0, 0]), Some((1, [1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0])));
    }

    #[test]
    fn heap_texture_preflight_accepts_only_the_exact_allocation_descriptor() {
        let mut req = Request {
            op: 28,
            args: [0; 8],
            size: 64,
        };
        req.args[..2].copy_from_slice(&[7, u64::MAX]);
        let mut bytes = [0; 64];
        bytes[..8].copy_from_slice(&123u64.to_le_bytes());
        let descriptor = HeapTexturePreflight::descriptor(&req, &bytes).unwrap();
        assert_eq!(descriptor[0], 123);
        assert!(HeapTexturePreflight::descriptor(&req, &bytes[..63]).is_none());
        req.args[2] = 1;
        assert!(HeapTexturePreflight::descriptor(&req, &bytes).is_none());
        req.args[2] = 0;
        req.args[0] = 0;
        assert!(HeapTexturePreflight::descriptor(&req, &bytes).is_none());
        req.args[0] = 7;
        req.op = 27;
        assert!(HeapTexturePreflight::descriptor(&req, &bytes).is_none());
    }

    #[test]
    fn preflight_fit_is_never_used_for_a_different_descriptor() {
        let mut descriptor = [0; 8];
        descriptor[..2].copy_from_slice(&[123, 456]);
        let make = || PreparedHeapTexture {
            descriptor,
            fit: rt::SizeAndAlign {
                size: 65_536,
                align: 4096,
            },
        };
        assert_eq!(make().fit_for(descriptor).unwrap().size, 65_536);
        let mut changed = descriptor;
        changed[2] = 80;
        assert!(make().fit_for(changed).is_none());
    }

    #[test]
    fn separates_direct_and_indirect_writes() {
        use rt::BindingAccess::{ReadOnly, ReadWrite, WriteOnly};
        let slots = vec![(0, ReadOnly), (2, WriteOnly), (30, ReadWrite)];
        assert_eq!(write_slots(slots.clone(), false), 0x4000_0004);
        assert_eq!(write_slots(slots, true), 0xc000_0004);
        assert_eq!(write_slots(vec![(31, WriteOnly)], false), 1 << 31);
    }

    #[test]
    fn argument_buffer_query_contract() {
        let mut a = [0; 8];
        assert!(ArgumentQuery::parse(a, 0).is_err());
        a[0] = 17;
        assert!(matches!(
            ArgumentQuery::parse(a, 0),
            Ok(ArgumentQuery::Resource(17))
        ));
        a[1] = 1;
        assert!(matches!(
            ArgumentQuery::parse(a, 0),
            Ok(ArgumentQuery::BufferAddress(17))
        ));
        a[1] = 2;
        assert!(ArgumentQuery::parse(a, 0).is_err());
        a[0] = 0;
        assert!(matches!(
            ArgumentQuery::parse(a, 0),
            Ok(ArgumentQuery::Limits)
        ));
        assert!(ArgumentQuery::parse(a, 1).is_err());
        a[7] = 1;
        assert!(ArgumentQuery::parse(a, 0).is_err());
        a[7] = 0;
        a[1] = 3;
        assert!(ArgumentQuery::parse(a, 0).is_err());
        let count = rt::IndexClass::Sampler.range().len() as u64;
        assert!(count >= 1024);
        assert_eq!(argument_limits(rt::ArgumentBuffersTier::Tier1), count << 32);
        assert_eq!(
            argument_limits(rt::ArgumentBuffersTier::Tier2),
            (count << 32) | 1
        );
    }
    #[test]
    fn bounded_size() {
        assert!(checked32(u64::MAX).is_err());
    }
    #[test]
    fn metal_symbols() {
        assert_eq!(symbol(b"shader").unwrap(), "shader");
        assert!(symbol(&[255]).is_err());
        assert!(symbol(b"shader\0other").is_err());
        assert!(symbol(&[b'a'; 4097]).is_err());
    }
}
