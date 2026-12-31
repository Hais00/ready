// SPDX-License-Identifier: GPL-3.0-only
//! Twins: video memory copies of shared buffers, so that shaders do not read across the bus
//! (TWIN.md). Shared memory stays the master. A twin is written only by refresh passes: the bytes
//! the client says the CPU changed (op 68), ahead of the next work submitted, and the bytes GPU
//! work wrote into a master, ahead of the next encoder.
//!
//! Where the runtime has an early lane (EARLY.md), what the CPU changed is copied beside the
//! graphics work instead, possibly while earlier frames still run. The order argument: the
//! client's records and the work arrive in one order; bytes no GPU work writes can be copied at
//! any time after the CPU wrote them, because uncompleted work may not read bytes the CPU
//! changes, and rewriting equal bytes under a reader is harmless. Three things stay on the
//! graphics queue: what GPU work writes in a master (`told`), everything of a twin until work
//! submitted after it exists has completed (earlier work may still write its master, or the
//! video memory it took over), and bytes with a copy on the graphics queue still to run, which
//! an early copy would overtake (`queued`).
//!
//! A refresh needs no barrier against earlier reads of a twin: the bytes it could overwrite under
//! them are the ones they should read. The runtime ends every command buffer with a barrier over
//! all commands, so there is nothing of ours to switch off.
use super::*;
use crate::resources::Renderer;
use crate::share::{out_of_memory, Ranges};
use crate::wire::u64le;
use std::cell::{Cell, RefCell};
use std::collections::{BTreeMap, HashMap, HashSet};

pub(crate) const RECORD: usize = 40;
const POOL_LEN: u64 = 8 << 20;
const POOLED_MAX: u64 = 1 << 20;
const SMALL_ALIGN: u64 = 256;
const LARGE_ALIGN: u64 = 16 << 10;
/// Metal's buffer argument slots.
const SLOTS: usize = 31;

/// Bytes to bring from the master of `source` to the twin of `destination`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct Refresh {
    pub source: u64,
    pub destination: u64,
    pub source_offset: u64,
    pub destination_offset: u64,
    pub length: u64,
}

impl Refresh {
    fn end(&self) -> u64 {
        self.destination_offset + self.length
    }

    /// The part from `at` on, a destination offset inside the range.
    fn from(&self, at: u64) -> Self {
        let skipped = at - self.destination_offset;
        Self {
            source_offset: self.source_offset + skipped,
            destination_offset: at,
            length: self.length - skipped,
            ..*self
        }
    }
}

/// A record from a copy of the master (a hot page), cut where GPU work writes: the copy may
/// have been taken before that work ran, and would put old bytes over its result. There the
/// master itself is read, at GPU time. This holds whatever the client knew when it collected,
/// because work and records reach us in one order.
fn past_writes(
    written: &[(u64, u64)],
    record: Refresh,
    copied: &mut Vec<Refresh>,
    masters: &mut Vec<Refresh>,
) {
    let mut at = record.destination_offset;
    let end = record.end();
    let piece = |from: u64, to: u64| Refresh {
        length: to - from,
        ..record.from(from)
    };
    for &(start, stop) in written.iter().filter(|r| r.0 < end && r.1 > record.destination_offset) {
        if at < start {
            copied.push(piece(at, start));
        }
        let (from, to) = (at.max(start), end.min(stop));
        masters.push(Refresh {
            source: record.destination,
            source_offset: from,
            destination_offset: from,
            length: to - from,
            ..record
        });
        at = to;
    }
    if at < end {
        copied.push(piece(at, end));
    }
}

/// The records of op 68. Lengths of the buffers are checked by the caller.
pub(crate) fn parse(count: u64, payload: &[u8]) -> Result<Vec<Refresh>> {
    let (records, rest) = payload.as_chunks::<RECORD>();
    if count != records.len() as u64 || !rest.is_empty() {
        return Err("invalid twin refresh size".into());
    }
    records
        .iter()
        .map(|r| {
            let word = |i: usize| u64le(&r[8 * i..]);
            let record = Refresh {
                source: word(0),
                destination: word(1),
                source_offset: word(2),
                destination_offset: word(3),
                length: word(4),
            };
            if record.length == 0
                || record.source_offset % 4 != 0
                || record.destination_offset % 4 != 0
                || record.source_offset.checked_add(record.length).is_none()
                || record
                    .destination_offset
                    .checked_add(record.length)
                    .is_none()
            {
                return Err("invalid twin refresh record".into());
            }
            Ok(record)
        })
        .collect()
}

/// Both ranges inside their buffers, and whole words unless the tail of the destination.
fn check(r: &Refresh, source: u64, destination: u64) -> Result<()> {
    if r.source_offset + r.length > source
        || r.end() > destination
        || (r.length % 4 != 0 && r.end() != destination)
    {
        return Err("twin refresh outside its buffers".into());
    }
    Ok(())
}

/// Disjoint destination ranges, so that one pass can copy them without barriers between them.
/// Where records meet, the later one wins: it was collected later. Neighbours that continue in
/// the same source become one.
pub(crate) fn merge(records: &[Refresh]) -> Vec<Refresh> {
    let mut map = BTreeMap::<(u64, u64), Refresh>::new();
    for &r in records {
        let (key, end) = ((r.destination, r.destination_offset), r.end());
        if let Some((&at, &before)) = map.range(..key).next_back() {
            if at.0 == r.destination && before.end() > r.destination_offset {
                map.get_mut(&at).unwrap().length = r.destination_offset - at.1;
                if before.end() > end {
                    map.insert((r.destination, end), before.from(end));
                }
            }
        }
        while let Some((&at, &covered)) = map.range(key..(r.destination, end)).next() {
            map.remove(&at);
            if covered.end() > end {
                map.insert((r.destination, end), covered.from(end));
            }
        }
        map.insert(key, r);
    }
    let mut merged: Vec<Refresh> = Vec::with_capacity(map.len());
    for r in map.into_values() {
        match merged.last_mut() {
            Some(last)
                if last.source == r.source
                    && last.destination == r.destination
                    && last.end() == r.destination_offset
                    && last.source_offset + last.length == r.source_offset =>
            {
                last.length += r.length
            }
            _ => merged.push(r),
        }
    }
    merged
}

/// A buffer's copy in video memory.
pub(crate) struct Twin {
    pub raw: rt::Buffer,
    block: rt::Block,
    offset: u64,
    /// Bytes reserved in a pool block; None when the block is this twin's own.
    pooled: Option<u64>,
    /// The parts of the master the client knows the GPU writes: disjoint, in order.
    told: RefCell<Vec<(u64, u64)>>,
    /// The submission serial that must have completed before a copy may run early: any one
    /// after the twin was made.
    born: u64,
    /// The bytes with a copy on the graphics queue that may still have to run.
    queued: RefCell<Queued>,
}

/// Ranges of a twin, apart, by where they start: their end, and the submission serial that
/// has completed once the copy into them has run.
#[derive(Default)]
struct Queued {
    ranges: BTreeMap<u64, (u64, u64)>,
    latest: u64,
}

impl Queued {
    /// The ranges with a copy still to run that meet `[start, end)`, in order.
    fn meeting(&self, start: u64, end: u64, done: u64) -> impl Iterator<Item = (u64, u64)> + '_ {
        let first = match self.ranges.range(..=start).next_back() {
            Some((&at, &(stop, _))) if stop > start => at,
            _ => start,
        };
        self.ranges
            .range(first..end.max(first))
            .filter(move |(_, r)| r.1 > done)
            .map(|(&at, &(stop, _))| (at, stop))
    }

    /// `record` cut where an early copy would overtake a graphics one.
    fn split(&self, done: u64, record: Refresh, early: &mut Vec<Refresh>, late: &mut Vec<Refresh>) {
        let (mut at, end) = (record.destination_offset, record.end());
        let piece = |from: u64, to: u64| Refresh {
            length: to - from,
            ..record.from(from)
        };
        for (start, stop) in self.meeting(at, end, done) {
            if at < start {
                early.push(piece(at, start));
            }
            late.push(piece(at.max(start), end.min(stop)));
            at = end.min(stop);
        }
        if at < end {
            early.push(piece(at, end));
        }
    }

    /// Notes a graphics copy into `[start, end)` that has run once `serial` has completed, a
    /// serial no smaller than any before.
    fn add(&mut self, done: u64, start: u64, end: u64, serial: u64) {
        if done >= self.latest {
            self.ranges.clear();
        }
        self.latest = serial;
        if let Some((_, r)) = self.ranges.range_mut(..start).next_back() {
            let (stop, old) = *r;
            if stop > start {
                r.0 = start;
                if stop > end {
                    self.ranges.insert(end, (stop, old));
                }
            }
        }
        while let Some((&at, &(stop, old))) = self.ranges.range(start..end).next() {
            self.ranges.remove(&at);
            if stop > end {
                self.ranges.insert(end, (stop, old));
            }
        }
        self.ranges.insert(start, (end, serial));
    }
}

