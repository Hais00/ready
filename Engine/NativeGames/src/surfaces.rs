// SPDX-License-Identifier: GPL-3.0-only
//! How color and depth surfaces are made and used, and what the blit encoders copy.
//!
//! Opt-in: a file `surfaces` in the profile directory at renderer start. It only reads the command
//! records that were already encoded, so it changes nothing that is rendered. Lines go to
//! `surfaces-PID.txt`: `texture` as each one is made, and every ten seconds a block of what was
//! seen since the last one, so the blocks add up to the run.
//!
//! - `pass`: a distinct render pass shape (attachments, load and store actions, clear values,
//!   the depth states of its draws), how often it was encoded and its draws. `z=less+w` is compare and depth write,
//!   `+s` a stencil test, `+b` a depth bias.
//! - `use`: a texture, as attachment (A), read by a shader (S) or bound to a slot a shader writes
//!   (W), and how often it went from one to another inside a submission. Views count as their
//!   parent. Textures reached only through argument buffers show when a `useResource` names them.
//! - `blit`: a distinct copy, by command and by what source and destination are. `mapped` is a
//!   buffer in memory the CPU sees (host memory on a discrete card), `private` is video memory,
//!   `+twin` has a second copy there. Places count the encoders of a submission from zero.
//! - `blits`: blit encoders by their largest copy and number of commands.
//! - `counter`: how far the runtime's counters moved.
//!
//! Copies the renderer adds itself, to keep twins current, are not commands and are not listed.
use super::*;
use crate::wire::{u32le, u64le, COMMAND};
use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};
use std::io::Write;
use std::sync::atomic::{AtomicU32, Ordering};
use std::time::Instant;

const PERIOD: Duration = Duration::from_secs(10);
/// Bounds: distinct lines of one kind in a block, texture lines and bytes of a run.
const SHAPES: usize = 2048;
const TEXTURES: usize = 32768;
const FILE: usize = 16 << 20;

const ATTACHMENT: u8 = 1;
const SAMPLED: u8 = 2;
const STORAGE: u8 = 4;

#[derive(Default)]
struct Copies {
    count: u64,
    bytes: u64,
    least: u64,
    most: u64,
    first: u32,
    last: u32,
}

impl Copies {
    fn add(&mut self, bytes: u64, place: u32) {
        if self.count == 0 {
            (self.least, self.first) = (bytes, place);
        }
        self.count += 1;
        self.bytes += bytes;
        self.least = self.least.min(bytes);
        self.most = self.most.max(bytes);
        self.first = self.first.min(place);
        self.last = self.last.max(place);
    }
}

#[derive(Default)]
struct Use {
    kinds: u8,
    changes: u64,
    submissions: u64,
}

/// An entry of a bounded table, or none once it is full and the key is new.
fn entry<'a, K: Ord, V: Default>(map: &'a mut BTreeMap<K, V>, key: K) -> Option<&'a mut V> {
    if map.len() >= SHAPES && !map.contains_key(&key) {
        return None;
    }
    Some(map.entry(key).or_default())
}

#[derive(Default)]
struct Tables {
    frames: u64,
    submissions: u64,
    /// Lines of a kind that found no room.
    dropped: u64,
    passes: BTreeMap<String, (u64, u64)>,
    copies: BTreeMap<String, Copies>,
    encoders: BTreeMap<String, Copies>,
    uses: BTreeMap<u64, Use>,
    /// The present submission's textures: last use, and changes of use.
    current: HashMap<u64, (u8, u8, u64)>,
}

impl Tables {
    fn used(&mut self, texture: u64, kind: u8) {
        let (last, kinds, changes) = self.current.entry(texture).or_insert((kind, 0, 0));
        *changes += u64::from(*last != kind);
        *last = kind;
        *kinds |= kind;
    }

    fn end_submission(&mut self) {
        self.submissions += 1;
        for (texture, (_, kinds, changes)) in self.current.drain() {
            match entry(&mut self.uses, texture) {
                Some(u) => {
                    u.kinds |= kinds;
                    u.changes += changes;
                    u.submissions += 1;
                }
                None => self.dropped += 1,
            }
        }
    }

