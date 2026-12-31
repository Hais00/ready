// SPDX-License-Identifier: GPL-3.0-only
//! Exact page deltas for op55 when a guest-mapped buffer lives in private VRAM.
//! The caller owns a single serial renderer. No external shader, address or
//! resource handle is accepted here: all buffers belong to this session.
use crate::{readback::WINDOW, resources::finish, rt, Result};

const PAGE: usize = 4096;
const MAX_MIRRORS: usize = 24;
const MAX_BYTES: u64 = 128 << 20;
const THREADS: u32 = 256;
const FULL: u64 = 0;
const UNCHANGED: u64 = 1;
const SPARSE: u64 = 2;

struct Owned {
    buffer: rt::Buffer,
    block: rt::Block,
}

impl Owned {
    fn new(device: &rt::Device, len: u64, class: rt::MemoryClass) -> Result<Self> {
        let block = device.take_buffer_block(class, len)?;
        if class == rt::MemoryClass::Private && !block.device_local {
            return Err("unavailable device-local mirror".into());
        }
        // Every covered byte is seeded before first use.
        let buffer = device.new_buffer(block.id, 0, len, None)?;
        Ok(Self { buffer, block })
    }
}

struct Kernel {
    state: rt::ComputePipelineState,
    flags: Owned,
}

impl Kernel {
    fn new(device: &rt::Device) -> Result<Self> {
        let library = rt::Library::from_metallib(include_bytes!(concat!(
            env!("OUT_DIR"),
            "/DirtyPages.metallib"
        )))?;
        let function = rt::FunctionDescriptor::new(library.function("ready_dirty_pages")?);
        let desc = rt::ComputePipelineDescriptor::new(rt::StageSource::Function(function));
        let state = device.new_compute_pipeline_state(&desc, |_| Ok(Vec::new()))?;
        if state.max_total_threads_per_threadgroup() < THREADS {
            return Err("unsupported dirty-page group size".into());
        }
        state.finish_pipeline()?;
        let flags = Owned::new(
            device,
            (WINDOW.div_ceil(PAGE) * 4) as u64,
            rt::MemoryClass::Shared,
        )?;
        Ok(Self { state, flags })
    }

    fn record(
        &self,
        queue: &rt::CommandQueue,
        src: &rt::Buffer,
        stage: &rt::Buffer,
        entry: &Entry,
    ) -> Result<rt::CommandBuffer> {
        let pages = entry.length().div_ceil(PAGE);
        let ptr = self
            .flags
            .buffer
            .contents()
            .ok_or("unmapped dirty-page flags")?;
        // SAFETY: this dedicated mapping holds one u32 per page. Previous
        // commands have retired. A flag not written by this dispatch fails
        // validation rather than silently dropping a page.
        unsafe { ptr.as_ptr().write_bytes(0xff, pages * 4) };
        let cb = queue.command_buffer()?;
        let mut compute = cb.compute_command_encoder(rt::DispatchType::Serial)?;
        compute.set_compute_pipeline_state(&self.state)?;
        compute.set_buffer(Some(src), entry.offset, 0)?;
        compute.set_buffer(Some(&entry.mirror.buffer), 0, 1)?;
        compute.set_buffer(Some(stage), 0, 2)?;
        compute.set_buffer(Some(&self.flags.buffer), 0, 3)?;
        compute.set_bytes(&(entry.length() as u32).to_le_bytes(), 4)?;
        compute.dispatch_threadgroups([pages as u32, 1, 1], [THREADS, 1, 1])?;
        compute.end_encoding();
        Ok(cb)
    }

    fn results(&self, length: usize) -> Result<&[u32]> {
        let ptr = self
            .flags
            .buffer
            .contents()
            .ok_or("unmapped dirty-page flags")?;
        // SAFETY: the aligned, initialized flags are visible after finish().
        // The next command cannot be recorded until this reply is consumed.
        Ok(unsafe { std::slice::from_raw_parts(ptr.as_ptr().cast(), length.div_ceil(PAGE)) })
    }
}

struct Entry {
    id: u64,
    offset: u64,
    mirror: Owned,
}
impl Entry {
    fn length(&self) -> usize {
        self.mirror.buffer.length() as usize
    }
}

#[derive(Default)]
pub(crate) struct GpuReadbacks {
    kernel: Option<Kernel>,
    disabled: bool,
    entries: Vec<Entry>,
    packet: Vec<u8>,
}

impl GpuReadbacks {
    // Drop the baseline on release, ordinary/partial readback, or failed upload.
    pub(crate) fn forget(&mut self, id: u64) {
        self.entries.retain(|entry| entry.id != id);
    }

