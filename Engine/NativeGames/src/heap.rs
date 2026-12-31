// SPDX-License-Identifier: GPL-3.0-only
//! Placement heaps occupy one runtime block. Large automatic heaps may
//! use several, each resource wholly contained in one. Only the free
//! intervals and live placements are tracked on the host.
//!
//! The device can ask more bytes for a texture than the Mac an application
//! sized its heap on. A full private automatic heap therefore takes further
//! blocks, up to half its size (measured ratios reach 1.5), while the card
//! has room. It keeps them until it ends.
//!
//! A resource of a private automatic heap can return its reservation before
//! it is released (makeAliasable). It keeps its object and its place in the
//! block, later resources may overlap it, and the order of their GPU work is
//! the application's. Nothing may initialize bytes it can still be using.
use super::{rt, vk, Result};
use std::cell::Cell;
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::time::{Duration, Instant};

pub(crate) fn buffer_storage(options: u64) -> Result<u64> {
    // MTLResourceOptions: cache mode 0/1, storage 0/1/2, tracking 0/1/2.
    let mode = (options >> 4) & 15;
    if options & !0x3f1 != 0 || mode > 2 || options >> 8 == 3 {
        return Err("unsupported Metal heap buffer options".into());
    }
    Ok(mode)
}

pub(crate) fn texture_args(payload: &[u8]) -> Result<[u64; 8]> {
    if payload.len() != 64 {
        return Err("invalid heap texture descriptor".into());
    }
    Ok(std::array::from_fn(|i| {
        crate::wire::u64le(&payload[i * 8..])
    }))
}

// A further block starts at an offset that says which it is and how long:
// (index + 1) << 48 | (length >> 16) << 32. Offsets below are the heap's own.
// The client reads the same rule (RNVHeapExtension).
const EXTENSION: u64 = 1 << 48;
const LONGEST_EXTENSION: u64 = 0xffff << 16;
// Large enough for many textures, small enough not to strand much video memory.
const EXTENSION_STEP: u64 = 256 << 20;

/// What further blocks a heap may take: none while `bound` is zero.
#[derive(Clone, Copy)]
struct Growth {
    bound: u64,
    longest: u64,
    granule: u64,
}

#[derive(Clone, Copy, Debug)]
pub(crate) struct Placement {
    heap: u64,
    pub offset: u64, // Metal offset across the entire heap
    pub local: u64,  // byte offset in the one backing block
    pub size: u64,
    // A live alias retains its object and block, not a second reservation.
    returned: bool,
    // The free interval containing this reservation.
    start: u64,
    end: u64,
}

struct Layout {
    size: u64,
    span: u64,
    used: u64,
    live: usize,
    automatic: bool,
    free: BTreeMap<u64, u64>, // half-open start -> end
    // The same intervals by (length, start), for best fit.
    sizes: BTreeSet<(u64, u64)>,
    // Each live returned resource still occupies these bytes for operations
    // that can access memory immediately. Several generations may cover the
    // same interval; releasing one cannot unprotect the others.
    returned: BTreeMap<(u64, u64), usize>,
    growth: Growth,
    extended: u64,
    extensions: u64,
}

impl Layout {
    fn new(size: u64, kind: u64, limit: u64) -> Result<Self> {
        if size == 0 || kind > 1 || limit == 0 {
            return Err("invalid Metal heap size or type".into());
        }
        let span = if size <= limit {
            size
        } else if kind == 0 {
            // Powers of two preserve the required alignment in both the
            // logical heap and the selected block. No resource can straddle.
            1u64 << limit.ilog2()
        } else {
            return Err("placement heap exceeds device block limit".into());
        };
        let count = size.div_ceil(span);
        if count > 1024 {
            return Err("too many backing blocks for one Metal heap".into());
        }
        let mut layout = Self {
            size,
            span,
            used: 0,
            live: 0,
            automatic: kind == 0,
            free: BTreeMap::new(),
            sizes: BTreeSet::new(),
            returned: BTreeMap::new(),
            growth: Growth {
                bound: 0,
                longest: 0,
                granule: 1,
            },
            extended: 0,
            extensions: 0,
        };
        for start in (0..count).map(|i| span * i) {
            layout.add_free(start, start.saturating_add(span).min(size));
        }
        Ok(layout)
    }

    /// The bytes of the one block that holds `offset`.
    fn segment(&self, offset: u64) -> (u64, u64) {
        if offset >= EXTENSION {
            let start = offset >> 32 << 32;
            (start, start + (((offset >> 32) & 0xffff) << 16))
        } else {
            let start = offset - offset % self.span;
            (start, start.saturating_add(self.span).min(self.size))
        }
    }

    /// The longest block the heap may still take with `available` bytes free.
    fn room(&self, available: u64) -> u64 {
        let Growth {
            bound,
            longest,
            granule,
        } = self.growth;
        let room = (bound - self.extended).min(longest).min(available);
        room - room % granule
    }

    /// The length of the block to take for a resource of `need` bytes.
    fn extension(&self, need: u64, available: u64) -> Option<u64> {
        let room = self.room(available);
        let need = need.checked_next_multiple_of(self.growth.granule)?;
        (need <= room).then(|| room.min(EXTENSION_STEP.max(need)))
    }

