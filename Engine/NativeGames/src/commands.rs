// SPDX-License-Identifier: GPL-3.0-only
use super::*;
use crate::inplace::{Kind, Sample};
use crate::resources::{checked32 as u, Renderer};
use crate::twin::{self, written_slots};
use crate::wire::{u32le, u64le, BULK, COMMAND};
use std::collections::VecDeque;

pub(crate) fn load(v: u64) -> Result<rt::LoadAction> {
    match v {
        0 => Ok(rt::LoadAction::DontCare),
        1 => Ok(rt::LoadAction::Load),
        2 => Ok(rt::LoadAction::Clear),
        _ => Err("unsupported load action".into()),
    }
}
pub(crate) fn store(v: u64) -> Result<rt::StoreAction> {
    match v {
        0 => Ok(rt::StoreAction::DontCare),
        1 => Ok(rt::StoreAction::Store),
        4 => Ok(rt::StoreAction::Unknown),
        _ => Err("unsupported store action".into()),
    }
}
pub(crate) fn float(v: u64) -> Result<f64> {
    let value = f32::from_bits(u(v)?);
    if !value.is_finite() {
        return Err("non-finite rendering parameter".into());
    }
    Ok(value.into())
}
fn range(start: u64, len: u64) -> Result<std::ops::Range<u64>> {
    Ok(start..start.checked_add(len).ok_or("offset overflow")?)
}
fn inline(data: &[u8], start: u64, len: u64) -> Result<&[u8]> {
    let r = range(start, len)?;
    data.get(r.start.try_into()?..r.end.try_into()?)
        .ok_or_else(|| "bytes outside command packet".into())
}

fn valid_shader_stages(stages: u64, render: bool) -> bool {
    if render {
        (1..=3).contains(&stages)
    } else {
        stages == 0
    }
}

fn barrier_stages(after: u64, before: u64, render: bool) -> Result<()> {
    if !valid_shader_stages(after, render) || !valid_shader_stages(before, render) {
        return Err("unsupported Metal barrier stage".into());
    }
    Ok(())
}

fn barrier_scope(a: &[u64; 10], render: bool) -> Result<rt::BarrierScope> {
    barrier_stages(a[1], a[2], render)?;
    if a[0] == 0 || (!render && a[0] > 3) || a[3..] != [0; 7] {
        return Err("invalid Metal barrier scope".into());
    }
    Ok(rt::BarrierScope::try_from(u(a[0])?)?)
}

fn array_bytes<'a>(data: &'a [u8], a: &[u64; 10], stride: u64, max: u64) -> Result<&'a [u8]> {
    if a[1] == 0 || a[1] > max {
        return Err("invalid command array count".into());
    }
    inline(
        data,
        a[0],
        a[1].checked_mul(stride).ok_or("command array overflow")?,
    )
}

fn viewports(data: &[u8], a: &[u64; 10]) -> Result<Vec<rt::Viewport>> {
    let mut result = Vec::new();
    for row in array_bytes(data, a, 48, 16)?.chunks_exact(48) {
        let v: [f64; 6] = std::array::from_fn(|i| f64::from_bits(u64le(&row[8 * i..])));
        if v.iter().any(|x| !x.is_finite()) {
            return Err("non-finite viewport".into());
        }
        result.push(rt::Viewport {
            origin_x: v[0],
            origin_y: v[1],
            width: v[2],
            height: v[3],
            znear: v[4],
            zfar: v[5],
        });
    }
    Ok(result)
}

fn scissors(data: &[u8], a: &[u64; 10]) -> Result<Vec<rt::ScissorRect>> {
    let mut result = Vec::new();
    for row in array_bytes(data, a, 32, 16)?.chunks_exact(32) {
        let [x, y, width, height]: [u64; 4] = std::array::from_fn(|i| u64le(&row[8 * i..]));
        range(x, width)?;
        range(y, height)?;
        result.push(rt::ScissorRect {
            x,
            y,
            width,
            height,
        });
    }
    Ok(result)
}

fn resource_usage(kind: u32, a: &[u64; 10], render: bool) -> Result<rt::ResourceUsage> {
    use rt::ResourceUsage as Usage;
    let valid_stages = valid_shader_stages(a[2], render);
    if kind > 1 || a[0] == 0 || !valid_stages || a[3..].iter().any(|&v| v != 0) {
        return Err("invalid resource declaration".into());
    }
    Ok(match a[1] {
        1 => Usage::READ,
        2 => Usage::WRITE,
        3 => Usage::READ | Usage::WRITE,
        4 => Usage::SAMPLE,
        5 => Usage::READ | Usage::SAMPLE,
        6 => Usage::WRITE | Usage::SAMPLE,
        7 => Usage::READ | Usage::WRITE | Usage::SAMPLE,
        _ => return Err("invalid resource usage".into()),
    })
}

// Argument bytes are GPU input. Inspect only the declared range and the
// command metadata; the runtime validates the underlying block placement.
fn indirect_offset(op: u32, flags: u32, a: &[u64; 10], length: u64) -> Result<u64> {
    let (field, bytes, used) = match op {
        38 if a[2..5]
            .iter()
            .all(|&n| (1..=u64::from(u32::MAX)).contains(&n)) =>
        {
            (1, 12, 5)
        }
        39 => (2, 16, 3),
        40 if a[2] != 0 => (5, 20, 6),
        _ => return Err("invalid indirect command".into()),
    };
    let offset = a[field];
    if flags != 0
        || a[field - 1] == 0
        || a[used..].iter().any(|&v| v != 0)
        || offset % 4 != 0
        || offset.checked_add(bytes).is_none_or(|end| end > length)
    {
        return Err("invalid indirect arguments".into());
    }
    Ok(offset)
}