    // Add these copies to the same blit as the CPU upload. An upload may
    // straddle two or more windows. Preserve all GPU writes outside its range.
    pub(crate) fn encode_upload(
        &self,
        id: u64,
        offset: u64,
        len: u64,
        stage: &rt::Buffer,
        stage_offset: u64,
        blit: &mut rt::BlitCommandEncoder,
    ) -> Result<()> {
        let end = offset.checked_add(len).ok_or("invalid upload range")?;
        for entry in self.entries.iter().filter(|e| e.id == id) {
            if let Some((from, to, count)) = overlap(offset, end, entry.offset, entry.length()) {
                let input = stage_offset
                    .checked_add(from)
                    .ok_or("invalid upload source")?;
                blit.copy_from_buffer_to_buffer(stage, input, &entry.mirror.buffer, to, count)?;
            }
        }
        Ok(())
    }

    fn admit(&mut self, device: &rt::Device, len: u64) -> Option<Owned> {
        let used: u64 = self.entries.iter().map(|e| e.mirror.block.len).sum();
        if self.entries.len() >= MAX_MIRRORS || len > MAX_BYTES - used {
            return None;
        }
        self.entries.try_reserve(1).ok()?;
        let mirror = Owned::new(device, len, rt::MemoryClass::Private).ok()?;
        (mirror.block.len <= MAX_BYTES - used).then_some(mirror)
    }

    // Cold and fallback path. The pair of blits establishes an exact mirror
    // from the same GPU bytes returned to the guest. Seed only after success.
    #[allow(clippy::too_many_arguments)]
    fn full<'a>(
        &mut self,
        device: &rt::Device,
        queue: &rt::CommandQueue,
        id: u64,
        src: &rt::Buffer,
        offset: u64,
        len: u64,
        stage: &'a rt::Buffer,
    ) -> Result<(u64, &'a [u8])> {
        let mirror = if self.disabled {
            None
        } else {
            self.admit(device, len)
        };
        let cb = queue.command_buffer()?;
        let mut blit = cb.blit_command_encoder()?;
        blit.copy_from_buffer_to_buffer(src, offset, stage, 0, len)?;
        if let Some(copy) = &mirror {
            blit.copy_from_buffer_to_buffer(src, offset, &copy.buffer, 0, len)?;
        }
        blit.end_encoding();
        finish(cb, device)?;
        let bytes = mapped(stage, len as usize)?;
        if let Some(mirror) = mirror {
            self.entries.push(Entry { id, offset, mirror });
        }
        Ok((FULL, bytes))
    }

    // A caller already checked op55 and allocated a host-mapped staging
    // buffer as in transfer_buffer. The wire consumes the reply synchronously.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn read<'a>(
        &'a mut self,
        device: &rt::Device,
        queue: &rt::CommandQueue,
        id: u64,
        src: &rt::Buffer,
        offset: u64,
        length: u64,
        stage: &'a rt::Buffer,
    ) -> Result<(u64, &'a [u8])> {
        if id == 0
            || !offset.is_multiple_of(WINDOW as u64)
            || length == 0
            || offset >= src.length()
            || length != (src.length() - offset).min(WINDOW as u64)
            || stage.length() < length
            || stage.contents().is_none()
        {
            return Err("invalid device readback window".into());
        }
        let Some(index) = self
            .entries
            .iter()
            .position(|e| e.id == id && e.offset == offset)
        else {
            return self.full(device, queue, id, src, offset, length, stage);
        };
        // Until returned to the cache this entry is invalid. No device,
        // submission, or malformed-result failure can reuse a stale mirror.
        let entry = self.entries.swap_remove(index);
        let n = length as usize;
        self.packet.clear();
        if entry.length() != n || self.packet.try_reserve_exact(n).is_err() {
            drop(entry);
            return self.full(device, queue, id, src, offset, length, stage);
        }
        let recorded = (|| {
            if self.kernel.is_none() {
                self.kernel = Some(Kernel::new(device)?);
            }
            self.kernel
                .as_ref()
                .unwrap()
                .record(queue, src, stage, &entry)
        })();
        let cb = match recorded {
            Ok(commands) => commands,
            Err(error) if device.loss().is_some() => return Err(error),
            Err(_) => {
                // A missing feature before submit can fall back to normal
                // readbacks. Never retry a submission after a GPU failure.
                drop(entry);
                self.disabled = true;
                self.kernel = None;
                self.entries.clear();
                return self.full(device, queue, id, src, offset, length, stage);
            }
        };
        finish(cb, device)?;
        let flags = self.kernel.as_ref().unwrap().results(n)?;
        let reply = pack(&mut self.packet, flags, mapped(stage, n)?)?;
        self.entries.push(entry);
        Ok(reply)
    }
}