    /// The block's lines. The tables start again.
    fn take(&mut self) -> Vec<String> {
        let mut lines = vec![format!(
            "block frames={} submissions={} dropped={}",
            self.frames, self.submissions, self.dropped
        )];
        for (shape, (count, draws)) in std::mem::take(&mut self.passes) {
            lines.push(format!("pass count={count} draws={draws} {shape}"));
        }
        for (id, u) in std::mem::take(&mut self.uses) {
            let kinds: String = [(ATTACHMENT, 'A'), (SAMPLED, 'S'), (STORAGE, 'W')]
                .iter()
                .filter(|k| u.kinds & k.0 != 0)
                .map(|k| k.1)
                .collect();
            lines.push(format!(
                "use h={id} kinds={kinds} changes={} submissions={}",
                u.changes, u.submissions
            ));
        }
        for (name, table) in [("blit", &mut self.copies), ("blits", &mut self.encoders)] {
            for (shape, c) in std::mem::take(table) {
                lines.push(format!(
                    "{name} count={} bytes={} least={} most={} place={}..{} {shape}",
                    c.count, c.bytes, c.least, c.most, c.first, c.last
                ));
            }
        }
        (self.frames, self.submissions, self.dropped) = (0, 0, 0);
        lines
    }
}

#[derive(Clone, Copy)]
struct Attachment {
    texture: u64,
    slice: u64,
    level: u64,
    load: u64,
    store: u64,
    /// The clear value's words: float bits, or the stencil value.
    clear: [u64; 4],
}

#[derive(Clone, Copy)]
struct Depth {
    compare: u64,
    write: bool,
    stencil: bool,
}

const NO_DEPTH: Depth = Depth {
    compare: 7,
    write: false,
    stencil: false,
};

fn depth_name(d: Depth, bias: bool) -> String {
    const NAMES: [&str; 8] = [
        "never",
        "less",
        "equal",
        "lessequal",
        "greater",
        "notequal",
        "greaterequal",
        "always",
    ];
    let mut name = NAMES[d.compare.min(7) as usize].to_owned();
    for (set, mark) in [(d.write, "+w"), (d.stencil, "+s"), (bias, "+b")] {
        if set {
            name.push_str(mark);
        }
    }
    name
}

#[derive(Default)]
struct Pass {
    size: Option<[u64; 2]>,
    attachments: [Option<Attachment>; 10],
    states: BTreeSet<String>,
    draws: u64,
}

impl Pass {
    fn shape(&self) -> String {
        const LOAD: [&str; 3] = ["dontcare", "load", "clear"];
        let store = |s: u64| match s {
            0 => "dontcare",
            1 => "store",
            _ => "unset",
        };
        let mut shape = match self.size {
            Some([w, h]) => format!("size={w}x{h}"),
            None => "size=attachments".to_owned(),
        };
        for (slot, a) in self.attachments.iter().enumerate() {
            let Some(a) = a else { continue };
            let name = match slot {
                8 => "depth".to_owned(),
                9 => "stencil".to_owned(),
                _ => format!("color{slot}"),
            };
            let mut load = LOAD[a.load.min(2) as usize].to_owned();
            if a.load == 2 {
                // Which values the card clears without writing every pixel is its own rule.
                let value = |word: u64| f32::from_bits(word as u32).to_string();
                let values = match slot {
                    8 => value(a.clear[0]),
                    9 => a.clear[0].to_string(),
                    _ => a.clear.map(value).join(","),
                };
                load.push_str(&format!("({values})"));
            }
            shape.push_str(&format!(
                " {name}=h{}:{}.{}:{load}/{}",
                a.texture,
                a.slice,
                a.level,
                store(a.store),
            ));
        }
        let states: Vec<_> = self.states.iter().map(String::as_str).collect();
        shape.push_str(&format!(" z={}", states.join(",")));
        shape
    }
}

/// What a submission's records have bound.
struct Walk {
    encoders: u32,
    pass: Pass,
    /// Textures bound to compute, vertex and fragment slots.
    bound: [BTreeMap<u64, u64>; 3],
    /// The slots the pipeline reads or writes, per stage.
    accessed: [Vec<(u32, rt::BindingAccess)>; 3],
    depth: Depth,
    bias: bool,
    /// The blit encoder's largest copy, its commands and bytes.
    largest: (u64, String),
    commands: u64,
    bytes: u64,
}

impl Default for Walk {
    fn default() -> Self {
        Self {
            encoders: 0,
            pass: Pass::default(),
            bound: Default::default(),
            accessed: Default::default(),
            depth: NO_DEPTH,
            bias: false,
            largest: (0, String::new()),
            commands: 0,
            bytes: 0,
        }
    }
}