    // `len` comes from extension(): a multiple of 64 KiB within its limits.
    fn extend(&mut self, len: u64) {
        self.extensions += 1;
        let start = self.extensions * EXTENSION | (len >> 16) << 32;
        self.add_free(start, start + len);
        self.extended += len;
    }

    fn add_free(&mut self, start: u64, end: u64) {
        self.free.insert(start, end);
        self.sizes.insert((end - start, start));
    }

    fn take_free(&mut self, start: u64) -> Option<u64> {
        let end = self.free.remove(&start)?;
        self.sizes.remove(&(end - start, start));
        Some(end)
    }

    fn stats(&self, minimum: u64) -> Result<[u64; 2]> {
        let align = minimum.max(1);
        if !align.is_power_of_two() {
            return Err("invalid Metal heap alignment".into());
        }
        // An application may subtract this from the size it asked for.
        Ok([self.used.min(self.size), self.largest(align)])
    }

    // Alignment takes less than `align` from an interval, so the walk ends
    // at the first one too short to beat the best.
    fn largest(&self, align: u64) -> u64 {
        let mut best = 0;
        for &(length, start) in self.sizes.iter().rev() {
            if length <= best {
                break;
            }
            if let Some(at) = start.checked_next_multiple_of(align) {
                best = best.max((start + length).saturating_sub(at));
            }
        }
        best
    }

    fn check(&self, requested: u64, fit: rt::SizeAndAlign) -> Result<()> {
        if self.automatic != (requested == u64::MAX)
            || !fit.align.is_power_of_two()
            || fit.size == 0
        {
            return Err("invalid Metal heap placement mode or layout".into());
        }
        Ok(())
    }

    fn plan(&self, heap: u64, requested: u64, fit: rt::SizeAndAlign) -> Result<Placement> {
        self.check(requested, fit)?;
        let place = |start: u64, end: u64, offset: u64| {
            (offset.is_multiple_of(fit.align) && offset.checked_add(fit.size)? <= end).then_some(
                Placement {
                    heap,
                    offset,
                    local: offset - self.segment(offset).0,
                    size: fit.size,
                    returned: false,
                    start,
                    end,
                },
            )
        };
        let found = if self.automatic {
            // Best fit keeps the large intervals whole. Only an interval
            // less than one alignment longer than the request can fail to
            // hold it: try a few of those, then the first that cannot fail,
            // and the rest of them only if there is none.
            let shortest = (fit.size, 0);
            let sure = (fit.size.saturating_add(fit.align - 1), 0);
            let tight = || self.sizes.range(shortest..sure);
            tight()
                .take(8)
                .chain(self.sizes.range(sure..).take(1))
                .chain(tight().skip(8))
                .find_map(|&(length, start)| {
                    let at = start.checked_next_multiple_of(fit.align)?;
                    place(start, start + length, at)
                })
        } else {
            self.free
                .range(..=requested)
                .next_back()
                .and_then(|(&start, &end)| place(start, end, requested))
        };
        found.ok_or_else(|| "heap range occupied, unaligned or too small".into())
    }

    fn overlaps_returned(&self, p: Placement) -> bool {
        self.returned
            .range(..(p.offset + p.size, 0))
            .any(|(&(_, end), _)| end > p.offset)
    }

    fn commit(&mut self, p: Placement) {
        self.take_free(p.start);
        if p.start < p.offset {
            self.add_free(p.start, p.offset);
        }
        let next = p.offset + p.size;
        if next < p.end {
            self.add_free(next, p.end);
        }
        self.used += p.size;
        self.live += 1;
    }

    fn return_reservation(&mut self, p: &mut Placement) -> Result<()> {
        if !self.automatic || p.returned {
            return Err("invalid or duplicate heap alias".into());
        }
        *self
            .returned
            .entry((p.offset, p.offset + p.size))
            .or_default() += 1;
        self.free_range(*p);
        p.returned = true;
        Ok(())
    }

    fn release(&mut self, p: Placement) {
        self.live -= 1;
        if p.returned {
            let key = (p.offset, p.offset + p.size);
            let count = self.returned.get_mut(&key).expect("live alias guard");
            *count -= 1;
            if *count == 0 {
                self.returned.remove(&key);
            }
        } else {
            self.free_range(p);
        }
    }

    fn free_range(&mut self, p: Placement) {
        let (first, last) = self.segment(p.offset);
        let mut start = p.offset;
        let next = start + p.size;
        // A seam remains a seam even if both neighboring blocks are free.
        let end = if next == last {
            next
        } else {
            self.take_free(next).unwrap_or(next)
        };
        if let Some((&previous, &until)) = self.free.range(..start).next_back() {
            if until == start && start != first {
                self.take_free(previous);
                start = previous;
            }
        }
        self.add_free(start, end);
        self.used -= p.size;
    }
}

pub(crate) struct Heap {
    blocks: Vec<rt::Block>,
    pub charge: u64,
    storage: u64,
    retired: bool,
    layout: Layout,
    /// VK_EXT_memory_budget, asked for by heaps that may grow.
    budgeted: bool,
    /// When a refused allocation was last reported.
    reported: Cell<Option<Instant>>,
}