fn fence_handle(flags: u32, a: &[u64; 10], render: bool) -> Result<u64> {
    if flags != 0 || a[0] == 0 || !valid_shader_stages(a[1], render) || a[2..] != [0; 8] {
        return Err("invalid fence command".into());
    }
    Ok(a[0])
}

enum Encoder {
    None,
    Compute(Box<rt::ComputeCommandEncoder>),
    Render(Box<rt::RenderCommandEncoder>),
    Blit(Box<rt::BlitCommandEncoder>),
}
use Encoder::{Blit, Compute, Render};

// The wire limit applies to records and the trailing inline blob together.
// Prove that the multiplication fits before splitting the packet.
pub(crate) fn record_bytes(count: u64, size: usize) -> Result<usize> {
    if size > BULK {
        return Err("Metal command payload exceeds 64 MiB".into());
    }
    if count > (size / COMMAND) as u64 {
        return Err("truncated Metal command records".into());
    }
    Ok(count as usize * COMMAND)
}

/// One command buffer as it arrived: its records, and the inline data they point
/// into. In process the two lie apart, where the frontend recorded them.
#[derive(Clone, Copy)]
pub(crate) struct Commands<'a> {
    pub records: &'a [[u8; COMMAND]],
    pub bytes: &'a [u8],
}

impl<'a> Commands<'a> {
    /// The two parts of one packet.
    pub fn split(count: u64, payload: &'a [u8]) -> Result<Self> {
        let (records, bytes) = payload.split_at(record_bytes(count, payload.len())?);
        Ok(Self {
            records: records.as_chunks().0,
            bytes,
        })
    }

    pub fn count(&self) -> u64 {
        self.records.len() as u64
    }

    /// The bytes of both parts.
    pub fn size(&self) -> usize {
        self.records.len() * COMMAND + self.bytes.len()
    }
}

enum Records<'a> {
    Contiguous(&'a [[u8; COMMAND]]),
    Indexed(Vec<&'a [u8; COMMAND]>),
}

impl<'a> Records<'a> {
    fn get(&self, index: usize) -> Option<&'a [u8; COMMAND]> {
        match self {
            Self::Contiguous(records) => (*records).get(index),
            Self::Indexed(records) => records.get(index).copied(),
        }
    }
}

impl Renderer {
    // A copy: other threads place resources in the heap meanwhile.
    fn heap_blocks(&self, heap: u64) -> Result<Vec<rt::BlockId>> {
        Ok(self.maker().heaps().get(heap)?.blocks().collect())
    }

    fn has_twin(&self, id: u64) -> bool {
        self.buffers.get(&id).is_some_and(|b| b.twin.is_some())
    }

    /// What a shader, vertex fetch or indirect argument reads of a buffer: its twin, unless
    /// this encoder wrote it.
    fn read_side(&self, twins: &twin::Encoding, id: u64) -> Result<&rt::Buffer> {
        match self.buffers.get(&id) {
            Some(b) if !twins.written(id) => Ok(b.twin.as_ref().map_or(&b.raw, |t| &t.raw)),
            _ => self.buffer(id),
        }
    }

    /// GPU work writes these bytes of a buffer: to be refreshed if it has a twin.
    fn wrote(&self, twins: &mut twin::Encoding, id: u64, start: u64, length: u64) {
        if let Some(b) = self.buffers.get(&id).filter(|b| b.twin.is_some()) {
            let end = start.saturating_add(length).min(b.raw.length());
            twins.wrote(id, start, end);
        }
    }

    /// The same through a texture over a buffer: all of it, rows are not followed.
    fn wrote_texture(&self, twins: &mut twin::Encoding, texture: u64) {
        if let Some(buffer) = self.texture_buffer(texture) {
            self.wrote(twins, buffer, 0, u64::MAX);
        }
    }

    /// Before a draw or a dispatch: slots of a buffer that it writes go to the master.
    fn move_to_masters(&self, twins: &mut twin::Encoding, active: &mut Encoder) -> Result<()> {
        let length = |id| self.buffers.get(&id).map_or(0, |b| b.raw.length());
        for r in twins.work(length) {
            let target = Some(self.buffer(r.buffer)?);
            match (r.stage, &mut *active) {
                (0, Compute(c)) => {
                    c.set_buffer_with_attribute_stride(target, r.offset, r.stride, r.index)?
                }
                (1, Render(e)) => {
                    e.set_vertex_buffer_with_attribute_stride(target, r.offset, r.stride, r.index)?
                }
                (2, Render(e)) => e.set_fragment_buffer(target, r.offset, r.index)?,
                _ => return Err("buffer slot outside its encoder".into()),
            }
        }
        Ok(())
    }

    /// Outside any encoder: what GPU work wrote into masters goes to their twins.
    fn refresh_written(&self, commands: &rt::CommandBuffer, dirty: &[twin::Refresh]) -> Result<bool> {
        if dirty.is_empty() {
            return Ok(false);
        }
        self.tell_written(dirty);
        self.encode_refresh(commands, dirty)
    }