fn buffer_name(r: &Renderer, id: u64) -> String {
    match r.buffers.get(&id) {
        Some(b) => format!(
            "buffer:{}{}",
            if b.raw.contents().is_some() {
                "mapped"
            } else {
                "private"
            },
            if b.twin.is_some() { "+twin" } else { "" },
        ),
        None => "buffer:gone".to_owned(),
    }
}

fn texture_name(r: &Renderer, id: u64) -> String {
    match r.textures.get(&id) {
        Some(t) => format!("texture:h{id}:{:?}", t.raw.descriptor().storage_mode),
        None => "texture:gone".to_owned(),
    }
}

/// A blit command's shape and the bytes it moves.
fn copy(r: &Renderer, op: u32, stage: u32, a: &[u64; 10]) -> Option<(String, u64)> {
    Some(match op {
        12 => (
            format!(
                "copy_buffer src={} dst={}",
                buffer_name(r, a[0]),
                buffer_name(r, a[2])
            ),
            a[4],
        ),
        13 => (format!("fill dst={}", buffer_name(r, a[0])), a[2]),
        14 | 15 => {
            let s = &r.textures.get(&a[0])?.shape;
            let place = s.place(
                a[8].try_into().ok()?,
                a[9].try_into().ok()?,
                a[1].try_into().ok()?,
                a[2].try_into().ok()?,
            );
            let size = [a[3].try_into().ok()?, a[4].try_into().ok()?, 1];
            let [row, rows] = s.region(place, size).ok()?;
            let (texture, buffer) = (texture_name(r, a[0]), buffer_name(r, a[5]));
            let shape = if op == 14 {
                format!("texture_to_buffer src={texture} dst={buffer}")
            } else {
                format!("buffer_to_texture src={buffer} dst={texture}")
            };
            (shape, row.checked_mul(rows)?)
        }
        24 => (
            format!("mipmaps dst={}", texture_name(r, a[0])),
            r.textures.get(&a[0])?.shape.size(),
        ),
        25 => {
            let s = &r.textures.get(&a[0])?.shape;
            let place = s.place(
                a[1].try_into().ok()?,
                a[2].try_into().ok()?,
                a[3].try_into().ok()?,
                a[4].try_into().ok()?,
            );
            let [row, rows] = s.region(place, [stage >> 16, stage & 65535, 1]).ok()?;
            (
                format!(
                    "copy_texture src={} dst={}",
                    texture_name(r, a[0]),
                    texture_name(r, a[5])
                ),
                row.checked_mul(rows)?,
            )
        }
        _ => return None,
    })
}

pub(super) struct Collector {
    out: Option<std::io::BufWriter<std::fs::File>>,
    written: usize,
    since: Instant,
    tables: Tables,
    described: HashSet<u64>,
    counters: HashMap<&'static str, u64>,
}

impl Collector {
    pub(super) fn from_marker() -> Option<std::cell::RefCell<Self>> {
        if !crate::profile::marker(c"surfaces") {
            return None;
        }
        // A process with more than one renderer, as the tests are, numbers the later files.
        static RENDERERS: AtomicU32 = AtomicU32::new(1);
        let (pid, nth) = (
            std::process::id(),
            RENDERERS.fetch_add(1, Ordering::Relaxed),
        );
        let name = match nth {
            1 => format!("surfaces-{pid}.txt"),
            _ => format!("surfaces-{pid}-{nth}.txt"),
        };
        let out = crate::profile::private_file(&name)?;
        Some(std::cell::RefCell::new(Self {
            out: Some(out),
            written: 0,
            since: Instant::now(),
            tables: Tables::default(),
            described: HashSet::new(),
            counters: HashMap::new(),
        }))
    }

    fn line(&mut self, line: &str) {
        let Some(out) = self.out.as_mut() else { return };
        self.written += line.len() + 1;
        if self.written > FILE || writeln!(out, "{line}").is_err() {
            self.out = None;
        }
    }

    fn flush(&mut self) {
        if self.out.as_mut().is_some_and(|out| out.flush().is_err()) {
            self.out = None;
        }
    }

    /// A texture's line, once. `heap` is unknown for one first seen in a command.
    pub(super) fn texture(&mut self, r: &Renderer, id: u64, heap: Option<bool>) {
        let Some(t) = r.textures.get(&id) else { return };
        if self.described.len() >= TEXTURES || !self.described.insert(id) {
            return;
        }
        let d = t.raw.descriptor();
        let root = r.views.root(id);
        let line = format!(
            "texture h={id} type={:?} size={}x{}x{} mips={} layers={} samples={} format={:?} \
             usage={:?} storage={:?} heap={} view_of={}",
            d.texture_type,
            d.width,
            d.height,
            d.depth,
            d.mipmap_level_count,
            d.array_length,
            d.sample_count,
            d.pixel_format,
            d.usage,
            d.storage_mode,
            heap.map_or("?", |h| if h { "yes" } else { "no" }),
            if root == id { 0 } else { root },
        );
        self.line(&line);
    }