impl Heap {
    pub fn new(
        device: &rt::Device,
        size: u64,
        storage: u64,
        kind: u64,
        budget: u64,
        max_buffer: u64,
    ) -> Result<Self> {
        let class = match storage {
            // The guest synchronizes the Managed CPU copy explicitly.
            0 | 1 => rt::MemoryClass::Shared,
            2 => rt::MemoryClass::Private,
            _ => return Err("unsupported Metal heap storage".into()),
        };
        // Same ceiling as Device::take_block: a block is both one allocation
        // and a buffer. No physical backing is deferred to first use.
        let raw = device.raw();
        let mut v11 = vk::PhysicalDeviceVulkan11Properties::default();
        let mut v13 = vk::PhysicalDeviceVulkan13Properties::default();
        let mut props = vk::PhysicalDeviceProperties2::default()
            .push_next(&mut v11)
            .push_next(&mut v13);
        // SAFETY: this is the runtime's live instance and selected physical device.
        unsafe {
            raw.instance
                .get_physical_device_properties2(raw.physical_device, &mut props)
        };
        let granule = props
            .properties
            .limits
            .buffer_image_granularity
            .max(64 << 10);
        let limit = v11.max_memory_allocation_size.min(v13.max_buffer_size);
        let cap = if kind == 0 {
            limit.min(max_buffer)
        } else {
            limit
        };
        if !granule.is_power_of_two()
            || size
                .checked_next_multiple_of(granule)
                .is_none_or(|n| n > budget)
        {
            return Err("Metal heap exceeds session memory limit".into());
        }
        let mut layout = Layout::new(size, kind, cap - cap % granule)?;
        let mut budgeted = false;
        if kind == 0 && storage == 2 {
            layout.growth = Growth {
                bound: size / 2,
                longest: cap.min(LONGEST_EXTENSION),
                granule,
            };
            // SAFETY: as above. A physical device query needs the extension
            // supported, not enabled.
            budgeted = unsafe {
                raw.instance
                    .enumerate_device_extension_properties(raw.physical_device)
            }?
            .iter()
            .any(|e| e.extension_name_as_c_str() == Ok(vk::EXT_MEMORY_BUDGET_NAME));
        }
        let mut blocks = Vec::with_capacity(layout.free.len());
        let mut charge = 0u64;
        if layout.free.len() > 1 {
            eprintln!("READY_NATIVE_METAL heap bytes={size} block={} blocks={} maxAllocation={} maxBuffer={}",
                    layout.span, layout.free.len(), v11.max_memory_allocation_size, v13.max_buffer_size);
        }
        for (&start, &end) in &layout.free {
            let block = device.take_block(class, end - start)?;
            charge = charge
                .checked_add(block.len)
                .filter(|n| *n <= budget)
                .ok_or("Metal heap exceeds session memory limit")?;
            blocks.push(block);
        }
        Ok(Self {
            blocks,
            charge,
            storage,
            retired: false,
            layout,
            budgeted,
            reported: Cell::new(None),
        })
    }

