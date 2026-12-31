// SPDX-License-Identifier: GPL-3.0-only
//! What the GPU reads from memory the game maps, and whether the range is known before the draw.
//!
//! Opt-in: a file `placement` in the profile directory at renderer start. It only reads the command
//! records that were already encoded, so it changes nothing that is rendered. Lines go to
//! `placement-PID.txt` at most every two seconds; `Scripts/placement.py` sums them up. Byte counts
//! are what a copy to video memory would have to move, not traffic that was measured.
use super::*;
use crate::wire::{u32le, u64le, COMMAND};
use std::collections::{BTreeMap, HashMap, HashSet};
use std::io::Write;
use std::time::Instant;

const PERIOD: Duration = Duration::from_secs(2);
const COMPUTE: usize = 0;
const VERTEX: usize = 1;
const FRAGMENT: usize = 2;
const SLOTS: usize = 31;

// Classes of bytes read. The first four can be copied ahead, the next two only to the buffer's end.
const BOUNDED: usize = 0;
const FETCH: usize = 1;
const INDEX: usize = 2;
const INDIRECT: usize = 3;
const OPEN: usize = 4;
const FETCH_OPEN: usize = 5;
const BLIT: usize = 6;
const CLASSES: [&str; 7] = [
    "bounded", "vertex", "index", "indirect", "unbounded", "vertex_open", "blit",
];

/// Byte ranges by buffer, merged only when a total is asked for.
#[derive(Default)]
struct Ranges(Vec<(u64, u64, u64)>);

impl Ranges {
    fn add(&mut self, buffer: u64, start: u64, end: u64) {
        let range = (buffer, start, end);
        if start < end && self.0.last() != Some(&range) {
            self.0.push(range);
        }
    }

    fn merge(&mut self) -> u64 {
        self.0.sort_unstable();
        let mut kept = 0;
        for i in 0..self.0.len() {
            let (buffer, start, end) = self.0[i];
            if kept > 0 && self.0[kept - 1].0 == buffer && self.0[kept - 1].2 >= start {
                self.0[kept - 1].2 = self.0[kept - 1].2.max(end);
            } else {
                self.0[kept] = (buffer, start, end);
                kept += 1;
            }
        }
        self.0.truncate(kept);
        self.0.iter().map(|r| r.2 - r.1).sum()
    }
}

/// Distinct ranges and bind points, per submission and per frame.
#[derive(Default)]
struct Spread {
    submission: Ranges,
    frame: Ranges,
    pairs_submission: HashSet<(u64, u64)>,
    pairs_frame: HashSet<(u64, u64)>,
    bytes_submission: u64,
    bytes_frame: u64,
    sum_pairs_submission: u64,
    sum_pairs_frame: u64,
}

impl Spread {
    fn end_submission(&mut self) {
        self.bytes_submission += self.submission.merge();
        self.frame.0.append(&mut self.submission.0);
        self.sum_pairs_submission += self.pairs_submission.len() as u64;
        self.pairs_submission.clear();
    }

    fn end_frame(&mut self) {
        self.bytes_frame += self.frame.merge();
        self.frame.0.clear();
        self.sum_pairs_frame += self.pairs_frame.len() as u64;
        self.pairs_frame.clear();
    }

    fn take(&mut self) -> [u64; 4] {
        [
            std::mem::take(&mut self.bytes_submission),
            std::mem::take(&mut self.bytes_frame),
            std::mem::take(&mut self.sum_pairs_submission),
            std::mem::take(&mut self.sum_pairs_frame),
        ]
    }
}

#[derive(Default)]
struct SlotStat {
    uses: u64,
    bounded: u64,
    len_min: u64,
    len_max: u64,
    spread: Spread,
}

struct Argument {
    slot: u32,
    writes: bool,
    extent: Option<(i64, u64)>,
}

#[derive(Default)]
struct Pipeline {
    stages: [Vec<Argument>; 3],
    fetches: Vec<(u32, Option<u32>, u32, bool)>,
    reads_unbound: bool,
    writes_unbound: bool,
}