    fn used(&mut self, r: &Renderer, id: u64, kind: u8) {
        self.texture(r, id, None);
        self.tables.used(r.views.root(id), kind);
    }

    /// The textures a draw or dispatch reaches through its slots.
    fn accesses(&mut self, r: &Renderer, walk: &Walk, stages: std::ops::Range<usize>) {
        for stage in stages {
            for &(slot, access) in &walk.accessed[stage] {
                if let Some(&id) = walk.bound[stage].get(&u64::from(slot)) {
                    let kind = if access == rt::BindingAccess::ReadOnly {
                        SAMPLED
                    } else {
                        STORAGE
                    };
                    self.used(r, id, kind);
                }
            }
        }
    }

    fn begin_pass(&mut self, r: &Renderer, walk: &mut Walk) {
        let ids: Vec<_> = walk
            .pass
            .attachments
            .iter()
            .flatten()
            .map(|a| a.texture)
            .collect();
        for id in ids {
            self.used(r, id, ATTACHMENT);
        }
        (walk.depth, walk.bias) = (NO_DEPTH, false);
    }

    fn end_encoder(&mut self, walk: &mut Walk) {
        if walk.commands > 0 {
            let shape = format!("commands={} largest: {}", walk.commands, walk.largest.1);
            let place = walk.encoders.saturating_sub(1);
            match entry(&mut self.tables.encoders, shape) {
                Some(c) => c.add(walk.bytes, place),
                None => self.tables.dropped += 1,
            }
        }
        if walk.pass.attachments.iter().any(Option::is_some) || walk.pass.draws > 0 {
            let draws = walk.pass.draws;
            match entry(&mut self.tables.passes, walk.pass.shape()) {
                Some(p) => {
                    p.0 += 1;
                    p.1 += draws;
                }
                None => self.tables.dropped += 1,
            }
        }
        walk.pass = Pass::default();
        walk.bound = Default::default();
        walk.accessed = Default::default();
        (walk.largest, walk.commands, walk.bytes) = ((0, String::new()), 0, 0);
    }

    /// The records of one submission, after the renderer encoded them.
    pub(super) fn submission(&mut self, r: &Renderer, records: &[[u8; COMMAND]]) {
        let mut walk = Walk::default();
        // Slice and level of the next simple render pass.
        let mut place = [0; 4];
        for record in records {
            let op = u32le(record);
            let stage = u32le(&record[4..]);
            let a: [u64; 10] = std::array::from_fn(|i| u64le(&record[8 + i * 8..]));
            match op {
                1 | 3 => walk.encoders += 1,
                26 => place = [a[0], a[1], a[2], a[3]],
                30 if stage < 10 => {
                    walk.pass.attachments[stage as usize] = Some(Attachment {
                        texture: a[0],
                        slice: a[1],
                        level: a[2],
                        load: a[3],
                        store: a[4],
                        clear: [a[5], a[6], a[7], a[8]],
                    });
                }
                31 => {
                    walk.encoders += 1;
                    walk.pass.size = (a[0] != 0).then_some([a[0], a[1]]);
                    self.begin_pass(r, &mut walk);
                }
                2 => {
                    walk.encoders += 1;
                    let color = [a[3], a[4], a[5], a[6]];
                    let depth = [u64::from(stage), 0, 0, 0];
                    for (slot, at, p, clear) in [(0, 0, 0, color), (8, 7, 2, depth)] {
                        walk.pass.attachments[slot] = (a[at] != 0).then_some(Attachment {
                            texture: a[at],
                            slice: place[p],
                            level: place[p + 1],
                            load: a[at + 1],
                            store: a[at + 2],
                            clear,
                        });
                    }
                    place = [0; 4];
                    self.begin_pass(r, &mut walk);
                }
                51 => {
                    if let Some(Some(x)) = walk.pass.attachments.get_mut(a[0] as usize) {
                        x.store = a[1];
                    }
                }
                4 => self.end_encoder(&mut walk),
                5 => {
                    if let Some(state) = r.compute.get(&a[0]) {
                        walk.accessed[0] = state.texture_accesses();
                    }
                    if let Some(state) = r.render.get(&a[0]) {
                        walk.accessed[1] = state.texture_accesses(rt::Stage::Vertex);
                        walk.accessed[2] = state.texture_accesses(rt::Stage::Fragment);
                    }
                }
                8 if stage < 3 => {
                    if a[1] == 0 {
                        walk.bound[stage as usize].remove(&a[0]);
                    } else {
                        walk.bound[stage as usize].insert(a[0], a[1]);
                    }
                }
                27 if stage != 0 => {
                    let kind = if a[1] & 2 != 0 { STORAGE } else { SAMPLED };
                    self.used(r, a[0], kind);
                }
                20 => {
                    walk.depth = Depth {
                        compare: a[0],
                        write: a[1] != 0,
                        stencil: false,
                    }
                }
                32 => {
                    // A face tests or changes the stencil unless it always passes and keeps.
                    let face = |at: usize| a[at] != 7 || a[at + 1] != 0;
                    walk.depth = Depth {
                        compare: a[0],
                        write: a[1] != 0,
                        stencil: face(2) || face(6),
                    };
                }
                49 => walk.bias = a[0] as u32 != 0 || a[1] as u32 != 0,
                9 | 38 => self.accesses(r, &walk, 0..1),
                10 | 11 | 39 | 40 => {
                    walk.pass.draws += 1;
                    walk.pass.states.insert(depth_name(walk.depth, walk.bias));
                    self.accesses(r, &walk, 1..3);
                }
                12..=15 | 24 | 25 => {
                    let Some((shape, bytes)) = copy(r, op, stage, &a) else {
                        continue;
                    };
                    walk.commands += 1;
                    walk.bytes += bytes;
                    if walk.commands == 1 || bytes > walk.largest.0 {
                        walk.largest = (bytes, shape.clone());
                    }
                    let place = walk.encoders.saturating_sub(1);
                    match entry(&mut self.tables.copies, shape) {
                        Some(c) => c.add(bytes, place),
                        None => self.tables.dropped += 1,
                    }
                }
                _ => {}
            }
        }
        self.tables.end_submission();
    }