    pub fn blocks(&self) -> impl Iterator<Item = rt::BlockId> + '_ {
        self.blocks.iter().map(|b| b.id)
    }

    pub fn block(&self, p: Placement) -> &rt::Block {
        let index = match p.offset / EXTENSION {
            0 => p.offset / self.layout.span,
            n => self.layout.size.div_ceil(self.layout.span) + n - 1,
        };
        &self.blocks[index as usize]
    }

    pub fn range(&self, p: Placement) -> rt::HeapRange {
        let (start, end) = self.layout.segment(p.offset);
        rt::HeapRange {
            block: self.block(p).id,
            offset: 0,
            len: end - start,
        }
    }

    // Device memory a further block may use. An eighth of the card stays
    // free for render targets and the driver.
    fn free_local(&self, device: &rt::Device, live: u64) -> u64 {
        let raw = device.raw();
        let mut budget = vk::PhysicalDeviceMemoryBudgetPropertiesEXT::default();
        let mut query = vk::PhysicalDeviceMemoryProperties2::default();
        if self.budgeted {
            query = query.push_next(&mut budget);
        }
        // SAFETY: the runtime's live instance and selected physical device.
        unsafe {
            raw.instance
                .get_physical_device_memory_properties2(raw.physical_device, &mut query)
        };
        let memory = query.memory_properties;
        let kind = device.memory_types().private as usize;
        let heap = memory.memory_types[kind].heap_index as usize;
        let size = memory.memory_heaps[heap].size;
        let free = if self.budgeted {
            budget.heap_budget[heap].saturating_sub(budget.heap_usage[heap])
        } else {
            size.saturating_sub(live)
        };
        free.saturating_sub(size / 8)
    }

    // `live` is what the session has charged, of at most `limit`.
    fn extend(&mut self, device: &rt::Device, need: u64, live: &mut u64, limit: u64) {
        // The device is asked only when the heap's own bound leaves room.
        if self.layout.extension(need, u64::MAX).is_none() {
            return;
        }
        let available = self.free_local(device, *live).min(limit - *live);
        let Some(len) = self.layout.extension(need, available) else {
            return;
        };
        let Ok(block) = device.take_block(rt::MemoryClass::Private, len) else {
            return;
        };
        // Spilled to system memory: a refusal is better than that speed.
        if !block.device_local || block.len > limit - *live {
            return;
        }
        self.layout.extend(len);
        self.charge += block.len;
        *live += block.len;
        self.blocks.push(block);
        eprintln!(
            "READY_NATIVE_METAL heap extended bytes={len} extended={} capacity={}",
            self.layout.extended, self.layout.size
        );
    }

    /// A hole that holds the resource, or None.
    pub fn fit(
        &self,
        id: u64,
        mode: u64,
        offset: u64,
        fit: rt::SizeAndAlign,
    ) -> Result<Option<Placement>> {
        if mode != self.storage {
            return Err("resource and heap storage modes differ".into());
        }
        self.layout.check(offset, fit)?;
        Ok(self.layout.plan(id, offset, fit).ok())
    }

    /// After `fit` found no hole: a further block. `inflight` is the number of
    /// submissions not yet completed, reported with a refusal.
    #[allow(clippy::too_many_arguments)]
    pub fn grow(
        &mut self,
        device: &rt::Device,
        id: u64,
        offset: u64,
        fit: rt::SizeAndAlign,
        texture: bool,
        inflight: u64,
        live: &mut u64,
        limit: u64,
    ) -> Result<Placement> {
        self.extend(device, fit.size, live, limit);
        self.layout
            .plan(id, offset, fit)
            .inspect_err(|_| self.refused(fit, texture, inflight))
    }

    // Tells exhaustion from fragmentation from reservations that releases,
    // still waiting for the GPU, have not given back.
    fn refused(&self, fit: rt::SizeAndAlign, texture: bool, inflight: u64) {
        let layout = &self.layout;
        let largest = layout.largest(fit.align);
        let at = crate::profile::now();
        crate::profile::record(39, at, at, fit.size, layout.used, largest, inflight);
        let recent = |at: Instant| at.elapsed() < Duration::from_secs(1);
        if self.reported.get().is_some_and(recent) {
            return;
        }
        self.reported.set(Some(Instant::now()));
        eprintln!(
            "READY_NATIVE_METAL heap full kind={} size={} align={} used={} capacity={} extended={} largest={largest} holes={} live={} returned={} inflight={inflight}",
            if texture { "texture" } else { "buffer" },
            fit.size,
            fit.align,
            layout.used,
            layout.size,
            layout.extended,
            layout.free.len(),
            layout.live,
            layout.returned.values().sum::<usize>(),
        );
    }

    /// Whether the placement covers bytes that a returned resource may still
    /// be using: they must not be initialized.
    pub fn overlaps_returned(&self, p: Placement) -> bool {
        self.layout.overlaps_returned(p)
    }

    pub fn stats(&self, align: u64) -> Result<[u64; 2]> {
        self.layout.stats(align)
    }

    /// As stats(), counting in the further block the heap could take now.
    pub fn available(
        &self,
        device: &rt::Device,
        align: u64,
        live: u64,
        limit: u64,
    ) -> Result<[u64; 2]> {
        let [used, largest] = self.layout.stats(align)?;
        let mut room = self.layout.room(u64::MAX);
        if room > largest {
            room = self
                .layout
                .room(self.free_local(device, live).min(limit - live));
        }
        Ok([used, largest.max(room)])
    }
}

#[derive(Default)]
pub(crate) struct Heaps {
    objects: HashMap<u64, Heap>,
    placements: HashMap<u64, Placement>,
}

impl Heaps {
    pub fn insert(&mut self, id: u64, heap: Heap) {
        self.objects.insert(id, heap);
    }

    pub fn get(&self, id: u64) -> Result<&Heap> {
        self.objects
            .get(&id)
            .filter(|h| !h.retired)
            .ok_or_else(|| "unknown Metal heap".into())
    }

    pub fn get_mut(&mut self, id: u64) -> Result<&mut Heap> {
        self.objects
            .get_mut(&id)
            .filter(|h| !h.retired)
            .ok_or_else(|| "unknown Metal heap".into())
    }

    pub fn commit(&mut self, id: u64, placement: Placement) {
        self.objects
            .get_mut(&placement.heap)
            .unwrap()
            .layout
            .commit(placement);
        self.placements.insert(id, placement);
    }

    // The dispatcher has already checked that this is a live buffer or image.
    // The runtime keeps it bound to its bytes of the block and orders hazards
    // through that heap's ID. No object is rebound.
    pub fn alias(&mut self, id: u64, resource: u64) -> Result<()> {
        let p = self
            .placements
            .get_mut(&resource)
            .filter(|p| p.heap == id)
            .ok_or("resource does not belong to this heap")?;
        let heap = self
            .objects
            .get_mut(&id)
            .filter(|h| !h.retired && h.storage == 2)
            .ok_or("alias requires a live private heap")?;
        heap.layout.return_reservation(p)
    }

    pub fn cpu_blocked(&self, id: u64) -> bool {
        self.placements
            .get(&id)
            .is_some_and(|p| p.returned || self.objects[&p.heap].overlaps_returned(*p))
    }