    fn begin_render(
        &self,
        commands: &rt::CommandBuffer,
        flags: u32,
        a: [u64; 10],
        subresource: [u32; 4],
    ) -> Result<Encoder> {
        let mut pass = rt::RenderPassDescriptor::default();
        let color = &mut pass.color_attachments[0];
        color.texture = Some(self.texture(a[0])?.clone());
        color.slice = subresource[0];
        color.level = subresource[1];
        color.load_action = load(a[1])?;
        color.store_action = store(a[2])?;
        color.clear_color =
            rt::ClearColor::new(float(a[3])?, float(a[4])?, float(a[5])?, float(a[6])?);
        if a[7] != 0 {
            let depth = &mut pass.depth_attachment;
            depth.texture = Some(self.texture(a[7])?.clone());
            depth.slice = subresource[2];
            depth.level = subresource[3];
            depth.load_action = load(a[8])?;
            depth.store_action = store(a[9])?;
            depth.clear_depth = float(flags.into())?;
        }
        Ok(Render(Box::new(commands.render_command_encoder(&pass)?)))
    }

    pub(crate) fn encode_commands(&self, work: Commands<'_>) -> Result<rt::CommandBuffer> {
        self.encode_records_inner::<false>(Records::Contiguous(work.records), work.bytes, None)
    }

    pub(crate) fn encode_commands_inplace(
        &self,
        work: Commands<'_>,
        sample: &mut Sample,
    ) -> Result<rt::CommandBuffer> {
        let records = Records::Contiguous(work.records);
        self.encode_records_inner::<true>(records, work.bytes, Some(sample))
    }