/// The client tracks writes in pieces of this size, and finer ranges than this many of them
/// apart are not worth a record each.
const TOLD_GRAIN: u64 = 256;
const TOLD_RANGES: usize = 64;

impl Twin {
    /// What of `[start, end)` the client has not been told the GPU writes, now noted as told.
    /// Past a number of separate ranges they are joined, which only tells it of more.
    fn tell(&self, start: u64, end: u64) -> Option<(u64, u64)> {
        tell(&mut self.told.borrow_mut(), start, end)
    }
}

fn tell(told: &mut Vec<(u64, u64)>, start: u64, end: u64) -> Option<(u64, u64)> {
    let mut start = start / TOLD_GRAIN * TOLD_GRAIN;
    let mut end = end.next_multiple_of(TOLD_GRAIN);
    if told.iter().any(|r| r.0 <= start && end <= r.1) {
        return None;
    }
    let first = told.partition_point(|r| r.1 < start);
    let last = told.partition_point(|r| r.0 <= end);
    if first < last {
        start = start.min(told[first].0);
        end = end.max(told[last - 1].1);
    }
    told.splice(first..last, [(start, end)]);
    if told.len() > TOLD_RANGES {
        (start, end) = (told[0].0, told[told.len() - 1].1);
        *told = vec![(start, end)];
    }
    Some((start, end))
}

#[derive(Default)]
pub(crate) struct Twins {
    /// Whether this session's device and environment want twins.
    pub allowed: bool,
    pools: HashMap<u64, rt::Block>,
    free: Ranges,
    /// The one wholly free pool block that is kept.
    spare: Option<u64>,
    live: usize,
    /// By the master's block, the blocks of the twins: what useHeap: has to keep resident.
    heaps: HashMap<u64, Vec<rt::BlockId>>,
    /// Records of op 68 not yet committed, and whether the command buffer being built has them.
    pub(crate) pending: Vec<Refresh>,
    encoded: Cell<bool>,
    /// Buffers that early copies read for another's twin, since they were made.
    lent: HashSet<u64>,
    /// Early copies are queued and no committed command buffer is known to take them: the
    /// runtime submits nothing for one without work, which would leave them behind its
    /// completion. So the next one gets a fill of `scratch`, noted like `encoded`.
    owed: bool,
    carried: Cell<bool>,
    scratch: Option<(rt::Block, rt::Buffer)>,
    /// The next refresh of its own fails.
    #[cfg(test)]
    pub refuse_refresh: bool,
}

/// Offered where the card has memory of its own, or anywhere with READY_NATIVE_TWIN=force.
/// Offering costs nothing: a twin exists once the client asks for it.
pub(crate) fn allowed(value: Option<&str>, unified: bool) -> bool {
    match value {
        Some("0") => false,
        Some("force") => true,
        _ => !unified,
    }
}

impl Twins {
    pub(crate) fn new(allowed: bool) -> Self {
        Self {
            allowed,
            ..Default::default()
        }
    }

    /// None: no room in video memory.
    fn allocate(&mut self, device: &rt::Device, length: u64) -> Result<Option<Twin>> {
        let take = |length| -> Result<Option<rt::Block>> {
            match device.take_buffer_block(rt::MemoryClass::Private, length) {
                // Spilled to system memory it would be the master's equal.
                Ok(block) if block.device_local || device.has_unified_memory() => Ok(Some(block)),
                Ok(_) => Ok(None),
                Err(error) if out_of_memory(&error) => Ok(None),
                Err(error) => Err(error.into()),
            }
        };
        let (block, offset, pooled) = if length > POOLED_MAX {
            let Some(block) = take(length)? else {
                return Ok(None);
            };
            (block, 0, None)
        } else {
            let size = length.next_multiple_of(SMALL_ALIGN);
            let align = if size < LARGE_ALIGN {
                SMALL_ALIGN
            } else {
                LARGE_ALIGN
            };
            let (pool, offset) = match self.free.take(size, align) {
                Some(place) => place,
                None => {
                    let Some(block) = take(POOL_LEN)? else {
                        return Ok(None);
                    };
                    let pool = block.id.get();
                    self.pools.insert(pool, block);
                    self.free.insert(pool, size, POOL_LEN - size);
                    (pool, 0)
                }
            };
            if self.spare == Some(pool) {
                self.spare = None;
            }
            (self.pools[&pool].clone(), offset, Some(size))
        };
        let raw = device.new_buffer(block.id, offset, length, None)?;
        self.live += 1;
        Ok(Some(Twin {
            raw,
            block,
            offset,
            pooled,
            told: Default::default(),
            born: 0,
            queued: Default::default(),
        }))
    }

    pub(crate) fn free(&mut self, twin: Twin) {
        let Twin {
            raw,
            block,
            offset,
            pooled,
            told: _,
            born: _,
            queued: _,
        } = twin;
        drop(raw);
        self.live -= 1;
        let Some(size) = pooled else {
            return self.forget_block(block.id);
        };
        let pool = block.id.get();
        if self.free.give(pool, offset, size) < POOL_LEN {
            return;
        }
        if self.spare.is_none() {
            self.spare = Some(pool);
            return;
        }
        self.free.remove(pool, 0, POOL_LEN);
        self.pools.remove(&pool);
        self.forget_block(block.id);
    }

    // useHeap: of a block the device no longer has would fail the command buffer.
    fn forget_block(&mut self, gone: rt::BlockId) {
        for blocks in self.heaps.values_mut() {
            blocks.retain(|&block| block != gone);
        }
    }

    pub(crate) fn any(&self) -> bool {
        self.live != 0
    }


    /// The command buffer being built was dropped, with the records it took.
    pub(crate) fn encoded_nothing(&self) {
        self.encoded.set(false);
        self.carried.set(false);
    }

    /// The command buffer that took the records was committed, or will never run.
    pub(crate) fn settle(&mut self, committed: bool) {
        if self.encoded.replace(false) && committed {
            self.pending.clear();
        }
        if self.carried.replace(false) && committed {
            self.owed = false;
        }
    }

    /// The twin blocks behind the buffers of a heap block.
    pub(crate) fn heap_blocks(&self, master: rt::BlockId) -> &[rt::BlockId] {
        self.heaps.get(&master.get()).map_or(&[], Vec::as_slice)
    }
}

/// A slot that has to be bound again, to the master.
pub(crate) struct Rebind {
    pub stage: usize,
    pub index: u32,
    pub buffer: u64,
    pub offset: u64,
    pub stride: u64,
}

/// (buffer, offset, stride)
type Bound = Option<(u64, u64, u64)>;
/// A written slot and the proven bytes of its accesses, from the bind offset.
pub(crate) type Written = (u32, Option<(i64, u64)>);

pub(crate) fn written_slots(
    accesses: Vec<(u32, rt::BindingAccess)>,
    extents: Vec<(u32, Option<(i64, u64)>)>,
) -> Vec<Written> {
    accesses
        .into_iter()
        .filter(|&(slot, access)| access != rt::BindingAccess::ReadOnly && slot < SLOTS as u32)
        .map(|(slot, _)| {
            let extent = extents.iter().find(|e| e.0 == slot).and_then(|e| e.1);
            (slot, extent)
        })
        .collect()
}