    // Called after dropping the raw resource, once no command buffer of the
    // client still uses it. Returns precisely the charge that ended and, with
    // the last resource of a heap, the heap itself: its blocks go when the
    // caller drops it.
    pub fn retire(&mut self, id: u64, charge: u64) -> (u64, Option<Heap>) {
        if let Some(heap) = self.objects.get_mut(&id) {
            heap.retired = true;
            if heap.layout.live != 0 {
                return (0, None);
            }
            // Its own count includes the blocks taken since its creation.
            let bytes = heap.charge;
            return (bytes, self.objects.remove(&id));
        } else if let Some(p) = self.placements.remove(&id) {
            let heap = self.objects.get_mut(&p.heap).unwrap();
            heap.layout.release(p);
            if heap.retired && heap.layout.live == 0 {
                let bytes = heap.charge;
                return (bytes + charge, self.objects.remove(&p.heap));
            }
        }
        (charge, None)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    const AUTO: u64 = u64::MAX;

    fn fit(size: u64, align: u64) -> rt::SizeAndAlign {
        rt::SizeAndAlign { size, align }
    }

    #[test]
    fn heap_automatic_layout_coalesces_holes() {
        let mut layout = Layout::new(2048, 0, 2048).unwrap();
        assert_eq!(layout.stats(0).unwrap(), [0, 2048]);
        let first = layout.plan(1, AUTO, fit(1, 256)).unwrap();
        assert_eq!(first.offset, 0);
        // A failed device creation does not consume any space.
        assert_eq!(layout.stats(1).unwrap(), [0, 2048]);
        layout.commit(first);
        assert_eq!(layout.stats(256).unwrap(), [1, 1792]);
        let second = layout.plan(1, AUTO, fit(513, 256)).unwrap();
        assert_eq!(second.offset, 256);
        layout.commit(second);
        let third = layout.plan(1, AUTO, fit(255, 1)).unwrap();
        assert_eq!(third.offset, 1);
        layout.commit(third);
        assert_eq!(layout.stats(512).unwrap(), [769, 1024]);
        layout.release(first);
        layout.release(second);
        assert_eq!(layout.stats(256).unwrap(), [255, 1792]);
        layout.release(third);
        assert_eq!(layout.stats(256).unwrap(), [0, 2048]);
        assert!(layout.plan(1, 0, fit(1, 1)).is_err());
    }

    #[test]
    fn heap_placement_refuses_overlap_and_overflow() {
        let mut layout = Layout::new(1024, 1, 1024).unwrap();
        let data = layout.plan(2, 256, fit(512, 256)).unwrap();
        layout.commit(data);
        for (start, size) in [
            (0, 257),
            (256, 1),
            (512, 256),
            (768, 257),
            (1, 1),
            (AUTO, 1),
            (AUTO - 255, 256),
        ] {
            assert!(layout.plan(2, start, fit(size, 256)).is_err());
        }
        assert_eq!(layout.stats(256).unwrap(), [512, 256]);
        assert!(layout.stats(3).is_err());
        assert!(layout.plan(2, 0, fit(0, 1)).is_err());
        assert!(layout.plan(2, 0, fit(1, 0)).is_err());
        layout.release(data);
        let whole = layout.plan(2, 0, fit(1024, 256)).unwrap();
        layout.commit(whole);
        assert_eq!(layout.stats(1).unwrap(), [1024, 0]);
        assert!(Layout::new(0, 0, 1024).is_err());
        assert!(Layout::new(1, 2, 1024).is_err());
    }

    #[test]
    fn heap_three_gib_uses_whole_blocks_and_preserves_boundaries() {
        const GIB: u64 = 1 << 30;
        let mut layout = Layout::new(3 * GIB, 0, GIB).unwrap();
        assert_eq!(layout.stats(256).unwrap(), [0, GIB]);
        assert!(layout.plan(4, AUTO, fit(GIB + 1, 256)).is_err());
        let mut live = vec![];
        for i in 0..3 {
            let p = layout.plan(4, AUTO, fit(GIB, 256)).unwrap();
            assert_eq!(p.offset, i * GIB);
            assert_eq!(p.local, 0);
            layout.commit(p);
            live.push(p);
        }
        assert_eq!(layout.stats(1).unwrap(), [3 * GIB, 0]);
        for i in [1, 0, 2] {
            layout.release(live[i]);
        }
        assert_eq!(layout.stats(1).unwrap(), [0, GIB]);
        assert_eq!(layout.free.len(), 3);
        assert!(Layout::new(3 * GIB, 1, GIB).is_err());
        assert_eq!(Layout::new(3 * GIB, 1, 4 * GIB).unwrap().free.len(), 1);
    }

    #[test]
    fn heap_tail_respects_logical_size_and_alignment() {
        let mut layout = Layout::new(2401, 0, 1024).unwrap();
        let mut live = vec![];
        for (size, expected, local) in [
            (799, 0, 0),
            (512, 1024, 0),
            (257, 2048, 0),
            (353, 1536, 512),
        ] {
            let p = layout.plan(4, AUTO, fit(size, 256)).unwrap();
            assert_eq!((p.offset, p.local), (expected, local));
            assert!(p.local + p.size <= 1024);
            layout.commit(p);
            live.push(p);
        }
        assert_eq!(layout.stats(256).unwrap(), [1921, 0]);
        for i in [2, 0, 3, 1] {
            layout.release(live[i]);
        }
        assert_eq!(layout.stats(1).unwrap(), [0, 1024]);
        assert_eq!(layout.free.get(&2048), Some(&2401));
    }

    #[test]
    fn heap_alias_returns_the_range_only_once_and_preserves_charge() {
        for old_first in [true, false] {
            let mut heap = Layout::new(4096, 0, 4096).unwrap();
            let mut image = heap.plan(1, AUTO, fit(4096, 256)).unwrap();
            heap.commit(image);
            heap.return_reservation(&mut image).unwrap();
            assert!(heap.return_reservation(&mut image).is_err());
            assert_eq!(heap.stats(1).unwrap(), [0, 4096]);
            assert_eq!(heap.live, 1);
            let fresh = heap.plan(1, AUTO, fit(4096, 256)).unwrap();
            heap.commit(fresh);
            assert_eq!(heap.live, 2);
            if old_first {
                heap.release(image);
                assert_eq!(heap.stats(1).unwrap(), [4096, 0]);
                assert!(heap.plan(1, AUTO, fit(1, 1)).is_err());
                heap.release(fresh);
            } else {
                heap.release(fresh);
                assert_eq!(heap.live, 1);
                assert_eq!(heap.stats(1).unwrap(), [0, 4096]);
                heap.release(image);
            }
            assert_eq!(heap.live, 0);
            assert_eq!(heap.stats(1).unwrap(), [0, 4096]);
        }
        let mut placed = Layout::new(4096, 1, 4096).unwrap();
        let mut p = placed.plan(3, 0, fit(4096, 256)).unwrap();
        placed.commit(p);
        assert!(placed.return_reservation(&mut p).is_err());
        assert_eq!(placed.stats(1).unwrap(), [4096, 0]);
    }

    #[test]
    fn heap_returned_resources_guard_their_bytes_until_every_generation_ends() {
        let mut heap = Layout::new(8192, 0, 8192).unwrap();
        let mut old = heap.plan(1, AUTO, fit(4096, 256)).unwrap();
        heap.commit(old);
        assert!(!heap.overlaps_returned(old));
        heap.return_reservation(&mut old).unwrap();
        let mut next = heap.plan(1, AUTO, fit(8192, 256)).unwrap();
        assert!(heap.overlaps_returned(next));
        heap.commit(next);
        heap.return_reservation(&mut next).unwrap();
        let small = heap.plan(1, AUTO, fit(1024, 256)).unwrap();
        let tail = Placement {
            offset: 4096,
            ..small
        };
        heap.commit(small);
        heap.release(old);
        assert!(heap.overlaps_returned(small));
        assert!(heap.overlaps_returned(tail));
        heap.release(next);
        assert!(!heap.overlaps_returned(small));
        assert!(!heap.overlaps_returned(tail));
        heap.release(small);
        assert_eq!(heap.live, 0);
        assert_eq!(heap.stats(1).unwrap(), [0, 8192]);
    }

    #[test]
    fn heap_best_fit_keeps_large_holes_and_passes_misaligned_ones() {
        let mut heap = Layout::new(1 << 20, 0, 1 << 20).unwrap();
        // Holes of 300 bytes at odd multiples of 256, longer than the eight
        // tried first, none of which holds 300 bytes at 512.
        let mut live = vec![];
        for i in 0..24 {
            let p = heap
                .plan(1, AUTO, fit(if i % 2 == 0 { 256 } else { 300 }, 256))
                .unwrap();
            heap.commit(p);
            live.push(p);
        }
        for p in live.iter().skip(1).step_by(2) {
            heap.release(*p);
        }
        let holes: Vec<_> = heap.free.iter().map(|(&a, &b)| (a, b - a)).collect();
        assert!(holes.iter().filter(|h| h.1 < 1024).count() > 8);
        let tight = heap.plan(1, AUTO, fit(300, 256)).unwrap();
        assert!(tight.end - tight.start < 1024);
        let aligned = heap.plan(1, AUTO, fit(300, 4096)).unwrap();
        assert!(aligned.offset.is_multiple_of(4096));
    }

    fn growing(size: u64, span: u64, longest: u64) -> Layout {
        let mut layout = Layout::new(size, 0, span).unwrap();
        layout.growth = Growth {
            bound: size / 2,
            longest,
            granule: 64 << 10,
        };
        layout
    }

    #[test]
    fn heap_extension_respects_bound_room_and_granule() {
        const MIB: u64 = 1 << 20;
        let mut layout = growing(3072 * MIB, 1024 * MIB, 1024 * MIB);
        // A moderate step, longer for a resource that needs it.
        assert_eq!(layout.extension(1, u64::MAX), Some(EXTENSION_STEP));
        assert_eq!(
            layout.extension(300 * MIB + 1, u64::MAX),
            Some(300 * MIB + (64 << 10))
        );
        assert_eq!(layout.extension(1024 * MIB + 1, u64::MAX), None);
        // What the device has free shortens the block, then refuses it.
        assert_eq!(layout.extension(MIB, 7 * MIB + 5), Some(7 * MIB));
        assert_eq!(layout.extension(8 * MIB, 7 * MIB), None);
        assert_eq!(layout.extension(1, 0), None);
        for _ in 0..6 {
            layout.extend(EXTENSION_STEP);
        }
        assert_eq!(layout.extended, 1536 * MIB);
        assert_eq!(
            (layout.room(u64::MAX), layout.extension(1, u64::MAX)),
            (0, None)
        );
        // A heap that may not grow, as a placement or shared one.
        assert_eq!(
            Layout::new(MIB, 1, MIB).unwrap().extension(1, u64::MAX),
            None
        );
        // Blocks neither join each other nor the heap's own bytes.
        assert_eq!(layout.free.len(), 9);
        for (&start, &end) in &layout.free {
            assert_eq!(layout.segment(start), (start, end));
            assert_eq!(layout.segment(end - 1), (start, end));
        }
    }

    // The same model as below, by intervals, across further blocks.
    #[test]
    fn heap_random_extensions_keep_blocks_and_bounds() {
        const UNIT: u64 = 16 << 10;
        let mut blocks_taken = 0;
        for seed in 0..48u64 {
            let mut state = seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) | 1;
            let mut random = |limit: u64| {
                state ^= state << 13;
                state ^= state >> 7;
                state ^= state << 17;
                state % limit
            };
            let (size, span) = (2400 * UNIT + 7, 1024 * UNIT);
            let mut heap = growing(size, span, span);
            let mut regions: Vec<(u64, u64)> = (0..3)
                .map(|i| (i * span, ((i + 1) * span).min(size)))
                .collect();
            let mut live: Vec<Placement> = vec![];
            for _ in 0..3000 {
                match random(10) {
                    0..=5 => {
                        let align = UNIT << random(3);
                        let request = fit((1 + random(300)) * UNIT - random(2), align);
                        let taken = |live: &[Placement], at: u64, end: u64| {
                            live.iter()
                                .any(|p| !p.returned && p.offset < end && at < p.offset + p.size)
                        };
                        // A free place starts a region or ends a placement.
                        let possible = |live: &[Placement], regions: &[(u64, u64)]| {
                            regions.iter().any(|&(first, last)| {
                                live.iter()
                                    .map(|p| p.offset + p.size)
                                    .chain([first])
                                    .filter(|&end| first <= end)
                                    .map(|end| end.next_multiple_of(align))
                                    .any(|at| {
                                        at + request.size <= last
                                            && !taken(live, at, at + request.size)
                                    })
                            })
                        };
                        let had = possible(&live, &regions);
                        assert_eq!(heap.plan(1, AUTO, request).is_ok(), had, "seed {seed}");
                        if !had {
                            let available = random(600) * UNIT;
                            let room = (size / 2 - heap.extended).min(span).min(available);
                            let need = request.size.next_multiple_of(64 << 10);
                            let len = heap.extension(request.size, available);
                            assert_eq!(len.is_some(), need <= room - room % (64 << 10));
                            let Some(len) = len else { continue };
                            assert!(len >= request.size && len <= room && len % (64 << 10) == 0);
                            heap.extend(len);
                            blocks_taken += 1;
                            let start = heap.extensions << 48 | (len >> 16) << 32;
                            regions.push((start, start + len));
                        }
                        let p = heap.plan(1, AUTO, request).unwrap();
                        let (first, last) = heap.segment(p.offset);
                        assert!(regions.contains(&(first, last)), "seed {seed}");
                        assert!(p.offset + p.size <= last && p.local == p.offset - first);
                        assert!(p.local.is_multiple_of(align));
                        assert!(!taken(&live, p.offset, p.offset + p.size), "seed {seed}");
                        heap.commit(p);
                        live.push(p);
                    }
                    6 if !live.is_empty() => {
                        let i = random(live.len() as u64) as usize;
                        let returned = live[i].returned;
                        assert_eq!(heap.return_reservation(&mut live[i]).is_ok(), !returned);
                    }
                    _ if !live.is_empty() => {
                        heap.release(live.swap_remove(random(live.len() as u64) as usize))
                    }
                    _ => {}
                }
                assert!(heap.extended <= size / 2);
                let used: u64 = live.iter().filter(|p| !p.returned).map(|p| p.size).sum();
                assert_eq!((heap.used, heap.live), (used, live.len()));
                assert_eq!(heap.stats(1).unwrap()[0], used.min(size));
                let free: u64 = heap.sizes.iter().map(|&(length, _)| length).sum();
                assert_eq!(free, size + heap.extended - used);
                for (&start, &end) in &heap.free {
                    assert!(end <= heap.segment(start).1, "seed {seed}");
                }
            }
            for p in live {
                heap.release(p);
            }
            // Every block is whole again.
            let mut free: Vec<_> = heap.free.into_iter().collect();
            free.sort_unstable();
            regions.sort_unstable();
            assert_eq!(free, regions, "seed {seed}");
        }
        assert!(blocks_taken > 100);
    }