fn arguments(
    accesses: Vec<(u32, rt::BindingAccess)>,
    extents: Vec<(u32, Option<(i64, u64)>)>,
) -> Vec<Argument> {
    extents
        .into_iter()
        .map(|(slot, extent)| Argument {
            slot,
            writes: accesses
                .iter()
                .any(|&(at, access)| at == slot && access != rt::BindingAccess::ReadOnly),
            extent,
        })
        .collect()
}

#[derive(Clone, Copy)]
struct Bind {
    buffer: u64,
    offset: u64,
    stride: u64,
}

/// The shared buffer a record names, if it is one.
fn shared(renderer: &Renderer, id: u64) -> Option<u64> {
    renderer
        .buffers
        .get(&id)
        .filter(|b| b.shared)
        .map(|b| b.raw.length())
}

#[derive(Clone, Copy)]
enum Draw {
    Direct { first: u64, count: u64, instances: u64, base: u64 },
    Indexed { instances: u64, base: u64 },
    Indirect,
}

/// The bytes a vertex fetch can reach, and whether the end is known.
fn fetched(
    bind: Bind,
    (stride, end, per_vertex): (Option<u32>, u32, bool),
    draw: Draw,
    length: u64,
) -> (u64, u64, bool) {
    let stride = stride.map_or(bind.stride, u64::from);
    let records = |first: u64, count: u64| {
        let start = bind.offset.saturating_add(first.saturating_mul(stride));
        let last = first.saturating_add(count.saturating_sub(1));
        let stop = bind
            .offset
            .saturating_add(last.saturating_mul(stride))
            .saturating_add(end.into());
        (start.min(length), stop.min(length), true)
    };
    if stride == 0 {
        return records(0, 1);
    }
    match draw {
        Draw::Direct { first, count, .. } if per_vertex => records(first, count),
        // The step rate is not exposed: as many records as instances is the upper bound.
        Draw::Direct { instances, base, .. } | Draw::Indexed { instances, base } if !per_vertex => {
            records(base, instances)
        }
        _ => (bind.offset.min(length), length, false),
    }
}

#[derive(Default)]
struct Totals {
    frames: u64,
    submissions: u64,
    ops: u64,
    shared_ops: u64,
    unbounded_ops: u64,
    writing_ops: u64,
    unbound_read_ops: u64,
    unbound_write_ops: u64,
    use_resource: u64,
    use_resource_write: u64,
    use_heap: u64,
    barrier_scope: u64,
    barrier_resources: u64,
    fences: u64,
    written_overlap: u64,
    cost: Duration,
}

pub(crate) struct Collector {
    out: Box<dyn Write + Send>,
    began: Instant,
    since: Instant,
    pipelines: HashMap<u64, Pipeline>,
    unbound_pipelines: HashSet<u64>,
    slots: BTreeMap<(usize, u32, bool), SlotStat>,
    binds: BTreeMap<(usize, u32), u64>,
    classes: [Spread; CLASSES.len()],
    /// Everything that could be copied ahead, and everything read, each byte once.
    ahead: Spread,
    all: Spread,
    written: HashSet<u64>,
    declared: HashSet<u64>,
    heaps: HashSet<u64>,
    totals: Totals,
    metrics: HashMap<&'static str, u64>,
}