/// The bytes a write through a slot bound at `offset` can reach.
fn reached(offset: u64, extent: Option<(i64, u64)>, length: u64) -> (u64, u64) {
    // Not proven: the shader may index below the pointer it was given.
    let Some((start, len)) = extent else {
        return (0, length);
    };
    let start = i128::from(offset) + i128::from(start);
    let clamp = |v: i128| v.clamp(0, i128::from(length)) as u64;
    (clamp(start), clamp(start + i128::from(len)))
}

/// What the encoder being recorded did to buffers that have twins. Stage is 0 compute,
/// 1 vertex, 2 fragment, as on the wire.
#[derive(Default)]
pub(crate) struct Encoding {
    slots: [[Bound; SLOTS]; 3],
    writes: [Vec<Written>; 3],
    /// Buffers whose master the GPU writes in this encoder: from then on it is what is read.
    written: HashSet<u64>,
    /// How many of them the slots already follow.
    followed: usize,
    dirty: HashSet<(u64, u64, u64)>,
    /// What shaders may reach by address: buffers of useResource:, master blocks of useHeap:.
    declared: HashSet<u64>,
    heaps: HashSet<u64>,
    /// useResource: declarations for writing, which nothing brings back to the master.
    pub unbound_writes: u64,
}

impl Encoding {
    pub(crate) fn written(&self, buffer: u64) -> bool {
        self.written.contains(&buffer)
    }

    pub(crate) fn declare(&mut self, buffer: u64) {
        self.declared.insert(buffer);
    }

    pub(crate) fn declare_heap(&mut self, master: rt::BlockId) {
        self.heaps.insert(master.get());
    }

    /// Whether an address may now read a twin that is behind what this encoder wrote. Slots
    /// are bound to the master again; addresses cannot be.
    pub(crate) fn stale(&self, block: impl Fn(u64) -> Option<rt::BlockId>) -> bool {
        self.dirty.iter().any(|&(buffer, ..)| {
            self.declared.contains(&buffer)
                || block(buffer).is_some_and(|b| self.heaps.contains(&b.get()))
        })
    }

    pub(crate) fn pipeline(&mut self, stage: usize, writes: Vec<Written>) {
        self.writes[stage] = writes;
    }

    /// A slot got a buffer that has a twin, or (None) something else.
    pub(crate) fn bind(&mut self, stage: usize, index: u32, bound: Bound) {
        if let Some(slot) = self.slots[stage].get_mut(index as usize) {
            *slot = bound;
        }
    }

    /// GPU work writes these bytes of a buffer that has a twin.
    pub(crate) fn wrote(&mut self, buffer: u64, start: u64, end: u64) {
        if start < end {
            self.written.insert(buffer);
            self.dirty.insert((buffer, start, end));
        }
    }

    /// Before a draw or a dispatch: what it writes, and the slots that read the twin of a buffer
    /// that is now written.
    pub(crate) fn work(&mut self, length: impl Fn(u64) -> u64) -> Vec<Rebind> {
        for stage in 0..3 {
            for i in 0..self.writes[stage].len() {
                let (slot, extent) = self.writes[stage][i];
                if let Some((buffer, offset, _)) = self.slots[stage][slot as usize] {
                    let (start, end) = reached(offset, extent, length(buffer));
                    self.wrote(buffer, start, end);
                }
            }
        }
        if self.followed == self.written.len() {
            return Vec::new();
        }
        self.followed = self.written.len();
        let mut rebind = Vec::new();
        for (stage, slots) in self.slots.iter().enumerate() {
            for (index, bound) in slots.iter().enumerate() {
                if let Some((buffer, offset, stride)) = *bound {
                    if self.written.contains(&buffer) {
                        rebind.push(Rebind {
                            stage,
                            index: index as u32,
                            buffer,
                            offset,
                            stride,
                        });
                    }
                }
            }
        }
        rebind
    }

    /// What has to be refreshed for the writes so far.
    pub(crate) fn take_dirty(&mut self) -> Vec<Refresh> {
        self.dirty
            .drain()
            .map(|(buffer, start, end)| Refresh {
                source: buffer,
                destination: buffer,
                source_offset: start,
                destination_offset: start,
                length: end - start,
            })
            .collect()
    }

    /// The encoder ended: what has to be refreshed before the next one.
    pub(crate) fn end(&mut self) -> Vec<Refresh> {
        self.slots = Default::default();
        self.writes = Default::default();
        self.written.clear();
        self.followed = 0;
        self.declared.clear();
        self.heaps.clear();
        self.take_dirty()
    }
}

impl Renderer {
    /// Op 67: the twin's address, 0 where there is no room.
    pub(crate) fn make_twin(&mut self, id: u64) -> Result<u64> {
        let buffer = self.buffers.get(&id).ok_or("unknown buffer")?;
        if !buffer.shared {
            return Err("only a shared buffer has a twin".into());
        }
        if let Some(twin) = &buffer.twin {
            return Ok(twin.raw.gpu_address());
        }
        if !self.twins.allowed {
            return Ok(0);
        }
        let master = buffer.raw.block().get();
        let Some(mut twin) = self.twins.allocate(&self.device, buffer.raw.length())? else {
            return Ok(0);
        };
        // Without a session nothing says when work ends: such a twin is never copied early.
        twin.born = self.serials().map_or(u64::MAX, |(issued, _)| issued + 1);
        let address = twin.raw.gpu_address();
        let blocks = self.twins.heaps.entry(master).or_default();
        if !blocks.contains(&twin.block.id) {
            blocks.push(twin.block.id);
        }
        self.buffers.get_mut(&id).ok_or("unknown buffer")?.twin = Some(twin);
        Ok(address)
    }

    /// Op 68. A buffer released since its bytes were collected, or one without a twin, is
    /// skipped.
    pub(crate) fn queue_refresh(&mut self, records: Vec<Refresh>) -> Result<()> {
        let mut kept = Vec::with_capacity(records.len());
        for r in records {
            let (Some(source), Some(destination)) = (
                self.buffers.get(&r.source),
                self.buffers.get(&r.destination),
            ) else {
                continue;
            };
            if destination.twin.is_none() {
                continue;
            }
            if !source.shared {
                return Err("twin refresh from a buffer that is not shared".into());
            }
            check(&r, source.raw.length(), destination.raw.length())?;
            kept.push(r);
        }
        if self.device.early_lane() == rt::EarlyLane::Off {
            for r in kept {
                match &self.buffers[&r.destination].twin {
                    Some(twin) if r.source != r.destination => {
                        // Both kinds of piece go the same way.
                        let mut masters = Vec::new();
                        let pending = &mut self.twins.pending;
                        past_writes(&twin.told.borrow(), r, pending, &mut masters);
                        pending.append(&mut masters);
                    }
                    _ => self.twins.pending.push(r),
                }
            }
            return Ok(());
        }
        let start = crate::profile::now();
        // Later records win here, so that no early piece is under a graphics one of this call.
        let (issued, done) = self.serials().unwrap_or_default();
        let next = issued.saturating_add(1);
        let (mut apart, mut early, mut late) = (Vec::new(), Vec::new(), Vec::new());
        for r in merge(&kept) {
            let Some(twin) = &self.buffers[&r.destination].twin else {
                continue;
            };
            past_writes(&twin.told.borrow(), r, &mut apart, &mut self.twins.pending);
            let mut queued = twin.queued.borrow_mut();
            for r in apart.drain(..) {
                if done < twin.born {
                    late.push(r);
                } else {
                    queued.split(done, r, &mut early, &mut late);
                }
            }
            for r in late.drain(..) {
                queued.add(done, r.destination_offset, r.end(), next);
                self.twins.pending.push(r);
            }
        }
        if early.is_empty() {
            return Ok(());
        }
        let copies: Vec<_> = early
            .iter()
            .filter_map(|r| {
                Some(rt::EarlyCopy {
                    source: &self.buffers.get(&r.source)?.raw,
                    source_offset: r.source_offset,
                    destination: &self.buffers.get(&r.destination)?.twin.as_ref()?.raw,
                    destination_offset: r.destination_offset,
                    length: r.length,
                })
            })
            .collect();
        // Made first: copies must not be queued without the means to submit them.
        if self.twins.scratch.is_none() {
            let block = self.device.take_buffer_block(rt::MemoryClass::Private, 256)?;
            let raw = self.device.new_buffer(block.id, 0, 256, None)?;
            self.twins.scratch = Some((block, raw));
        }
        if !self.device.copy_early(&copies)? {
            for r in &early {
                if let Some(twin) = self
                    .buffers
                    .get(&r.destination)
                    .and_then(|b| b.twin.as_ref())
                {
                    let mut queued = twin.queued.borrow_mut();
                    queued.add(done, r.destination_offset, r.end(), next);
                }
            }
            self.twins.pending.append(&mut early);
            return Ok(());
        }
        self.twins.owed = true;
        for r in early.iter().filter(|r| r.source != r.destination) {
            self.twins.lent.insert(r.source);
        }
        if start != 0 {
            let bytes = early.iter().map(|r| r.length).sum();
            crate::profile::record(50, start, crate::profile::now(), 0, 0, 0, bytes);
        }
        Ok(())
    }