    pub(super) fn frame(&mut self, r: &Renderer) {
        self.tables.frames += 1;
        if self.since.elapsed() >= PERIOD {
            self.report(r);
        }
    }

    pub(super) fn report(&mut self, r: &Renderer) {
        self.since = Instant::now();
        for line in self.tables.take() {
            self.line(&line);
        }
        let metrics = r.device.counters().metrics();
        for (name, value) in metrics.named() {
            let before = self.counters.insert(name, value).unwrap_or(0);
            if value != before {
                let moved = i128::from(value) - i128::from(before);
                self.line(&format!("counter {name}={moved}"));
            }
        }
        self.flush();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn changes_of_use_are_counted_within_a_submission() {
        let mut t = Tables::default();
        for kind in [ATTACHMENT, ATTACHMENT, SAMPLED, ATTACHMENT] {
            t.used(5, kind);
        }
        t.end_submission();
        t.used(5, STORAGE);
        t.end_submission();
        let lines = t.take();
        assert_eq!(lines[0], "block frames=0 submissions=2 dropped=0");
        assert_eq!(lines[1], "use h=5 kinds=ASW changes=2 submissions=2");
        assert_eq!(t.take().len(), 1);
    }

    #[test]
    fn pass_shapes_name_actions_and_depth_states() {
        let mut pass = Pass {
            size: Some([64, 32]),
            ..Pass::default()
        };
        pass.attachments[8] = Some(Attachment {
            texture: 3,
            slice: 0,
            level: 1,
            load: 2,
            store: 0,
            clear: [u64::from(1f32.to_bits()), 0, 0, 0],
        });
        let less = Depth {
            compare: 1,
            write: true,
            stencil: false,
        };
        pass.states.insert(depth_name(less, true));
        assert_eq!(
            pass.shape(),
            "size=64x32 depth=h3:0.1:clear(1)/dontcare z=less+w+b"
        );
    }

    #[test]
    fn tables_are_bounded_and_copies_summed() {
        let mut t = Tables::default();
        for i in 0..SHAPES {
            entry(&mut t.copies, format!("{i:05}")).unwrap().add(8, 3);
        }
        assert!(entry(&mut t.copies, "one more".to_owned()).is_none());
        entry(&mut t.copies, "00000".to_owned()).unwrap().add(32, 1);
        let lines = t.take();
        assert_eq!(
            lines[1],
            "blit count=2 bytes=40 least=8 most=32 place=1..3 00000"
        );
    }
}