    #[test]
    fn heap_charge_with_further_blocks_ends_with_the_last_resource() {
        for heap_first in [false, true] {
            let mut heaps = Heaps::default();
            let mut layout = growing(1 << 20, 1 << 20, 1 << 20);
            layout.extend(512 << 10);
            heaps.insert(
                1,
                Heap {
                    blocks: vec![],
                    charge: (1 << 20) + (512 << 10),
                    storage: 2,
                    retired: false,
                    layout,
                    budgeted: false,
                    reported: Cell::new(None),
                },
            );
            let p = heaps
                .get(1)
                .unwrap()
                .layout
                .plan(1, AUTO, fit(1 << 20, 256))
                .unwrap();
            heaps.commit(2, p);
            // The charge recorded at creation knows nothing of the block.
            if heap_first {
                assert!(heaps.retire(1, 1 << 20).1.is_none());
                assert_eq!(heaps.retire(2, 0).0, (1 << 20) + (512 << 10));
            } else {
                assert_eq!(heaps.retire(2, 0).0, 0);
                assert_eq!(heaps.retire(1, 1 << 20).0, (1 << 20) + (512 << 10));
            }
            assert!(heaps.objects.is_empty() && heaps.placements.is_empty());
        }
    }

    // Every operation against a byte-granular model of the reservations.
    #[test]
    fn heap_random_operations_never_overlap_reservations() {
        const SIZE: u64 = 1537;
        for seed in 0..64u64 {
            let mut state = seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) | 1;
            let mut random = |limit: u64| {
                state ^= state << 13;
                state ^= state >> 7;
                state ^= state << 17;
                state % limit
            };
            let kind = seed % 2;
            let span = if kind == 0 { 512 } else { SIZE };
            let mut heap = Layout::new(SIZE, kind, span).unwrap();
            let mut live: Vec<Placement> = vec![];
            for _ in 0..3000 {
                match random(8) {
                    0..=3 => {
                        let align = 1 << random(6);
                        let request = fit(1 + random(200), align);
                        let offset = if kind == 0 {
                            AUTO
                        } else {
                            random(SIZE / align) * align
                        };
                        let taken = |at: u64| {
                            live.iter()
                                .any(|p| !p.returned && p.offset <= at && at < p.offset + p.size)
                        };
                        let fits = |at: u64| {
                            at.is_multiple_of(align)
                                && at + request.size <= (at / span * span + span).min(SIZE)
                                && (at..at + request.size).all(|b| !taken(b))
                        };
                        let possible = if kind == 0 {
                            (0..SIZE).any(fits)
                        } else {
                            fits(offset)
                        };
                        match heap.plan(1, offset, request) {
                            Ok(p) => {
                                assert!(possible && fits(p.offset), "seed {seed}");
                                let guarded = (p.offset..p.offset + p.size).any(|b| {
                                    live.iter().any(|q| {
                                        q.returned && q.offset <= b && b < q.offset + q.size
                                    })
                                });
                                assert_eq!(heap.overlaps_returned(p), guarded, "seed {seed}");
                                heap.commit(p);
                                live.push(p);
                            }
                            Err(_) => assert!(!possible, "seed {seed}"),
                        }
                    }
                    4 if !live.is_empty() => {
                        let i = random(live.len() as u64) as usize;
                        let p = &mut live[i];
                        let allowed = kind == 0 && !p.returned;
                        assert_eq!(heap.return_reservation(p).is_ok(), allowed);
                    }
                    _ if !live.is_empty() => {
                        heap.release(live.swap_remove(random(live.len() as u64) as usize))
                    }
                    _ => {}
                }
                let used = live.iter().filter(|p| !p.returned).map(|p| p.size).sum();
                assert_eq!((heap.used, heap.live), (used, live.len()));
                assert_eq!(heap.sizes.len(), heap.free.len());
                let free: u64 = heap.sizes.iter().map(|&(length, _)| length).sum();
                assert_eq!(free, SIZE - used);
                let align = 1 << random(6);
                let largest = heap
                    .free
                    .iter()
                    .map(|(&a, &b)| b.saturating_sub(a.next_multiple_of(align)))
                    .max()
                    .unwrap_or(0);
                assert_eq!(heap.largest(align), largest, "seed {seed}");
            }
            for p in live {
                heap.release(p);
            }
            assert_eq!(heap.stats(1).unwrap(), [0, span.min(SIZE)]);
            assert!(heap.returned.is_empty());
        }
    }

    #[test]
    fn heap_options_and_texture_wire() {
        for storage in 0..=2 {
            for tracking in 0..=2 {
                for cache in 0..=1 {
                    assert_eq!(
                        buffer_storage((tracking << 8) | (storage << 4) | cache).unwrap(),
                        storage
                    );
                }
            }
        }
        for options in [2, 0x30, 0x300, 0x400, 1 << 32, u64::MAX] {
            assert!(buffer_storage(options).is_err());
        }
        let descriptor = [4096u64, 2048, 80, 5, 2, 2, 1, 1];
        let bytes: Vec<_> = descriptor.into_iter().flat_map(u64::to_le_bytes).collect();
        assert_eq!(texture_args(&bytes).unwrap(), descriptor);
        assert!(texture_args(&bytes[1..]).is_err());
        assert!(texture_args(&[0; 65]).is_err());
    }
}