    /// Before a buffer goes.
    pub(crate) fn forget_refresh(&mut self, id: u64) -> Result<()> {
        self.twins.pending.retain(|r| r.destination != id);
        // Its bytes are still to be read for another buffer, and the next owner of the range
        // may write it at once. Not a path a client takes: the arena outlives its records.
        let lent = self.twins.lent.remove(&id);
        if lent || self.twins.pending.iter().any(|r| r.source == id) {
            self.refresh_now()?;
            self.wait_last();
        }
        Ok(())
    }

    /// The pending records, at the head of a command buffer being built.
    pub(crate) fn encode_pending(&self, commands: &rt::CommandBuffer) -> Result<bool> {
        let mut recorded = false;
        if self.twins.owed && !self.twins.carried.get() {
            if let Some((_, scratch)) = &self.twins.scratch {
                let mut blit = commands.blit_command_encoder()?;
                blit.fill_buffer(scratch, 0..4, 0)?;
                blit.end_encoding();
                self.twins.carried.set(true);
                recorded = true;
            }
        }
        if self.twins.pending.is_empty() || self.twins.encoded.get() {
            return Ok(recorded);
        }
        let refreshed = self.encode_refresh(commands, &self.twins.pending)?;
        self.twins.encoded.set(true);
        Ok(recorded || refreshed)
    }

    /// The pending records in a command buffer of their own, for work that is not a submission
    /// of the client's: a present, an upload. The runtime batches it with what follows.
    pub(crate) fn refresh_now(&mut self) -> Result<()> {
        #[cfg(test)]
        if std::mem::take(&mut self.twins.refuse_refresh) {
            return Err("refresh refused by a test".into());
        }
        if self.twins.pending.is_empty() && !self.twins.owed {
            return Ok(());
        }
        self.twins.encoded.set(false);
        self.twins.carried.set(false);
        let commands = self.queue.command_buffer()?;
        self.encode_pending(&commands)?;
        let committed = self.commit_refresh(commands);
        self.twins.settle(committed.is_ok());
        committed
    }

    /// GPU work writes these masters. A CPU store that puts back an old value there cannot be
    /// found by comparing, so the client's tracker has to know (event WRITTEN).
    pub(crate) fn tell_written(&self, ranges: &[Refresh]) {
        let Some(sink) = self.event_sink() else {
            return;
        };
        for r in ranges {
            let Some(buffer) = self.buffers.get(&r.destination) else {
                continue;
            };
            let Some(twin) = &buffer.twin else { continue };
            if let Some((start, end)) = twin.tell(r.destination_offset, r.end()) {
                let end = end.min(buffer.raw.length());
                sink.written(r.destination, start, end - start);
            }
        }
    }

    /// One blit pass: one barrier ahead of it where one is owed, one behind.
    pub(crate) fn encode_refresh(
        &self,
        commands: &rt::CommandBuffer,
        records: &[Refresh],
    ) -> Result<bool> {
        let start = crate::profile::now();
        let merged = merge(records);
        let copies: Vec<_> = merged
            .iter()
            .filter_map(|r| {
                let source = &self.buffers.get(&r.source)?.raw;
                let twin = &self.buffers.get(&r.destination)?.twin.as_ref()?.raw;
                Some((
                    source,
                    r.source_offset,
                    twin,
                    r.destination_offset,
                    r.length,
                ))
            })
            .collect();
        if copies.is_empty() {
            return Ok(false);
        }
        let mut blit = commands.blit_command_encoder()?;
        blit.copy_buffers_apart(&copies)?;
        blit.end_encoding();
        if start != 0 {
            crate::profile::record(
                50,
                start,
                crate::profile::now(),
                records.len() as u64,
                copies.len() as u64,
                copies.iter().map(|c| c.4).sum(),
                0,
            );
        }
        Ok(true)
    }
}