// Read only from the same initialized Shared staging buffer as transfer_buffer.
// Its mapping remains live, exclusive to this synchronous renderer, until the
// write of the returned bytes has finished.
fn mapped(stage: &rt::Buffer, len: usize) -> Result<&[u8]> {
    let ptr = stage.contents().ok_or("missing staging mapping")?;
    // SAFETY: read() checked the extent, finish() retired all accesses, and
    // Ready zero-initializes staging on creation even for unmodified pages.
    Ok(unsafe { std::slice::from_raw_parts(ptr.as_ptr(), len) })
}

fn overlap(start: u64, end: u64, at: u64, length: usize) -> Option<(u64, u64, u64)> {
    let lo = start.max(at);
    let hi = end.min(at + length as u64);
    (lo < hi).then(|| (lo - start, lo - at, hi - lo))
}

// Only marked pages are current in stage, except for the tiny-tail rule
// shared with DirtyPages.metal. Never return unmarked reuse bytes.
fn pack<'a>(packet: &'a mut Vec<u8>, flags: &[u32], stage: &'a [u8]) -> Result<(u64, &'a [u8])> {
    let n = stage.len();
    if n == 0 || n > WINDOW || flags.len() != n.div_ceil(PAGE) {
        return Err("invalid dirty-page count".into());
    }
    let header = flags.len().div_ceil(8);
    let mut dirty = 0;
    for (i, &flag) in flags.iter().enumerate() {
        match flag {
            0 => (),
            1 => dirty += (n - i * PAGE).min(PAGE),
            _ => return Err("unfinished dirty-page comparison".into()),
        }
    }
    if dirty == 0 {
        return Ok((UNCHANGED, &[]));
    }
    if dirty + header >= n {
        // A missing full page would be larger than any window bitmap.
        // The shader always stages a final partial page <= header bytes.
        return Ok((FULL, stage));
    }
    packet.clear();
    packet.resize(header, 0);
    for (page, &flag) in flags.iter().enumerate() {
        if flag == 0 {
            continue;
        }
        packet[page / 8] |= 1 << (page % 8);
        let start = page * PAGE;
        packet.extend_from_slice(&stage[start..(start + PAGE).min(n)]);
    }
    Ok((SPARSE, packet))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn upload_copies_only_overlapping_bytes() {
        let w = WINDOW as u64;
        assert_eq!(overlap(w - 3, w + 15, 0, WINDOW), Some((0, w - 3, 3)));
        assert_eq!(overlap(w - 3, w + 15, w, 9), Some((3, 0, 9)));
        assert_eq!(overlap(w, w + 15, 0, WINDOW), None);
        assert_eq!(overlap(w - 15, w, w, 9), None);
        assert_eq!(overlap(w + 2, w + 7, w, 9), Some((0, 2, 5)));
    }

    #[test]
    fn bad_or_incomplete_flags_are_not_publishable() {
        let mut packet = vec![];
        let stage = [1; PAGE + 1];
        assert!(pack(&mut packet, &[1, u32::MAX], &stage).is_err());
        assert!(pack(&mut packet, &[1], &stage).is_err());
        assert!(pack(&mut packet, &[0, 2], &stage).is_err());
    }

    #[test]
    fn sparse_and_dense_replies_match_cpu_reference_with_reused_staging() {
        use crate::readback::Readbacks;
        let mut packet = Vec::new();
        // Nine pages cross a bitmap byte. The first two tails make a full
        // reply even if only that final page was clean. Test every mask.
        for tail in [1, 2, 3, 15, 16, 17, PAGE] {
            let n = 8 * PAGE + tail;
            for bits in 0u32..512 {
                let mut expected = Readbacks::default();
                let mut current = vec![0u8; n];
                assert_eq!(expected.read(1, 0, &current).0, FULL);
                let mut flags = [0; 9];
                let mut stage = vec![0x5a; n];
                for (i, page) in current.chunks_mut(PAGE).enumerate() {
                    flags[i] = (bits >> i) & 1;
                    if flags[i] != 0 {
                        *page.last_mut().unwrap() = 0xff;
                    }
                    if flags[i] != 0 || page.len() <= n.div_ceil(32768) {
                        stage[i * PAGE..i * PAGE + page.len()].copy_from_slice(page);
                    }
                }
                let actual = pack(&mut packet, &flags, &stage).unwrap();
                assert_eq!(
                    actual,
                    expected.read(1, 0, &current),
                    "tail={tail} bits={bits}"
                );
            }
        }
    }
}