impl Collector {
    pub fn from_marker() -> Option<std::cell::RefCell<Self>> {
        if !crate::profile::marker(c"placement") {
            return None;
        }
        // The test client makes a second renderer in one process, the check before serving.
        static MADE: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);
        let n = MADE.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        let name = match n {
            0 => format!("placement-{}.txt", std::process::id()),
            n => format!("placement-{}.{n}.txt", std::process::id()),
        };
        let out = crate::profile::private_file(&name)?;
        Some(std::cell::RefCell::new(Self::new(Box::new(out))))
    }

    fn new(mut out: Box<dyn Write + Send>) -> Self {
        let _ = writeln!(out, "renderer version=1");
        let _ = out.flush();
        Self {
            out,
            began: Instant::now(),
            since: Instant::now(),
            pipelines: HashMap::new(),
            unbound_pipelines: HashSet::new(),
            slots: BTreeMap::new(),
            binds: BTreeMap::new(),
            classes: Default::default(),
            ahead: Default::default(),
            all: Default::default(),
            written: HashSet::new(),
            declared: HashSet::new(),
            heaps: HashSet::new(),
            totals: Totals::default(),
            metrics: HashMap::new(),
        }
    }

    /// One read of `[start, end)` of a shared buffer.
    fn read(&mut self, class: usize, buffer: u64, start: u64, end: u64) {
        self.classes[class].submission.add(buffer, start, end);
        self.all.submission.add(buffer, start, end);
        if class < OPEN {
            self.ahead.submission.add(buffer, start, end);
        }
    }

    fn describe(&mut self, renderer: &Renderer, id: u64, compute: bool) {
        if self.pipelines.contains_key(&id) {
            return;
        }
        let mut p = Pipeline::default();
        if compute {
            let Some(state) = renderer.compute.get(&id) else {
                return;
            };
            p.stages[COMPUTE] = arguments(state.buffer_accesses(), state.buffer_extents());
            p.reads_unbound = state.reads_unbound();
            p.writes_unbound = state.writes_unbound();
        } else {
            let Some(state) = renderer.render.get(&id) else {
                return;
            };
            for (at, stage) in [(VERTEX, rt::Stage::Vertex), (FRAGMENT, rt::Stage::Fragment)] {
                p.stages[at] = arguments(state.buffer_accesses(stage), state.buffer_extents(stage));
            }
            p.fetches = state.vertex_fetches();
            p.reads_unbound = state.reads_unbound();
            p.writes_unbound = state.writes_unbound();
        }
        if p.reads_unbound {
            self.unbound_pipelines.insert(id);
        }
        self.pipelines.insert(id, p);
    }

    /// A draw or dispatch with what is bound now.
    fn launch(
        &mut self,
        renderer: &Renderer,
        pipeline: u64,
        stages: std::ops::Range<usize>,
        binds: &[[Option<Bind>; SLOTS]; 3],
        draw: Option<Draw>,
    ) {
        self.totals.ops += 1;
        let Some(p) = self.pipelines.remove(&pipeline) else {
            return;
        };
        let (mut reads, mut open, mut writes) = (false, false, false);
        for stage in stages {
            for argument in &p.stages[stage] {
                let Some(Some(bind)) = binds[stage].get(argument.slot as usize).copied() else {
                    continue;
                };
                let Some(length) = shared(renderer, bind.buffer) else {
                    continue;
                };
                let range = argument.extent.map(|(start, len)| {
                    let from = bind.offset.saturating_add_signed(start);
                    (from.min(length), from.saturating_add(len).min(length))
                });
                let stat = self
                    .slots
                    .entry((stage, argument.slot, argument.writes))
                    .or_default();
                stat.uses += 1;
                if let Some((_, len)) = argument.extent {
                    stat.bounded += 1;
                    stat.len_min = if stat.bounded == 1 { len } else { stat.len_min.min(len) };
                    stat.len_max = stat.len_max.max(len);
                }
                let (from, to) = range.unwrap_or((bind.offset.min(length), length));
                stat.spread.submission.add(bind.buffer, from, to);
                stat.spread.pairs_submission.insert((bind.buffer, bind.offset));
                stat.spread.pairs_frame.insert((bind.buffer, bind.offset));
                if argument.writes {
                    writes = true;
                    self.written.insert(bind.buffer);
                } else {
                    reads = true;
                    open |= range.is_none();
                    let class = if range.is_some() { BOUNDED } else { OPEN };
                    self.read(class, bind.buffer, from, to);
                }
            }
        }
        if let Some(draw) = draw {
            for &(index, stride, end, per_vertex) in &p.fetches {
                let Some(Some(bind)) = binds[VERTEX].get(index as usize).copied() else {
                    continue;
                };
                let Some(length) = shared(renderer, bind.buffer) else {
                    continue;
                };
                let (from, to, known) = fetched(bind, (stride, end, per_vertex), draw, length);
                reads = true;
                open |= !known;
                self.read(if known { FETCH } else { FETCH_OPEN }, bind.buffer, from, to);
            }
        }
        self.totals.shared_ops += u64::from(reads);
        self.totals.unbounded_ops += u64::from(open);
        self.totals.writing_ops += u64::from(writes);
        self.totals.unbound_read_ops += u64::from(p.reads_unbound);
        self.totals.unbound_write_ops += u64::from(p.writes_unbound);
        self.pipelines.insert(pipeline, p);
    }

    /// Read `len` bytes of a buffer a record names, when it is shared.
    fn named(&mut self, renderer: &Renderer, class: usize, id: u64, offset: u64, len: u64) {
        if let Some(length) = shared(renderer, id) {
            let end = offset.saturating_add(len).min(length);
            self.read(class, id, offset.min(length), end);
        }
    }

    /// The records of one submission that encoded successfully.
    pub fn submission(&mut self, renderer: &Renderer, records: &[[u8; COMMAND]]) {
        let start = Instant::now();
        let mut binds = [[None::<Bind>; SLOTS]; 3];
        let mut pipeline = 0;
        for cmd in records {
            let op = u32le(cmd);
            let stage = u32le(&cmd[4..]) as usize;
            let a: [u64; 10] = std::array::from_fn(|i| u64le(&cmd[8 + i * 8..]));
            match op {
                1 | 2 | 4 | 31 => {
                    binds = [[None; SLOTS]; 3];
                    pipeline = 0;
                }
                5 => {
                    pipeline = a[0];
                    let compute = renderer.compute.contains_key(&a[0]);
                    self.describe(renderer, a[0], compute);
                }
                6 | 7 if stage < 3 && (a[0] as usize) < SLOTS => {
                    let bound = (op == 6 && a[1] != 0).then_some(Bind {
                        buffer: a[1],
                        offset: a[2],
                        stride: a[3],
                    });
                    binds[stage][a[0] as usize] = bound;
                    if bound.is_some() && shared(renderer, a[1]).is_some() {
                        *self.binds.entry((stage, a[0] as u32)).or_default() += 1;
                    }
                }
                9 => self.launch(renderer, pipeline, COMPUTE..COMPUTE + 1, &binds, None),
                38 => {
                    self.named(renderer, INDIRECT, a[0], a[1], 12);
                    self.launch(renderer, pipeline, COMPUTE..COMPUTE + 1, &binds, None);
                }
                10 => {
                    let draw = Draw::Direct {
                        first: a[1],
                        count: a[2],
                        instances: a[3],
                        base: a[4],
                    };
                    self.launch(renderer, pipeline, VERTEX..FRAGMENT + 1, &binds, Some(draw));
                }
                11 => {
                    let size = if a[2] == 0 { 2 } else { 4 };
                    self.named(renderer, INDEX, a[3], a[4], a[1].saturating_mul(size));
                    let draw = Draw::Indexed {
                        instances: a[5],
                        base: a[7],
                    };
                    self.launch(renderer, pipeline, VERTEX..FRAGMENT + 1, &binds, Some(draw));
                }
                39 | 40 => {
                    if op == 39 {
                        self.named(renderer, INDIRECT, a[1], a[2], 16);
                    } else {
                        // The count is in memory: the index range has no end.
                        self.named(renderer, FETCH_OPEN, a[2], a[3], u64::MAX);
                        self.named(renderer, INDIRECT, a[4], a[5], 20);
                    }
                    let draw = Some(Draw::Indirect);
                    self.launch(renderer, pipeline, VERTEX..FRAGMENT + 1, &binds, draw);
                }
                12 => {
                    self.named(renderer, BLIT, a[0], a[1], a[4]);
                    self.written.insert(a[2]);
                }
                13 => {
                    self.written.insert(a[0]);
                }
                14 => {
                    self.written.insert(a[5]);
                }
                15 => {
                    if let Some(t) = renderer.textures.get(&a[0]) {
                        let place = t.shape.place(a[8] as u32, a[9] as u32, a[1] as u32, a[2] as u32);
                        if let Ok([_, rows]) = t.shape.region(place, [a[3] as u32, a[4] as u32, 1]) {
                            self.named(renderer, BLIT, a[5], a[6], a[7].saturating_mul(rows));
                        }
                    }
                }
                27 if stage == 0 && shared(renderer, a[0]).is_some() => {
                    self.totals.use_resource += 1;
                    self.declared.insert(a[0]);
                    if a[1] & 2 != 0 {
                        self.totals.use_resource_write += 1;
                        self.written.insert(a[0]);
                    }
                }
                28 => {
                    self.totals.use_heap += 1;
                    self.heaps.insert(a[0]);
                }
                42 | 46 => self.totals.barrier_scope += 1,
                43 => self.totals.barrier_resources += 1,
                36 | 37 => self.totals.fences += 1,
                _ => {}
            }
        }
        self.totals.submissions += 1;
        self.end_submission();
        self.totals.cost += start.elapsed();
        self.report(renderer, false);
    }

    fn end_submission(&mut self) {
        // Copied ahead, these would miss what the same submission writes into the buffer.
        self.ahead.submission.merge();
        self.totals.written_overlap += (self.ahead.submission.0.iter())
            .filter(|r| self.written.contains(&r.0))
            .map(|r| r.2 - r.1)
            .sum::<u64>();
        self.written.clear();
        for spread in self.spreads() {
            spread.end_submission();
        }
    }

    fn spreads(&mut self) -> impl Iterator<Item = &mut Spread> {
        (self.slots.values_mut().map(|s| &mut s.spread))
            .chain(self.classes.iter_mut())
            .chain([&mut self.ahead, &mut self.all])
    }

    pub fn frame(&mut self, renderer: &Renderer) {
        let start = Instant::now();
        self.totals.frames += 1;
        for spread in self.spreads() {
            spread.end_frame();
        }
        self.totals.cost += start.elapsed();
        self.report(renderer, false);
    }

    pub fn report(&mut self, renderer: &Renderer, last: bool) {
        if !last && self.since.elapsed() < PERIOD {
            return;
        }
        let metrics = renderer.device.counters().metrics();
        let mut barriers = String::new();
        for (name, value) in metrics.named().filter(|(n, _)| n.contains("barrier")) {
            let before = self.metrics.insert(name, value).unwrap_or(0);
            if value > before {
                barriers.push_str(&format!(" {name}={}", value - before));
            }
        }
        // Frames of a client that presents nothing: there is no per-frame total then.
        if self.totals.frames == 0 {
            for spread in self.spreads() {
                spread.frame.0.clear();
                spread.pairs_frame.clear();
            }
        }
        if self.write(&barriers).and_then(|()| self.out.flush()).is_err() {
            self.out = Box::new(std::io::sink());
        }
        self.since = Instant::now();
    }

    fn write(&mut self, barriers: &str) -> std::io::Result<()> {
        let t = std::mem::take(&mut self.totals);
        let out = &mut self.out;
        writeln!(
            out,
            "window t={:.1} s={:.3} frames={} submissions={} ops={} shared_ops={} unbounded_ops={} \
             writing_ops={} unbound_read_ops={} unbound_write_ops={} unbound_read_pipelines={} \
             pipelines={} written_overlap={} cost_us={}",
            self.began.elapsed().as_secs_f64(),
            self.since.elapsed().as_secs_f64(),
            t.frames,
            t.submissions,
            t.ops,
            t.shared_ops,
            t.unbounded_ops,
            t.writing_ops,
            t.unbound_read_ops,
            t.unbound_write_ops,
            self.unbound_pipelines.len(),
            self.pipelines.len(),
            t.written_overlap,
            t.cost.as_micros(),
        )?;
        let named = CLASSES.iter().zip(&mut self.classes);
        for (name, spread) in named.chain([(&"ahead", &mut self.ahead), (&"all", &mut self.all)]) {
            let [sub, frame, ..] = spread.take();
            if sub | frame != 0 {
                writeln!(out, "bytes class={name} submission={sub} frame={frame}")?;
            }
        }
        for (&(stage, slot, writes), s) in &mut self.slots {
            let [sub, frame, pairs_sub, pairs_frame] = s.spread.take();
            if s.uses == 0 {
                continue;
            }
            writeln!(
                out,
                "slot stage={} slot={slot} access={} binds={} uses={} bounded={} len_min={} \
                 len_max={} pairs_submission={pairs_sub} pairs_frame={pairs_frame} \
                 bytes_submission={sub} bytes_frame={frame}",
                ["compute", "vertex", "fragment"][stage],
                if writes { "write" } else { "read" },
                self.binds.get(&(stage, slot)).copied().unwrap_or(0),
                s.uses,
                s.bounded,
                s.len_min,
                s.len_max,
            )?;
            (s.uses, s.bounded, s.len_min, s.len_max) = (0, 0, 0, 0);
        }
        self.binds.clear();
        let mut heaps: Vec<_> = self.heaps.drain().collect();
        heaps.sort_unstable();
        let heaps: Vec<_> = heaps.iter().map(u64::to_string).collect();
        writeln!(
            out,
            "declare use_resource={} use_resource_write={} buffers={} use_heap={} heaps={}",
            t.use_resource,
            t.use_resource_write,
            self.declared.len(),
            t.use_heap,
            heaps.join(","),
        )?;
        self.declared.clear();
        writeln!(
            out,
            "barrier encoded_scope={} encoded_resources={} fences={}{barriers}",
            t.barrier_scope, t.barrier_resources, t.fences,
        )
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ranges_count_each_byte_once() {
        let mut r = Ranges::default();
        for (buffer, start, end) in [(1, 0, 16), (1, 8, 24), (2, 0, 4), (1, 100, 100), (1, 24, 30)] {
            r.add(buffer, start, end);
        }
        assert_eq!(r.merge(), 34);
        assert_eq!(r.0, [(1, 0, 30), (2, 0, 4)]);
    }

    #[test]
    fn a_frame_counts_once_what_its_submissions_count_each() {
        let mut spread = Spread::default();
        for pair in [(1, 0), (1, 64)] {
            spread.submission.add(1, 0, 100);
            spread.pairs_submission.insert(pair);
            spread.pairs_frame.insert(pair);
            spread.end_submission();
        }
        spread.end_frame();
        assert_eq!(spread.take(), [200, 100, 2, 2]);
    }

    #[test]
    fn a_fetch_ends_where_the_draw_says() {
        let bind = Bind { buffer: 1, offset: 100, stride: 0 };
        let direct = Draw::Direct { first: 2, count: 3, instances: 5, base: 1 };
        assert_eq!(fetched(bind, (Some(16), 12, true), direct, 1000), (132, 176, true));
        assert_eq!(fetched(bind, (Some(8), 8, false), direct, 1000), (108, 148, true));
        let indexed = Draw::Indexed { instances: 2, base: 0 };
        assert_eq!(fetched(bind, (Some(16), 12, true), indexed, 1000), (100, 1000, false));
        assert_eq!(fetched(bind, (Some(8), 8, false), indexed, 1000), (100, 116, true));
        assert_eq!(fetched(bind, (Some(16), 12, true), Draw::Indirect, 90), (90, 90, false));
        // A stride of zero reads one record whatever the draw.
        assert_eq!(fetched(bind, (None, 12, true), indexed, 1000), (100, 112, true));
    }
}