    /// One command buffer of the given records, whose inline data is in `bytes`.
    pub(crate) fn encode_records<'a>(
        &self,
        records: impl IntoIterator<Item = &'a [u8; COMMAND]>,
        bytes: &[u8],
    ) -> Result<rt::CommandBuffer> {
        self.encode_records_inner::<false>(Records::Indexed(records.into_iter().collect()), bytes, None)
    }

    fn encode_records_inner<'a, const MARKED: bool>(
        &self,
        records: Records<'a>,
        bytes: &[u8],
        mut sample: Option<&mut Sample>,
    ) -> Result<rt::CommandBuffer> {
        let cb = self.queue.command_buffer()?;
        if MARKED {
            sample.as_deref_mut().unwrap().arm(&cb);
        }
        let mut active = Encoder::None;
        let mut attachment = None;
        let mut targets = attachments::Targets::default();
        // What earlier work wrote, or the CPU changed, is brought to the twins first.
        if self.encode_pending(&cb)? && MARKED {
            sample.as_deref_mut().unwrap().boundary(&cb, Kind::Other);
        }
        let tracking = self.twins.any();
        let mut twins = twin::Encoding::default();
        let mut visibility = 0;
        // The compute encoder being recorded: its first record and dispatch type. And records to
        // go through again, to give a new encoder the state of the one before it.
        let (mut next, mut began) = (0, (0, rt::DispatchType::Serial));
        let mut replay = VecDeque::new();
        loop {
            let (cmd, again) = match replay.pop_front() {
                Some(cmd) => (cmd, true),
                None => {
                    let Some(cmd) = records.get(next) else { break };
                    next += 1;
                    (cmd, false)
                }
            };
            let op = u32le(cmd);
            let stage = u32le(&cmd[4..]);
            let a: [u64; 10] = std::array::from_fn(|i| u64le(&cmd[8 + i * 8..]));
            if (attachment.is_some() && op != 2) || (targets.pending() && !matches!(op, 30 | 31)) {
                return Err("attachment without render pass".into());
            }
            // A dispatch that may read by address what this encoder wrote: the refresh cannot go
            // inside the encoder, so the encoder ends here and another takes over. A render pass
            // is not split, its attachments may not survive that.
            if tracking
                && !again
                && matches!(op, 9 | 38)
                && matches!(active, Compute(_))
                && twins.stale(|id| self.buffers.get(&id).map(|b| b.raw.block()))
            {
                if let Compute(c) = std::mem::replace(&mut active, Encoder::None) {
                    c.end_encoding();
                    if MARKED {
                        sample.as_deref_mut().unwrap().boundary(&cb, Kind::Compute);
                    }
                }
                if self.refresh_written(&cb, &twins.take_dirty())? && MARKED {
                    sample.as_deref_mut().unwrap().boundary(&cb, Kind::Other);
                }
                active = Compute(Box::new(cb.compute_command_encoder(began.1)?));
                // Neither the work already encoded nor its barriers.
                replay.extend(
                    (began.0..next - 1)
                        .filter_map(|index| records.get(index))
                        .filter(|r| !matches!(u32le(*r), 9 | 38 | 42 | 43)),
                );
                replay.push_back(cmd);
                continue;
            }
            if tracking && matches!(op, 9..=11 | 38..=40) {
                self.move_to_masters(&mut twins, &mut active)?;
            }
            let sampled_pipeline = MARKED && sample.as_deref_mut().unwrap().want_pipeline_work(op);
            let armed_pipeline = if sampled_pipeline {
                let armed = match &mut active {
                    Compute(c) => c.arm_pipeline_sample(),
                    Render(r) => r.arm_pipeline_sample(),
                    _ => false,
                };
                sample.as_deref_mut().unwrap().pipeline_armed(armed);
                armed
            } else {
                false
            };
            match (op, &mut active) {
                (41, Compute(c)) if stage == 0 && a[1] < 31 && a[2..] == [0; 8] => {
                    let length = u(a[0])?;
                    if length > self.device.max_threadgroup_memory_length() {
                        return Err("threadgroup memory exceeds device limit".into());
                    }
                    c.set_threadgroup_memory_length(length, u(a[1])?)?;
                }
                (42, e) if stage == 0 => {
                    let scope = barrier_scope(&a, matches!(e, Render(_)))?;
                    match e {
                        Compute(c) => c.memory_barrier(),
                        Render(r) => r.memory_barrier_with_scope(scope)?,
                        _ => return Err("barrier outside a shader encoder".into()),
                    }
                }
                (43, e) if stage == 0 && a[4..] == [0; 6] => {
                    barrier_stages(a[2], a[3], matches!(e, Render(_)))?;
                    let mut resources = Vec::new();
                    for entry in array_bytes(bytes, &a, 8, 65536)?.chunks_exact(8) {
                        let id = u64le(entry);
                        resources.push(if let Some(b) = self.buffers.get(&id) {
                            rt::Resource::Buffer(&b.raw)
                        } else {
                            rt::Resource::Texture(self.texture(id)?)
                        });
                    }
                    // The pinned runtime orders all compute accesses. Render
                    // also needs the resources to identify attachment reads.
                    match e {
                        Compute(c) => c.memory_barrier(),
                        Render(r) => r.memory_barrier_with_resources(&resources)?,
                        _ => return Err("resource barrier outside a shader encoder".into()),
                    }
                }
                (44, Render(r)) if stage == 0 && a[2..] == [0; 8] => {
                    r.set_viewports(&viewports(bytes, &a)?)?;
                }
                (45, Render(r)) if stage == 0 && a[2..] == [0; 8] => {
                    r.set_scissor_rects(&scissors(bytes, &a)?)?;
                }
                (46, Render(r)) if stage == 0 && a == [0; 10] => {
                    r.memory_barrier_with_scope(rt::BarrierScope::RENDER_TARGETS)?;
                }
                (36 | 37, e) => {
                    let id = fence_handle(stage, &a, matches!(e, Render(_)))?;
                    let fence = self.fences.get(&id).ok_or("unknown Metal fence")?;
                    // The runtime orders the entire render pass at its barriers,
                    // a stronger dependency than an individual render stage.
                    match (op, e) {
                        (36, Compute(c)) => c.update_fence(fence)?,
                        (37, Compute(c)) => c.wait_for_fence(fence)?,
                        (36, Blit(b)) => b.update_fence(fence)?,
                        (37, Blit(b)) => b.wait_for_fence(fence)?,
                        (36, Render(r)) => r.update_fence(fence)?,
                        (37, Render(r)) => r.wait_for_fence(fence)?,
                        _ => return Err("fence command outside an encoder".into()),
                    }
                }
                (28, e) => {
                    if stage != 0
                        || !valid_shader_stages(a[1], matches!(e, Render(_)))
                        || a[2..] != [0; 8]
                    {
                        return Err("invalid heap declaration".into());
                    }
                    for master in self.heap_blocks(a[0])? {
                        if tracking && stage == 0 && matches!(e, Compute(_)) {
                            twins.declare_heap(master);
                        }
                        // Shaders reach the heap's buffers at their twins' addresses.
                        let blocks = self.twins.heap_blocks(master).iter().copied();
                        for block in std::iter::once(master).chain(blocks) {
                            match &mut *e {
                                Compute(c) => c.use_heap(block)?,
                                Render(r) => r.use_heap(block)?,
                                _ => {
                                    return Err("heap declaration outside a shader encoder".into())
                                }
                            }
                        }
                    }
                }
                (27, e) => {
                    let usage = resource_usage(stage, &a, matches!(e, Render(_)))?;
                    // Usage words with the write bit.
                    let writes = a[1] & 2 != 0;
                    let mut resources = [None, None];
                    if stage == 0 {
                        let master = self.buffer(a[0])?;
                        let twin = self.buffers[&a[0]].twin.as_ref();
                        resources[0] = twin.map(|t| rt::Resource::Buffer(&t.raw));
                        if twin.is_none() || writes || twins.written(a[0]) {
                            resources[1] = Some(rt::Resource::Buffer(master));
                        }
                        // A write through the address lands in the twin and stays there.
                        twins.unbound_writes += u64::from(twin.is_some() && writes && !again);
                        if twin.is_some() {
                            twins.declare(a[0]);
                        }
                    } else {
                        resources[0] = Some(rt::Resource::Texture(self.texture(a[0])?));
                        if tracking && writes {
                            self.wrote_texture(&mut twins, a[0]);
                        }
                    }
                    // The runtime tracks indirect accesses across the whole
                    // render pass, including either requested shader stage.
                    for resource in resources.into_iter().flatten() {
                        match e {
                            Compute(c) => c.use_resource(resource, usage)?,
                            Render(r) => r.use_resource(resource, usage)?,
                            _ => {
                                return Err("resource declaration outside a shader encoder".into())
                            }
                        }
                    }
                }
                (30, Encoder::None) => {
                    targets.add(stage, a)?;
                    if tracking {
                        self.wrote_texture(&mut twins, a[0]);
                    }
                }
                (31, Encoder::None) => {
                    visibility = a[2];
                    let pass = targets.begin(self, stage, a)?;
                    active = Render(Box::new(cb.render_command_encoder(&pass)?));
                }
                (32, Render(r)) => {
                    let desc = attachments::depth_stencil(stage, a)?;
                    r.set_depth_stencil_state(Some(&self.device.new_depth_stencil_state(&desc)))?;
                }
                (33, Render(r)) if stage == 0 && a[2..] == [0; 8] => {
                    r.set_stencil_front_back_reference_value(u(a[0])?, u(a[1])?);
                }
                (26, Encoder::None) => attachment = Some([u(a[0])?, u(a[1])?, u(a[2])?, u(a[3])?]),
                (1, Encoder::None) if a == [0; 10] => {
                    let dispatch = match stage {
                        0 => rt::DispatchType::Serial,
                        1 => rt::DispatchType::Concurrent,
                        _ => return Err("invalid compute dispatch type".into()),
                    };
                    began = (next, dispatch);
                    active = Compute(Box::new(cb.compute_command_encoder(dispatch)?));
                }
                (2, Encoder::None) => {
                    visibility = 0;
                    if tracking {
                        self.wrote_texture(&mut twins, a[0]);
                        self.wrote_texture(&mut twins, a[7]);
                    }
                    active =
                        self.begin_render(&cb, stage, a, attachment.take().unwrap_or([0; 4]))?
                }
                (3, Encoder::None) => active = Blit(Box::new(cb.blit_command_encoder()?)),
                (4, _) => {
                    let kind = match std::mem::replace(&mut active, Encoder::None) {
                        Compute(c) => {
                            c.end_encoding();
                            Kind::Compute
                        }
                        Render(r) => {
                            r.end_encoding();
                            Kind::Render
                        }
                        Blit(b) => {
                            b.end_encoding();
                            Kind::Blit
                        }
                        Encoder::None => return Err("no encoder to end".into()),
                    };
                    if MARKED {
                        let sample = sample.as_deref_mut().unwrap();
                        sample.bind_pipeline(|| 0);
                        sample.boundary(&cb, kind);
                    }
                    // A copy cannot follow a write inside its pass: the encoder's writes are
                    // brought to the twins before the next one.
                    if self.refresh_written(&cb, &twins.end())? && MARKED {
                        sample.as_deref_mut().unwrap().boundary(&cb, Kind::Other);
                    }
                }
                (5, Compute(c)) => {
                    let state = self.compute.get(&a[0]).ok_or("unknown compute state")?;
                    c.set_compute_pipeline_state(state)?;
                    if MARKED {
                        sample.as_deref_mut().unwrap().bind_pipeline(|| {
                            self.inplace
                                .as_ref()
                                .map_or(0, |mode| mode.pipeline_alias(a[0]))
                        });
                    }
                    if tracking {
                        let writes = written_slots(state.buffer_accesses(), state.buffer_extents());
                        twins.pipeline(0, writes);
                    }
                }
                (5, Render(r)) => {
                    let state = self.render.get(&a[0]).ok_or("unknown render state")?;
                    r.set_render_pipeline_state(state)?;
                    if MARKED {
                        sample.as_deref_mut().unwrap().bind_pipeline(|| {
                            self.inplace
                                .as_ref()
                                .map_or(0, |mode| mode.pipeline_alias(a[0]))
                        });
                    }
                    if tracking {
                        for (at, of) in [(1, rt::Stage::Vertex), (2, rt::Stage::Fragment)] {
                            let writes =
                                written_slots(state.buffer_accesses(of), state.buffer_extents(of));
                            twins.pipeline(at, writes);
                        }
                    }
                }
                (6, e) => {
                    let index = u(a[0])?;
                    let target = if a[1] == 0 {
                        None
                    } else {
                        Some(self.read_side(&twins, a[1])?)
                    };
                    match (stage, e) {
                        (0, Compute(c)) => {
                            c.set_buffer_with_attribute_stride(target, a[2], a[3], index)?
                        }
                        (1, Render(r)) => {
                            r.set_vertex_buffer_with_attribute_stride(target, a[2], a[3], index)?
                        }
                        (2, Render(r)) if a[3] == 0 => {
                            r.set_fragment_buffer(target, a[2], index)?
                        }
                        _ => return Err("invalid buffer stage".into()),
                    }
                    if tracking {
                        let bound = self.has_twin(a[1]).then_some((a[1], a[2], a[3]));
                        twins.bind(stage as usize, index, bound);
                    }
                }
                (7, e) => {
                    let index = u(a[0])?;
                    let data = inline(bytes, a[1], a[2])?;
                    match (stage, e) {
                        (0, Compute(c)) => c.set_bytes_with_attribute_stride(data, a[3], index)?,
                        (1, Render(r)) => {
                            r.set_vertex_bytes_with_attribute_stride(data, a[3], index)?
                        }
                        (2, Render(r)) if a[3] == 0 => r.set_fragment_bytes(data, index)?,
                        _ => return Err("invalid inline byte stage".into()),
                    }
                    if tracking {
                        twins.bind(stage as usize, index, None);
                    }
                }
                (8, e) => {
                    let index = u(a[0])?;
                    let target = if a[1] == 0 {
                        None
                    } else {
                        Some(self.texture(a[1])?)
                    };
                    match (stage, e) {
                        (0, Compute(c)) => c.set_texture(target, index)?,
                        (1, Render(r)) => r.set_vertex_texture(target, index)?,
                        (2, Render(r)) => r.set_fragment_texture(target, index)?,
                        _ => return Err("invalid texture stage".into()),
                    }
                    if tracking
                        && target.is_some_and(|t| {
                            t.descriptor()
                                .usage
                                .contains(rt::TextureUsage::SHADER_WRITE)
                        })
                    {
                        self.wrote_texture(&mut twins, a[1]);
                    }
                }
                (38, Compute(c)) => {
                    let args = self.read_side(&twins, a[0])?;
                    let offset = indirect_offset(op, stage, &a, args.length())?;
                    c.dispatch_threadgroups_with_indirect_buffer(
                        args,
                        offset,
                        [u(a[2])?, u(a[3])?, u(a[4])?],
                    )?;
                }
                (39, Render(r)) => {
                    let args = self.read_side(&twins, a[1])?;
                    let offset = indirect_offset(op, stage, &a, args.length())?;
                    r.draw_primitives_indirect(
                        rt::PrimitiveType::try_from(u(a[0])?)?,
                        args,
                        offset,
                    )?;
                }
                (40, Render(r)) => {
                    let args = self.read_side(&twins, a[4])?;
                    let offset = indirect_offset(op, stage, &a, args.length())?;
                    let indices = rt::IndexBuffer {
                        buffer: self.read_side(&twins, a[2])?,
                        offset: a[3],
                        index_type: rt::IndexType::try_from(u(a[1])?)?,
                    };
                    r.draw_indexed_primitives_indirect(
                        rt::PrimitiveType::try_from(u(a[0])?)?,
                        indices,
                        args,
                        offset,
                    )?;
                }
                (9, Compute(c)) => {
                    let grid = [u(a[0])?, u(a[1])?, u(a[2])?];
                    let threads = [u(a[3])?, u(a[4])?, u(a[5])?];
                    match stage {
                        0 => c.dispatch_threadgroups(grid, threads)?,
                        1 => c.dispatch_threads(grid, threads)?,
                        _ => return Err("invalid compute dispatch".into()),
                    }
                }
                (10, Render(r)) => r.draw_primitives(
                    rt::PrimitiveType::try_from(u(a[0])?)?,
                    u(a[1])?,
                    u(a[2])?,
                    u(a[3])?,
                    u(a[4])?,
                )?,
                (11, Render(r)) => {
                    let idx = rt::IndexBuffer {
                        buffer: self.read_side(&twins, a[3])?,
                        offset: a[4],
                        index_type: rt::IndexType::try_from(u(a[2])?)?,
                    };
                    r.draw_indexed_primitives(
                        rt::PrimitiveType::try_from(u(a[0])?)?,
                        u(a[1])?,
                        idx,
                        u(a[5])?,
                        i32::try_from(a[6] as i64)?,
                        u(a[7])?,
                    )?;
                }
                (12, Blit(b)) => {
                    b.copy_from_buffer_to_buffer(
                        self.buffer(a[0])?,
                        a[1],
                        self.buffer(a[2])?,
                        a[3],
                        a[4],
                    )?;
                    self.wrote(&mut twins, a[2], a[3], a[4]);
                }
                (13, Blit(b)) => {
                    b.fill_buffer(self.buffer(a[0])?, range(a[1], a[2])?, a[3].try_into()?)?;
                    self.wrote(&mut twins, a[0], a[1], a[2]);
                }
                (14 | 15, Blit(b)) => {
                    let t = self.texture(a[0])?;
                    let buf = self.buffer(a[5])?;
                    let place =
                        self.textures[&a[0]]
                            .shape
                            .place(u(a[8])?, u(a[9])?, u(a[1])?, u(a[2])?);
                    let size = [u(a[3])?, u(a[4])?, 1];
                    let [row, rows] = self.textures[&a[0]].shape.region(place, size)?;
                    if a[7] < row && rows > 1 {
                        return Err("invalid texture pitch".into());
                    }
                    let layout = rt::BufferLayout {
                        offset: a[6],
                        bytes_per_row: a[7],
                        bytes_per_image: a[7].checked_mul(rows).ok_or("blit pitch overflow")?,
                    };
                    if op == 14 {
                        b.copy_from_texture_to_buffer(t, place, size, buf, layout)?;
                        self.wrote(&mut twins, a[5], a[6], a[7].saturating_mul(rows));
                    } else {
                        b.copy_from_buffer(buf, layout, size, t, place)?;
                        self.wrote_texture(&mut twins, a[0]);
                    }
                }
                (16, Render(r)) => r.set_viewport(rt::Viewport {
                    origin_x: float(a[0])?,
                    origin_y: float(a[1])?,
                    width: float(a[2])?,
                    height: float(a[3])?,
                    znear: float(a[4])?,
                    zfar: float(a[5])?,
                })?,
                (17, Render(r)) => r.set_scissor_rect(rt::ScissorRect {
                    x: a[0],
                    y: a[1],
                    width: a[2],
                    height: a[3],
                }),
                (18, Render(r)) => r.set_cull_mode(rt::CullMode::try_from(u(a[0])?)?),
                (19, Render(r)) => r.set_front_facing_winding(rt::Winding::try_from(u(a[0])?)?),
                (49, Render(r)) if stage == 0 && a[3..] == [0; 7] => {
                    r.set_depth_bias(
                        float(a[0])? as f32,
                        float(a[1])? as f32,
                        float(a[2])? as f32,
                    );
                }
                (50, Render(r)) if stage == 0 && a[1..] == [0; 9] => {
                    let mode = match a[0] {
                        0 => rt::DepthClipMode::Clip,
                        1 => rt::DepthClipMode::Clamp,
                        _ => return Err("invalid depth clip mode".into()),
                    };
                    r.set_depth_clip_mode(mode)?;
                }
                (51, Render(r)) if stage == 0 && a[1] <= 1 && a[2..] == [0; 8] => {
                    let action = store(a[1])?;
                    match a[0] {
                        0..=7 => r.set_color_store_action(action, a[0] as usize)?,
                        8 => r.set_depth_store_action(action)?,
                        9 => r.set_stencil_store_action(action)?,
                        _ => return Err("invalid store attachment".into()),
                    }
                }
                (52, Render(r)) if stage == 0 && a[2..] == [0; 8] => {
                    let mode = match a[0] {
                        0 => rt::VisibilityResultMode::Disabled,
                        1 => rt::VisibilityResultMode::Boolean,
                        2 => rt::VisibilityResultMode::Counting,
                        _ => return Err("invalid visibility mode".into()),
                    };
                    r.set_visibility_result_mode(mode, a[1])?;
                    if tracking && a[0] != 0 {
                        self.wrote(&mut twins, visibility, a[1], 8);
                    }
                }
                (20, Render(r)) => {
                    let mut d = rt::DepthStencilDescriptor::default();
                    d.depth_compare_function = rt::CompareFunction::try_from(u(a[0])?)?;
                    d.depth_write_enabled = a[1] != 0;
                    r.set_depth_stencil_state(Some(&self.device.new_depth_stencil_state(&d)))?;
                }
                (21, Render(r)) => {
                    r.set_triangle_fill_mode(rt::TriangleFillMode::try_from(u(a[0])?)?)?
                }
                (22, e) => {
                    let index = u(a[0])?;
                    let target = if a[1] == 0 {
                        None
                    } else {
                        Some(&self.samplers.get(&a[1]).ok_or("unknown sampler")?.0)
                    };
                    match (stage, e) {
                        (0, Compute(c)) => c.set_sampler_state(target, index)?,
                        (1, Render(r)) => r.set_vertex_sampler_state(target, index)?,
                        (2, Render(r)) => r.set_fragment_sampler_state(target, index)?,
                        _ => return Err("invalid Metal sampler stage".into()),
                    }
                }
                (23, Render(r)) => r.set_blend_color(
                    f32::from_bits(u(a[0])?),
                    f32::from_bits(u(a[1])?),
                    f32::from_bits(u(a[2])?),
                    f32::from_bits(u(a[3])?),
                ),
                (48, Blit(b)) => {
                    let texture = self.texture(a[0])?;
                    if a[3..] != [0; 7] {
                        return Err("invalid texture optimization arguments".into());
                    }
                    let slice = u(a[1])?;
                    let level = u(a[2])?;
                    match stage {
                        0 if slice == 0 && level == 0 => {
                            b.optimize_contents_for_gpu_access(texture)?
                        }
                        1 if slice == 0 && level == 0 => {
                            b.optimize_contents_for_cpu_access(texture)?
                        }
                        2 => b.optimize_contents_for_gpu_access_of_level(texture, slice, level)?,
                        3 => b.optimize_contents_for_cpu_access_of_level(texture, slice, level)?,
                        _ => return Err("invalid texture optimization mode".into()),
                    }
                }
                (24, Blit(b)) => {
                    let tex = self.textures.get(&a[0]).ok_or("unknown texture")?;
                    if !tex.shape.can_generate() {
                        return Err("mipmap generation unsupported for this format".into());
                    }
                    b.generate_mipmaps(&tex.raw)?;
                    self.wrote_texture(&mut twins, a[0]);
                }
                (25, Blit(b)) => {
                    let src = self.textures.get(&a[0]).ok_or("unknown source texture")?;
                    let dst = self
                        .textures
                        .get(&a[5])
                        .ok_or("unknown destination texture")?;
                    let size = [stage >> 16, stage & 65535, 1];
                    let from = src.shape.place(u(a[1])?, u(a[2])?, u(a[3])?, u(a[4])?);
                    let to = dst.shape.place(u(a[6])?, u(a[7])?, u(a[8])?, u(a[9])?);
                    if src.shape.format != dst.shape.format
                        || (a[0] == a[5] && from.slice == to.slice && from.level == to.level)
                    {
                        return Err("incompatible texture copy".into());
                    }
                    src.shape.region(from, size)?;
                    dst.shape.region(to, size)?;
                    b.copy_from_texture(&src.raw, from, size, &dst.raw, to)?;
                    self.wrote_texture(&mut twins, a[5]);
                }
                _ => return Err("unsupported Metal command or encoder sequence".into()),
            }
            if armed_pipeline {
                let finished = match &mut active {
                    Compute(c) => c.finish_pipeline_sample(),
                    Render(r) => r.finish_pipeline_sample(),
                    _ => false,
                };
                sample.as_deref_mut().unwrap().pipeline_finished(finished);
            }
            if MARKED {
                let sample = sample.as_deref_mut().unwrap();
                match (op, &mut active) {
                    (9 | 38, Compute(c)) => sample.dispatch(c),
                    (10 | 11 | 39 | 40, Render(_)) => sample.draw(),
                    _ => (),
                }
            }
        }
        if !matches!(active, Encoder::None) || attachment.is_some() || targets.pending() {
            return Err("missing endEncoding".into());
        }
        if twins.unbound_writes != 0 {
            let now = crate::profile::now();
            crate::profile::record(51, now, now, twins.unbound_writes, 0, 0, 0);
        }
        if MARKED {
            sample.as_deref_mut().unwrap().seal(&cb);
        }
        Ok(cb)
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn command_capacity_counts_blob_and_records() {
        let max = (BULK / COMMAND) as u64;
        assert!(max > 65_536);
        assert_eq!(
            record_bytes(65_537, 65_537 * COMMAND).unwrap(),
            65_537 * COMMAND
        );
        assert_eq!(record_bytes(max, BULK).unwrap(), BULK - BULK % COMMAND);
        assert!(record_bytes(max + 1, BULK).is_err());
        assert!(record_bytes(u64::MAX, BULK).is_err());
        assert!(record_bytes(1, COMMAND - 1).is_err());
        assert!(record_bytes(1, BULK + 1).is_err());
    }

    #[test]
    fn barrier_scope_and_stage_domains() {
        let mut a = [0; 10];
        for scope in 0..=8 {
            a[0] = scope;
            assert_eq!(barrier_scope(&a, false).is_ok(), (1..=3).contains(&scope));
            a[1] = 3;
            a[2] = 2;
            assert_eq!(barrier_scope(&a, true).is_ok(), (1..=7).contains(&scope));
            a[1] = 0;
            a[2] = 0;
        }
        for (src, dst) in [(0, 1), (2, 0), (3, 4), (u64::MAX, 1)] {
            assert!(barrier_stages(src, dst, true).is_err());
            assert!(barrier_stages(src, dst, false).is_err());
        }
        a[0] = 1;
        a[9] = 1;
        assert!(barrier_scope(&a, false).is_err());
    }

    #[test]
    fn raster_arrays_preserve_offsets_precision_and_bounds() {
        let mut a = [0; 10];
        a[0] = 3;
        a[1] = 2;
        let mut data = vec![0; 3]; // No assumed alignment after setBytes.
        for coordinate in [
            0.25f64,
            1.,
            32.,
            48.,
            0.,
            1.,
            32.,
            8.,
            28.,
            24.,
            0.,
            0.999999999,
        ] {
            data.extend(coordinate.to_le_bytes());
        }
        let v = viewports(&data, &a).unwrap();
        assert_eq!(v.len(), 2);
        assert_eq!(v[0].origin_x, 0.25);
        assert_eq!(v[1].zfar, 0.999999999);
        data[3..11].copy_from_slice(&f64::NAN.to_le_bytes());
        assert!(viewports(&data, &a).is_err());
        let mut data = vec![0; 3];
        for word in [0u64, 0, 64, 64, 32, 16, 8, 24] {
            data.extend(word.to_le_bytes());
        }
        let r = scissors(&data, &a).unwrap();
        assert_eq!((r[0].width, r[1].x, r[1].height), (64, 32, 24));
        data[3..11].copy_from_slice(&u64::MAX.to_le_bytes());
        assert!(scissors(&data, &a).is_err());
        assert!(viewports(&data, &a).is_err());
        a[0] = u64::MAX;
        assert!(array_bytes(&data, &a, 8, 65536).is_err());
        a[0] = 0;
        for count in [0, 17, u64::MAX] {
            a[1] = count;
            assert!(array_bytes(&[0; 1024], &a, 32, 16).is_err());
        }
    }

    #[test]
    fn indirect_commands_check_ranges_without_decoding_counts() {
        for (op, field, size, used) in [(38, 1, 12, 5), (39, 2, 16, 3), (40, 5, 20, 6)] {
            let mut a = [0; 10];
            a[field - 1] = 17;
            a[field] = 128 - size;
            if op == 38 {
                a[2..5].copy_from_slice(&[8, 8, 1]);
            } else if op == 40 {
                a[2] = 19;
            }
            assert_eq!(indirect_offset(op, 0, &a, 128).unwrap(), a[field]);
            assert!(indirect_offset(op, 1, &a, 128).is_err());
            assert!(indirect_offset(op, 0, &a, 127).is_err());
            a[used] = 1;
            assert!(indirect_offset(op, 0, &a, 128).is_err());
            a[used] = 0;
            a[field] = u64::MAX - 3;
            assert!(indirect_offset(op, 0, &a, u64::MAX).is_err());
            a[field] = 2;
            assert!(indirect_offset(op, 0, &a, 128).is_err());
            a[field] = 0;
            a[field - 1] = 0;
            assert!(indirect_offset(op, 0, &a, 128).is_err());
        }
        let mut a = [0; 10];
        a[0] = 1;
        a[2..5].copy_from_slice(&[8, 8, 0]);
        assert!(indirect_offset(38, 0, &a, 12).is_err());
        a[4] = 1 << 32;
        assert!(indirect_offset(38, 0, &a, 12).is_err());
    }

    #[test]
    fn fence_commands_validate_encoder_stages_and_unused_fields() {
        let mut a = [0; 10];
        assert!(fence_handle(0, &a, false).is_err());
        a[0] = 7;
        for mask in [0, 1, 2, 3, 4, u64::MAX] {
            a[1] = mask;
            assert_eq!(fence_handle(0, &a, true).is_ok(), (1..=3).contains(&mask));
            assert_eq!(fence_handle(0, &a, false).is_ok(), mask == 0);
        }
        a[1] = 0;
        assert_eq!(fence_handle(0, &a, false).unwrap(), 7);
        assert!(fence_handle(1, &a, false).is_err());
        a[9] = 1;
        assert!(fence_handle(0, &a, false).is_err());
    }

    #[test]
    fn argument_buffer_resource_usage() {
        let mut a = [0; 10];
        a[0] = 42;
        for usage in 1..=7 {
            a[1] = usage;
            for stages in 0..=4 {
                a[2] = stages;
                assert_eq!(resource_usage(0, &a, false).is_ok(), stages == 0);
                assert_eq!(
                    resource_usage(1, &a, true).is_ok(),
                    (1..=3).contains(&stages)
                );
            }
        }
        a[2] = 0;
        for invalid in [0, 8, 1 << 32, u64::MAX] {
            a[1] = invalid;
            assert!(resource_usage(1, &a, false).is_err());
        }
        a[1] = 5;
        assert_eq!(
            resource_usage(1, &a, false).unwrap(),
            rt::ResourceUsage::READ | rt::ResourceUsage::SAMPLE
        );
        assert!(resource_usage(2, &a, false).is_err());
        a[3] = 1;
        assert!(resource_usage(1, &a, false).is_err());
        a[3] = 0;
        a[0] = 0;
        assert!(resource_usage(1, &a, false).is_err());
    }
    #[test]
    fn inline_bounds() {
        assert_eq!(inline(b"abc", 1, 2).unwrap(), b"bc");
        assert!(inline(b"abc", 2, 3).is_err());
        assert!(inline(b"abc", 1, u64::MAX).is_err());
        assert!(float(f32::NAN.to_bits().into()).is_err());
        assert!(load(7).is_err());
        assert!(store(2).is_err());
    }
}