/// Row 52: what the runtime sent early since the last row, its own data and the twins together.
pub(crate) fn early_row(device: &rt::Device, counted: &std::sync::Mutex<[u64; 4]>) {
    let now = crate::profile::now();
    if now == 0 || device.early_lane() == rt::EarlyLane::Off {
        return;
    }
    // Held over the reading, so that no row is older than the one before it.
    let mut counted = counted.lock().unwrap_or_else(std::sync::PoisonError::into_inner);
    let m = device.counters().metrics();
    let total = [
        m.early_ranges,
        m.early_bytes,
        m.early_batches,
        m.early_batches_running,
    ];
    if total != *counted {
        let [a, b, c, d] = std::array::from_fn(|i| total[i].saturating_sub(counted[i]));
        *counted = total;
        crate::profile::record(52, now, now, a, b, c, d);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn record(source: u64, destination: u64, from: u64, to: u64, length: u64) -> Refresh {
        Refresh {
            source,
            destination,
            source_offset: from,
            destination_offset: to,
            length,
        }
    }

    fn same(start: u64, length: u64) -> Refresh {
        record(1, 1, start, start, length)
    }

    #[test]
    fn a_copy_is_not_used_where_the_gpu_writes() {
        let (mut copied, mut masters) = (Vec::new(), Vec::new());
        past_writes(
            &[(256, 512), (768, 1024)],
            record(9, 1, 4096, 0, 900),
            &mut copied,
            &mut masters,
        );
        assert_eq!(
            copied,
            [record(9, 1, 4096, 0, 256), record(9, 1, 4608, 512, 256)]
        );
        assert_eq!(
            masters,
            [record(1, 1, 256, 256, 256), record(1, 1, 768, 768, 132)]
        );
        // Live records are cut the same way.
        copied.clear();
        masters.clear();
        past_writes(&[(0, 256)], same(128, 256), &mut copied, &mut masters);
        assert_eq!((copied, masters), (vec![same(256, 128)], vec![same(128, 128)]));
    }

    #[test]
    fn an_early_copy_does_not_overtake_a_graphics_one() {
        let mut queued = Queued::default();
        queued.add(0, 256, 1024, 2);
        queued.add(0, 2048, 4096, 2);
        queued.add(0, 512, 768, 3);
        let split = |queued: &Queued, done, record| {
            let (mut early, mut late) = (Vec::new(), Vec::new());
            queued.split(done, record, &mut early, &mut late);
            (early, late)
        };
        let whole = record(9, 1, 8192, 0, 4096);
        let part = |start, end| record(9, 1, 8192 + start, start, end - start);
        let (early, late) = split(&queued, 0, whole);
        assert_eq!(early, [part(0, 256), part(1024, 2048)]);
        let (inside, last) = ([part(256, 512), part(512, 768)], part(2048, 4096));
        assert_eq!(late, [inside[0], inside[1], part(768, 1024), last]);
        // Only the later copy is still to run.
        assert_eq!(split(&queued, 2, whole).1, [part(512, 768)]);
        assert_eq!(split(&queued, 3, whole), (vec![whole], vec![]));
        let inner = part(600, 700);
        assert_eq!(split(&queued, 0, inner), (vec![], vec![inner]));
        // Everything had run: nothing old is kept.
        queued.add(3, 0, 4, 4);
        assert_eq!(queued.ranges.len(), 1);
    }

    #[test]
    fn a_written_part_is_told_once() {
        let mut told = Vec::new();
        assert_eq!(tell(&mut told, 4, 8), Some((0, 256)));
        assert_eq!(tell(&mut told, 100, 256), None);
        assert_eq!(tell(&mut told, 1024, 1030), Some((1024, 1280)));
        assert_eq!(tell(&mut told, 200, 1100), Some((0, 1280)));
        assert_eq!(told, [(0, 1280)]);
        for i in 0..TOLD_RANGES as u64 {
            tell(&mut told, (i + 8) * 1024, (i + 8) * 1024 + 4);
        }
        assert_eq!(told, [(0, (TOLD_RANGES as u64 + 7) * 1024 + 256)]);
    }

    #[test]
    fn neighbours_and_overlaps_become_one() {
        let merged = merge(&[
            same(64, 64),
            same(0, 64),
            same(96, 64),
            same(96, 64),
            same(256, 4),
        ]);
        assert_eq!(merged, [same(0, 160), same(256, 4)]);
        // Other buffers stay apart, and so does another source.
        let apart = [same(0, 4), record(2, 1, 4, 4, 4), record(2, 2, 8, 8, 4)];
        assert_eq!(merge(&apart), apart);
        // Arena pieces continue each other only where the arena does.
        assert_eq!(
            merge(&[record(9, 1, 512, 0, 256), record(9, 1, 768, 256, 256)]),
            [record(9, 1, 512, 0, 512)]
        );
        assert_eq!(
            merge(&[record(9, 1, 512, 0, 256), record(9, 1, 1024, 256, 256)]).len(),
            2
        );
    }

    #[test]
    fn the_later_record_wins() {
        // In the middle, over the head, over the tail, over several.
        assert_eq!(
            merge(&[same(0, 100), record(9, 1, 0, 40, 20)]),
            [same(0, 40), record(9, 1, 0, 40, 20), same(60, 40)]
        );
        assert_eq!(
            merge(&[same(40, 40), record(9, 1, 0, 20, 40)]),
            [record(9, 1, 0, 20, 40), same(60, 20)]
        );
        assert_eq!(
            merge(&[same(0, 40), record(9, 1, 0, 20, 40)]),
            [same(0, 20), record(9, 1, 0, 20, 40)]
        );
        assert_eq!(
            merge(&[same(8, 4), same(16, 4), same(24, 16), record(9, 1, 0, 0, 32)]),
            [record(9, 1, 0, 0, 32), same(32, 8)]
        );
        assert_eq!(merge(&[record(9, 1, 0, 0, 32), same(0, 32)]), [same(0, 32)]);
        // Every byte comes from the last record that named it, and once.
        let mut seed = 1u64;
        let mut next = |limit: u64| {
            seed = seed.wrapping_mul(6364136223846793005).wrapping_add(1);
            (seed >> 33) % limit
        };
        for _ in 0..200 {
            let mut expected = [None; 64];
            let records: Vec<_> = (0..12)
                .map(|_| {
                    let (to, length) = (next(56), 1 + next(8));
                    let r = record(1 + next(3), 1, next(100), to, length);
                    for i in 0..length {
                        expected[(to + i) as usize] = Some((r.source, r.source_offset + i));
                    }
                    r
                })
                .collect();
            let mut actual = [None; 64];
            for r in merge(&records) {
                for i in 0..r.length {
                    let byte = &mut actual[(r.destination_offset + i) as usize];
                    assert!(byte.is_none());
                    *byte = Some((r.source, r.source_offset + i));
                }
            }
            assert_eq!(actual, expected);
        }
    }

    #[test]
    fn refresh_payloads_are_checked() {
        let bytes = |words: [u64; 5]| -> Vec<u8> {
            words.into_iter().flat_map(u64::to_le_bytes).collect()
        };
        let good = bytes([3, 4, 8, 12, 16]);
        assert_eq!(parse(1, &good).unwrap(), [record(3, 4, 8, 12, 16)]);
        assert!(parse(0, &[]).unwrap().is_empty());
        assert!(parse(2, &good).is_err());
        assert!(parse(0, &good).is_err());
        assert!(parse(1, &good[..39]).is_err());
        assert!(parse(u64::MAX, &good).is_err());
        for words in [
            [3, 4, 2, 12, 16],
            [3, 4, 8, 13, 16],
            [3, 4, 8, 12, 0],
            [3, 4, u64::MAX - 3, 12, 16],
            [3, 4, 8, u64::MAX - 3, 16],
        ] {
            assert!(parse(1, &bytes(words)).is_err());
        }
        // Odd lengths only at the end of the destination.
        assert!(check(&same(8, 7), 100, 15).is_ok());
        assert!(check(&same(8, 7), 100, 16).is_err());
        assert!(check(&same(8, 8), 15, 100).is_err());
        assert!(check(&same(8, 8), 100, 15).is_err());
    }

    #[test]
    fn written_slots_move_every_binding_of_the_buffer() {
        use rt::BindingAccess::{ReadOnly, ReadWrite, WriteOnly};
        let writes = written_slots(
            vec![(0, ReadOnly), (1, WriteOnly), (2, ReadWrite), (31, ReadWrite)],
            vec![(1, Some((16, 8))), (2, None)],
        );
        assert_eq!(writes, [(1, Some((16, 8))), (2, None)]);
        assert_eq!(reached(100, Some((-32, 16)), 200), (68, 84));
        assert_eq!(reached(8, Some((-32, 16)), 200), (0, 0));
        assert_eq!(reached(100, Some((0, u64::MAX)), 200), (100, 200));
        assert_eq!(reached(100, None, 200), (0, 200));

        let mut e = Encoding::default();
        e.bind(0, 0, Some((7, 0, 4)));
        e.bind(0, 1, Some((7, 64, 4)));
        e.bind(1, 0, Some((8, 0, 4)));
        assert!(e.work(|_| 256).is_empty());
        e.pipeline(0, writes);
        let rebound: Vec<_> = e
            .work(|_| 256)
            .iter()
            .map(|r| (r.stage, r.index, r.buffer, r.offset))
            .collect();
        assert_eq!(rebound, [(0, 0, 7, 0), (0, 1, 7, 64)]);
        assert!(e.written(7) && !e.written(8));
        // Once is enough.
        assert!(e.work(|_| 256).is_empty());
        assert_eq!(e.end(), [record(7, 7, 80, 80, 8)]);
        assert!(!e.written(7) && e.end().is_empty());
        // A write that is not a slot's, through a texture say, moves the slots too.
        e.bind(2, 3, Some((9, 8, 0)));
        e.wrote(9, 0, 4);
        assert_eq!(e.work(|_| 256).len(), 1);
    }

    #[test]
    fn environment_decides_where_twins_exist() {
        assert!(allowed(None, false) && !allowed(None, true) && !allowed(Some("0"), false));
        assert!(allowed(Some("1"), false) && !allowed(Some("1"), true));
        assert!(allowed(Some("force"), true));
    }
}

// On the Mac's GPU, with twins forced although its memory is unified: a twin is then a second
// buffer all the same, so what reaches the shaders shows which side they read.
#[cfg(all(test, target_os = "macos"))]
mod gpu {
    use super::*;
    use crate::events::tests::read_record;
    use crate::wire::{u64le, COMMAND};
    use std::os::unix::net::UnixStream;

    const SHADERS: &str = "#include <metal_stdlib>
using namespace metal;
kernel void copy_slot(device uint *out [[buffer(0)]], const device uint *in [[buffer(1)]],
    uint i [[thread_position_in_grid]]) { out[i] = in[i]; }
struct Source { const device uint *in; };
kernel void copy_address(device uint *out [[buffer(0)]], constant Source &source [[buffer(1)]],
    uint i [[thread_position_in_grid]]) { out[i] = source.in[i]; }
kernel void bump(device uint *words [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    words[i] += 1;
}
// Writes below the pointer it is bound at.
kernel void below(device uint *words [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    words[int(i) - 16] += 1;
}
vertex float4 corner(uint i [[vertex_id]], const device float2 *positions [[buffer(0)]]) {
    return float4(positions[i], 0, 1);
}
fragment float4 white() { return float4(1); }
";

    fn library() -> Result<Vec<u8>> {
        let dir = std::env::temp_dir().join(format!("ready-twin-{}", std::process::id()));
        std::fs::create_dir_all(&dir)?;
        std::fs::write(dir.join("t.metal"), SHADERS)?;
        let built = std::process::Command::new("/usr/bin/xcrun")
            .args(["metal", "-std=metal3.0", "t.metal", "-o", "t.metallib"])
            .current_dir(&dir)
            .status()?
            .success();
        let bytes = std::fs::read(dir.join("t.metallib"));
        std::fs::remove_dir_all(dir)?;
        if !built {
            return Err("test shaders did not compile".into());
        }
        Ok(bytes?)
    }

    fn record(op: u32, stage: u32, args: &[u64]) -> [u8; COMMAND] {
        let mut record = [0; COMMAND];
        record[..4].copy_from_slice(&op.to_le_bytes());
        record[4..8].copy_from_slice(&stage.to_le_bytes());
        for (word, arg) in record[8..].chunks_exact_mut(8).zip(args) {
            word.copy_from_slice(&arg.to_le_bytes());
        }
        record
    }

    fn slot(index: u64, buffer: u64) -> [u8; COMMAND] {
        record(6, 0, &[index, buffer, 0, u64::MAX])
    }

    fn dispatch(words: u64) -> [u8; COMMAND] {
        record(9, 1, &[words, 1, 1, 64, 1, 1])
    }

    struct Bench {
        r: Renderer,
        game: UnixStream,
        serial: u64,
        /// copy_slot, copy_address, bump
        pipelines: [u64; 3],
        draw: u64,
        shaders: u64,
    }

    impl Bench {
        /// A shared buffer of words, each `seed` plus its index.
        fn shared(&mut self, words: u64, seed: u32) -> Result<u64> {
            let (id, reply) = self.r.call(3, &[words * 4, 0], &[])?;
            assert_ne!(u64le(&reply), 0, "not shared");
            self.fill(id, seed);
            Ok(id)
        }

        fn words(&self, id: u64) -> &mut [u32] {
            let buffer = self.r.buffer(id).unwrap();
            let host = buffer.contents().expect("unmapped test buffer").as_ptr();
            // SAFETY: the whole mapped buffer; the test orders its accesses with the GPU.
            unsafe {
                std::slice::from_raw_parts_mut(host.cast(), buffer.length() as usize / 4)
            }
        }

        fn fill(&mut self, id: u64, seed: u32) {
            for (i, word) in self.words(id).iter_mut().enumerate() {
                *word = seed + i as u32;
            }
        }

        fn twin(&mut self, id: u64) -> Result<u64> {
            let address = self.r.call(67, &[id], &[])?.0;
            assert_ne!(address, 0, "no twin");
            assert_ne!(address, self.r.buffer(id)?.gpu_address());
            assert_eq!(self.r.call(67, &[id], &[])?.0, address);
            assert_eq!(self.r.call(24, &[id, 1], &[])?.0, address);
            Ok(address)
        }

        /// (source, destination, source offset, destination offset, length)
        fn refresh(&mut self, records: &[[u64; 5]]) -> Result<()> {
            let payload: Vec<u8> = records
                .iter()
                .flatten()
                .flat_map(|w| w.to_le_bytes())
                .collect();
            self.r.call(68, &[records.len() as u64], &payload).map(drop)
        }

        fn whole(&mut self, id: u64) -> Result<()> {
            let length = self.r.buffer(id)?.length();
            self.refresh(&[[id, id, 0, 0, length]])
        }

        fn post(&mut self, records: &[[u8; COMMAND]], blob: &[u8]) -> Result<u64> {
            self.serial += 1;
            let mut payload = records.concat();
            payload.extend_from_slice(blob);
            let head = [records.len() as u64, 2, self.serial];
            self.r.call(12, &head, &payload)?;
            Ok(self.serial)
        }

        fn wait(&mut self, serial: u64) -> Result<()> {
            self.r.flush();
            loop {
                let record = read_record(&mut self.game).ok_or("lost completion")?;
                if record.1 == serial {
                    assert_eq!(record.0, 1, "{}", String::from_utf8_lossy(&record.4));
                    return Ok(());
                }
            }
        }

        fn run(&mut self, records: &[[u8; COMMAND]], blob: &[u8]) -> Result<()> {
            let serial = self.post(records, blob)?;
            self.wait(serial)
        }

        /// A compute pass that copies `source` through its slot, then through its address.
        fn copies(&self, slot_out: u64, address_out: u64, source: u64) -> Result<Vec<[u8; COMMAND]>> {
            let words = self.r.buffer(source)?.length() / 4;
            Ok(vec![
                record(1, 0, &[]),
                record(5, 0, &[self.pipelines[0]]),
                slot(0, slot_out),
                slot(1, source),
                dispatch(words),
                record(5, 0, &[self.pipelines[1]]),
                slot(0, address_out),
                record(7, 0, &[1, 0, 8, u64::MAX]),
                record(27, 0, &[source, 1]),
                dispatch(words),
                record(4, 0, &[]),
            ])
        }

        fn address(&mut self, id: u64) -> Result<[u8; 8]> {
            Ok(self.r.call(24, &[id, 1], &[])?.0.to_le_bytes())
        }

        fn read_both(&mut self, source: u64) -> Result<[Vec<u32>; 2]> {
            let words = self.r.buffer(source)?.length() / 4;
            let out = [self.shared(words, 0)?, self.shared(words, 0)?];
            let address = self.address(source)?;
            let records = self.copies(out[0], out[1], source)?;
            self.run(&records, &address)?;
            let result = out.map(|id| self.words(id).to_vec());
            for id in out {
                self.r.call(11, &[id], &[])?;
            }
            Ok(result)
        }
    }

    fn counted(seed: u32, words: u64) -> Vec<u32> {
        (0..words as u32).map(|i| seed + i).collect()
    }

    fn stale_and_fresh(b: &mut Bench) -> Result<()> {
        const N: u64 = 4096;
        let input = b.shared(N, 100)?;
        b.twin(input)?;
        b.whole(input)?;
        let [slot, address] = b.read_both(input)?;
        assert_eq!(slot, counted(100, N));
        assert_eq!(address, counted(100, N));
        // The CPU changes everything and names the first half only.
        b.fill(input, 9000);
        b.refresh(&[[input, input, 0, 0, N * 2]])?;
        for actual in b.read_both(input)? {
            assert_eq!(actual[..N as usize / 2], counted(9000, N / 2));
            // Really stale: the shader reads the twin.
            assert_eq!(actual[N as usize / 2..], counted(100 + N as u32 / 2, N / 2));
        }
        // Bytes of another shared buffer, as from the arena of hot pages.
        let arena = b.shared(64, 7)?;
        b.refresh(&[[arena, input, 64, 0, 64]])?;
        let [actual, _] = b.read_both(input)?;
        assert_eq!(actual[..16], counted(7 + 16, 16));
        assert_eq!(actual[16..32], counted(9016, 16));
        // An upload to the master is a change of the CPU's too.
        let bytes: Vec<u8> = [5u32; 16].iter().flat_map(|w| w.to_le_bytes()).collect();
        b.r.call(4, &[input, 0, 64], &bytes)?;
        assert_eq!(b.read_both(input)?[0][..16], [5; 16]);
        // Many ranges go in one pass, with a barrier pair and not one every few.
        let records: Vec<_> = (0..N / 32)
            .map(|i| [input, input, i * 128, i * 128, 64])
            .collect();
        b.whole(input)?;
        b.fill(input, 100);
        b.whole(input)?;
        b.read_both(input)?;
        b.fill(input, 50_000);
        b.refresh(&records)?;
        let before = b.r.device.counters().metrics().blit_barriers;
        b.r.refresh_now()?;
        let barriers = b.r.device.counters().metrics().blit_barriers - before;
        assert!(barriers <= 2, "{barriers} barriers for one pass");
        let [actual, _] = b.read_both(input)?;
        for (i, &word) in actual.iter().enumerate() {
            let seed = if i % 32 < 16 { 50_000 } else { 100 };
            assert_eq!(word, seed + i as u32, "word {i}");
        }
        // A submission that does not encode still leaves its records executed.
        b.fill(input, 60_000);
        b.whole(input)?;
        let failed = b.post(&[record(99, 0, &[])], &[])?;
        b.r.flush();
        let outcome = read_record(&mut b.game).ok_or("lost completion")?;
        assert_eq!((outcome.0, outcome.1), (2, failed));
        b.fill(input, 70_000);
        assert_eq!(b.read_both(input)?[0], counted(60_000, N));
        // Records for a buffer that has gone, or that has no twin, are ignored.
        let plain = b.shared(64, 1)?;
        b.refresh(&[[input, plain, 0, 0, 64]])?;
        b.whole(input)?;
        b.r.call(11, &[input], &[])?;
        b.refresh(&[[input, input, 0, 0, 64]])?;
        // A source that goes is read first.
        let other = b.shared(64, 0)?;
        b.twin(other)?;
        b.refresh(&[[plain, other, 0, 0, 256]])?;
        b.r.call(11, &[plain], &[])?;
        assert_eq!(b.read_both(other)?[0], counted(1, 64));
        assert!(b.refresh(&[[other, other, 0, 0, 260]]).is_err());
        b.r.call(11, &[other], &[])?;
        Ok(())
    }

    fn writes_in_encoders(b: &mut Bench) -> Result<()> {
        const N: u64 = 1024;
        let data = b.shared(N, 10)?;
        b.twin(data)?;
        b.whole(data)?;
        let [before, after, next] = [b.shared(N, 0)?, b.shared(N, 0)?, b.shared(N, 0)?];
        let address = b.address(data)?;
        let [copy, by_address, bump] = b.pipelines;
        b.run(
            &[
                record(1, 0, &[]),
                record(5, 0, &[copy]),
                slot(0, before),
                slot(1, data),
                dispatch(N),
                record(5, 0, &[bump]),
                slot(0, data),
                dispatch(N),
                // Slot 1 still holds the buffer, bound before the write.
                record(5, 0, &[copy]),
                slot(0, after),
                dispatch(N),
                record(4, 0, &[]),
                record(1, 0, &[]),
                record(5, 0, &[by_address]),
                slot(0, next),
                record(7, 0, &[1, 0, 8, u64::MAX]),
                record(27, 0, &[data, 1]),
                dispatch(N),
                record(4, 0, &[]),
            ],
            &address,
        )?;
        assert_eq!(b.words(before), counted(10, N));
        assert_eq!(b.words(after), counted(11, N));
        assert_eq!(b.words(next), counted(11, N));

        // Fill and copy into a twinned buffer, then read it by address and by slot.
        let source = b.shared(N, 3000)?;
        let records = [
            record(3, 0, &[]),
            record(13, 0, &[data, 0, 64, 7]),
            record(12, 0, &[source, 0, data, 64, 64]),
            record(4, 0, &[]),
        ];
        b.run(&records, &[])?;
        for actual in b.read_both(data)? {
            assert_eq!(actual[..16], [0x0707_0707; 16]);
            assert_eq!(actual[16..32], counted(3000, 16));
            assert_eq!(actual[32..], counted(43, N - 32));
        }
        // A blit reads the master, which the twin may be behind.
        b.fill(data, 400);
        let out = b.shared(N, 0)?;
        let records = [
            record(3, 0, &[]),
            record(12, 0, &[data, 0, out, 0, N * 4]),
            record(4, 0, &[]),
        ];
        b.run(&records, &[])?;
        assert_eq!(b.words(out), counted(400, N));
        Ok(())
    }

    // Metal orders the dispatches of a serial encoder, however they reach memory.
    fn writes_then_addresses(b: &mut Bench) -> Result<()> {
        const N: u64 = 1024;
        let [_, by_address, bump] = b.pipelines;
        let data = b.shared(N, 10)?;
        b.twin(data)?;
        b.whole(data)?;
        let out = [b.shared(N, 0)?, b.shared(N, 0)?];
        let address = b.address(data)?;
        // What the reader needs is set ahead of the write, and has to outlive the new encoder.
        let records = [
            record(1, 0, &[]),
            record(7, 0, &[1, 0, 8, u64::MAX]),
            record(27, 0, &[data, 1]),
            record(5, 0, &[bump]),
            slot(0, data),
            dispatch(N),
            record(5, 0, &[by_address]),
            slot(0, out[0]),
            dispatch(N),
            // And again, after the first new encoder.
            record(5, 0, &[bump]),
            slot(0, data),
            dispatch(N),
            record(5, 0, &[by_address]),
            slot(0, out[1]),
            dispatch(N),
            record(4, 0, &[]),
        ];
        b.run(&records, &address)?;
        assert_eq!(b.words(out[0]), counted(11, N));
        assert_eq!(b.words(out[1]), counted(12, N));

        // The same under useHeap: alone.
        let heap = b.r.call(25, &[1 << 20, 0, 0], &[])?.0;
        let held = b.r.call(27, &[heap, u64::MAX, N * 4, 0], &[])?.0;
        b.fill(held, 30);
        b.twin(held)?;
        b.whole(held)?;
        let address = b.address(held)?;
        let records = [
            record(1, 0, &[]),
            record(28, 0, &[heap]),
            record(5, 0, &[bump]),
            slot(0, held),
            dispatch(N),
            record(5, 0, &[by_address]),
            slot(0, out[0]),
            record(7, 0, &[1, 0, 8, u64::MAX]),
            dispatch(N),
            record(4, 0, &[]),
        ];
        b.run(&records, &address)?;
        assert_eq!(b.words(out[0]), counted(31, N));

        // A write below the bound offset reaches the twin as well.
        let other = b.shared(64, 100)?;
        b.twin(other)?;
        b.whole(other)?;
        let below = b.r.call(9, &[b.shaders], b"below")?.0;
        let records = [
            record(1, 0, &[]),
            record(5, 0, &[below]),
            record(6, 0, &[0, other, 64, u64::MAX]),
            dispatch(16),
            record(4, 0, &[]),
        ];
        b.run(&records, &[])?;
        assert_eq!(b.words(other)[..16], counted(101, 16));
        assert_eq!(b.read_both(other)?[1][..16], counted(101, 16));
        for id in [data, held, heap, other].into_iter().chain(out) {
            b.r.call(11, &[id], &[])?;
        }
        Ok(())
    }

    // Records are executed between the work before them and the work after them, none waited
    // for. Large buffers keep the earlier work running while the later is encoded.
    fn order(b: &mut Bench) -> Result<()> {
        const N: u64 = 1 << 20;
        let data = b.shared(N, 1)?;
        b.twin(data)?;
        b.whole(data)?;
        let newer = b.shared(N, 5_000_000)?;
        let outs = [b.shared(N, 0)?, b.shared(N, 0)?, b.shared(N, 0)?];
        let spare = b.shared(N, 0)?;
        let address = b.address(data)?;
        let records = b.copies(spare, outs[0], data)?;
        b.post(&records, &address)?;
        b.refresh(&[[newer, data, 0, 0, N * 4]])?;
        let records = b.copies(spare, outs[1], data)?;
        b.post(&records, &address)?;
        // A GPU write to the master, then a record that reads the master: it sees the write.
        let [_, _, bump] = b.pipelines;
        let records = [
            record(1, 0, &[]),
            record(5, 0, &[bump]),
            slot(0, data),
            dispatch(N),
            record(4, 0, &[]),
        ];
        b.post(&records, &[])?;
        b.whole(data)?;
        let records = b.copies(spare, outs[2], data)?;
        let last = b.post(&records, &address)?;
        b.wait(last)?;
        assert!(b.words(outs[0]) == counted(1, N));
        assert!(b.words(outs[1]) == counted(5_000_000, N));
        // The master still held the first values when the GPU added one to them.
        assert!(b.words(outs[2]) == counted(2, N));
        for id in [data, newer, spare].into_iter().chain(outs) {
            b.r.call(11, &[id], &[])?;
        }
        Ok(())
    }

    // Buffers of a shared heap, reached by address under useHeap: alone.
    fn heap(b: &mut Bench) -> Result<()> {
        let heap = b.r.call(25, &[8 << 20, 0, 0], &[])?.0;
        let (data, reply) = b.r.call(27, &[heap, u64::MAX, 256, 0], &[])?;
        assert_ne!(u64le(&reply[16..]), 0, "heap not shared");
        b.fill(data, 21);
        b.twin(data)?;
        b.whole(data)?;
        let out = b.shared(64, 0)?;
        // A large heap buffer's twin takes a block of its own, and gives it back.
        let large = b.r.call(27, &[heap, u64::MAX, 2 << 20, 0], &[])?.0;
        b.twin(large)?;
        b.r.call(11, &[large], &[])?;
        let address = b.address(data)?;
        let [_, by_address, _] = b.pipelines;
        b.run(
            &[
                record(1, 0, &[]),
                record(5, 0, &[by_address]),
                record(28, 0, &[heap]),
                slot(0, out),
                record(7, 0, &[1, 0, 8, u64::MAX]),
                dispatch(64),
                record(4, 0, &[]),
            ],
            &address,
        )?;
        assert_eq!(b.words(out), counted(21, 64));
        b.r.call(11, &[data], &[])?;
        b.r.call(11, &[heap], &[])?;
        Ok(())
    }

    // Vertex data, indices and indirect arguments come from the twins.
    fn draws(b: &mut Bench) -> Result<()> {
        let vertices = b.shared(6, 0)?;
        let indices = b.shared(3, 0)?;
        let arguments = b.shared(5, 0)?;
        let groups = b.shared(3, 0)?;
        for (i, v) in [-1f32, -1., 3., -1., -1., 3.].iter().enumerate() {
            b.words(vertices)[i] = v.to_bits();
        }
        b.words(indices).copy_from_slice(&[0, 1, 2]);
        b.words(arguments).copy_from_slice(&[3, 1, 0, 0, 0]);
        b.words(groups).copy_from_slice(&[1, 1, 1]);
        for id in [vertices, indices, arguments, groups] {
            b.twin(id)?;
            b.whole(id)?;
        }
        let image = b.r.call(6, &[8, 8, 70, 5, 2], &[])?.0;
        let out = b.shared(64, 0)?;
        let counted_out = b.shared(64, 0)?;
        let input = b.shared(64, 300)?;
        let [copy, ..] = b.pipelines;
        let draw = b.draw;
        let records = [
            record(2, 0, &[image, 2, 1]),
            record(5, 0, &[draw]),
            record(6, 1, &[0, vertices, 0, u64::MAX]),
            record(40, 0, &[3, 1, indices, 0, arguments, 0]),
            record(4, 0, &[]),
            record(3, 0, &[]),
            record(14, 0, &[image, 0, 0, 8, 8, out, 0, 32]),
            record(4, 0, &[]),
            record(1, 0, &[]),
            record(5, 0, &[copy]),
            slot(0, counted_out),
            slot(1, input),
            record(38, 0, &[groups, 0, 64, 1, 1]),
            record(4, 0, &[]),
        ];
        // Records read the master when they run: run them before it changes. Early copies go
        // with a submission, so an empty one and not a bare refresh.
        b.run(&[], &[])?;
        // The masters now draw and dispatch nothing: what happens comes from the twins.
        for id in [vertices, indices, arguments, groups] {
            b.words(id).fill(0);
        }
        b.run(&records, &[])?;
        assert_eq!(b.words(out), [u32::MAX; 64]);
        assert_eq!(b.words(counted_out), counted(300, 64));
        // Refreshed one at a time, each empties the draw. The values put back are floats of
        // the corners, the indices and the argument record.
        let corners = [-1f32, -1., 3., -1., -1., 3.].map(f32::to_bits);
        let good: [(u64, &[u32]); 3] = [
            (vertices, &corners),
            (indices, &[0, 1, 2]),
            (arguments, &[3, 1, 0, 0, 0]),
        ];
        for (id, values) in good {
            b.words(id).fill(0);
            b.whole(id)?;
            b.words(out).fill(1);
            b.run(&records, &[])?;
            assert_eq!(b.words(out), [0; 64], "stale side drawn after refresh of {id}");
            b.words(id).copy_from_slice(values);
            b.whole(id)?;
            b.run(&records, &[])?;
            assert_eq!(b.words(out), [u32::MAX; 64], "not drawn after refresh of {id}");
        }
        b.words(groups).fill(0);
        b.whole(groups)?;
        b.words(counted_out).fill(0);
        b.run(&records, &[])?;
        assert_eq!(b.words(counted_out), [0; 64]);
        Ok(())
    }

    /// A hot page's record taken while its twin is young is still in a command buffer when the
    /// next record of the same range arrives.
    fn young_then_early(b: &mut Bench) -> Result<()> {
        const N: u64 = 4096;
        let input = b.shared(N, 100)?;
        let slots = [b.shared(N, 5000)?, b.shared(N, 7000)?];
        b.run(&[], &[])?;
        b.twin(input)?;
        // The submission the twin waits for, committed and not yet sent.
        let born = b.post(&[], &[])?;
        let first = b.r.test_last().ok_or("no command buffer")?;
        // The CPU's bytes and the hot page's copy of them agree at each collect.
        b.fill(input, 5000);
        b.refresh(&[[slots[0], input, 0, 0, N * 4]])?;
        b.post(&[], &[])?;
        // Only the first is sent: the one with the graphics copy stays behind.
        b.r.queue.send_now(&first);
        while read_record(&mut b.game).ok_or("lost completion")?.1 != born {}
        b.fill(input, 7000);
        b.refresh(&[[slots[1], input, 0, 0, N * 4]])?;
        let [actual, _] = b.read_both(input)?;
        assert_eq!(actual, counted(7000, N), "an older graphics copy ran over a newer one");
        Ok(())
    }

    /// Run by the Apple fixture.
    pub(crate) fn exercise(mut r: Renderer) -> Result<()> {
        extern "C" {
            static bootstrap_port: u32;
            fn bootstrap_check_in(bootstrap: u32, name: *const u8, port: *mut u32) -> i32;
            static mach_task_self_: u32;
            fn mach_port_set_attributes(
                task: u32,
                port: u32,
                flavor: i32,
                info: *const u32,
                count: u32,
            ) -> i32;
        }
        let game = r.open_test_session()?;
        // A receive right of our own: the few block messages just queue.
        let name = format!("app.ready.test.twin.{}\0", std::process::id());
        let mut port = 0;
        // SAFETY: a NUL-terminated name and a writable port.
        let registered = unsafe { bootstrap_check_in(bootstrap_port, name.as_ptr(), &mut port) };
        assert_eq!(registered, 0);
        // Nothing reads the block messages: let more than the usual five queue.
        // SAFETY: MACH_PORT_LIMITS_INFO, one word, of our receive right.
        let limited = unsafe { mach_port_set_attributes(mach_task_self_, port, 1, &1024, 1) };
        assert_eq!(limited, 0);
        assert_eq!(r.call(60, &[78], &name.as_bytes()[..name.len() - 1])?.0, 1);
        let shaders = r.call(2, &[], &library()?)?.0;
        let pipelines = [
            r.call(9, &[shaders], b"copy_slot")?.0,
            r.call(9, &[shaders], b"copy_address")?.0,
            r.call(9, &[shaders], b"bump")?.0,
        ];
        let draw = r.call(10, &[shaders, shaders, 6, 70], b"cornerwhite")?.0;
        let mut b = Bench {
            r,
            game,
            serial: 0,
            pipelines,
            draw,
            shaders,
        };

        // Where memory is unified there are none unless forced.
        let plain = b.shared(64, 0)?;
        b.r.twins.allowed = false;
        assert_eq!(b.r.call(67, &[plain], &[])?.0, 0);
        b.r.twins.allowed = true;
        let private = b.r.call(3, &[256, 2], &[])?.0;
        assert!(b.r.call(67, &[private], &[]).is_err());

        // First, while the queue still sends each submission by itself.
        young_then_early(&mut b)?;
        stale_and_fresh(&mut b)?;
        writes_in_encoders(&mut b)?;
        writes_then_addresses(&mut b)?;
        order(&mut b)?;
        heap(&mut b)?;
        draws(&mut b)?;
        eprintln!("READY_NATIVE_METAL verified twins");
        Ok(())
    }
}
#[cfg(all(test, target_os = "macos"))]
pub(crate) use gpu::exercise;
