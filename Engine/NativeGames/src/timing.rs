// SPDX-License-Identifier: GPL-3.0-only
//! GPU times for the profiler.
//!
//! Row 48, in any profiled session: start and end of one command buffer's GPU execution on the
//! clock of `profile::now`, a = serial << 16 | part.
//!
//! The opt-in mode, a file `encoders` in the profile directory at renderer start, records every
//! encoder of an asynchronous submission into a command buffer of its own, and with a file
//! `dispatches` every compute dispatch, so that the runtime's two timestamps bound each one.
//! Splitting changes what the GPU overlaps and adds a full barrier at every boundary: the sums are
//! upper bounds of what the parts cost, not the frame's time.
//!
//! Row 46 per part: start = commit, end = completion, a = serial << 16 | part, b = GPU ns,
//! c = kind (bits 0-7; 0 empty or several encoders, 1 compute, 2 render, 3 blit) | encoder << 8
//! (16 bits) | draws << 24 (20 bits) | dispatches << 44 (20 bits), d = first pipeline handle.
//! Row 47 per pipeline: a = handle, b = FNV-1a of the function names, c = for compute, maximum
//! threads per threadgroup << 32 | execution width; for render, color attachments | depth << 8 |
//! stencil << 9, d = 1 compute, 2 render. The names are in `pipelines-PID.txt`.
//!
//! With a file `libraries` too, every library is written once as `library-HASH.metallib`, a line
//! names its handle, and each pipeline's line names the libraries of its functions, so that a
//! costly pipeline can be compiled again offline. These files hold the program's own code: they
//! stay in the private profile directory.
use super::*;
use crate::commands::Commands;
use crate::resources::{completion_result, Renderer};
use crate::wire::{u32le, u64le, COMMAND};
use std::collections::HashSet;
use std::fs::File;
use std::io::{BufWriter, Write};
use std::sync::{Arc, Mutex, OnceLock, PoisonError};

type Record = [u8; COMMAND];

/// Command buffers of one submission. Past it, what is left stays together.
const MAX_PARTS: usize = 1024;
/// All parts of a submission are encoded before the first is committed, so the queue must hold
/// them and the submissions still in flight, or `command_buffer` would wait forever.
const LIVE_COMMANDS: u32 = 4 * MAX_PARTS as u32;

struct Mode {
    dispatches: bool,
    libraries: bool,
    names: Mutex<Names>,
}

struct Names {
    file: Option<BufWriter<File>>,
    groups: HashSet<(u64, [u64; 3])>,
    libraries: HashSet<u64>,
}

fn mode() -> Option<&'static Mode> {
    static MODE: OnceLock<Option<Mode>> = OnceLock::new();
    MODE.get_or_init(|| {
        if !crate::profile::marker(c"encoders") {
            return None;
        }
        let name = format!("pipelines-{}.txt", std::process::id());
        Some(Mode {
            dispatches: crate::profile::marker(c"dispatches"),
            libraries: crate::profile::marker(c"libraries"),
            names: Mutex::new(Names {
                file: crate::profile::private_file(&name),
                groups: HashSet::new(),
                libraries: HashSet::new(),
            }),
        })
    })
    .as_ref()
}

pub(crate) fn live_commands(usual: u32) -> u32 {
    match mode() {
        Some(_) => LIVE_COMMANDS,
        None => usual,
    }
}

impl Mode {
    fn line(names: &mut Names, line: std::fmt::Arguments) {
        if let Some(file) = names.file.as_mut() {
            if writeln!(file, "{line}")
                .and_then(|()| file.flush())
                .is_err()
            {
                names.file = None;
            }
        }
    }
}

fn function_hash(names: &[&[u8]]) -> u64 {
    let mut hash = 0xcbf2_9ce4_8422_2325u64;
    for name in names {
        for &byte in name.iter().chain(&[0]) {
            hash = (hash ^ u64::from(byte)).wrapping_mul(0x100_0000_01b3);
        }
    }
    hash
}

fn printable(name: &[u8]) -> String {
    String::from_utf8_lossy(name)
        .chars()
        .map(|c| if c.is_control() { ' ' } else { c })
        .collect()
}

fn describe(kind: u64, id: u64, names: &[&[u8]], summary: u64, detail: std::fmt::Arguments) {
    let Some(mode) = mode() else { return };
    let hash = function_hash(names);
    let now = crate::profile::now();
    crate::profile::record(47, now, now, id, hash, summary, kind);
    let functions: Vec<_> = names
        .iter()
        .filter(|n| !n.is_empty())
        .map(|n| printable(n))
        .collect();
    let mut file = mode.names.lock().unwrap_or_else(PoisonError::into_inner);
    let kind = if kind == 1 { "compute" } else { "render" };
    Mode::line(
        &mut file,
        format_args!(
            "{kind}\t{id}\t{hash:016x}\t{}\t{detail}",
            functions.join("+")
        ),
    );
}

/// What the mode prints of a pipeline, taken where it is created and used once it has a handle.
/// Empty, and free, without the mode.
#[derive(Default)]
pub(crate) struct Named(Option<Box<Labels>>);

#[derive(Default)]
struct Labels {
    names: [Vec<u8>; 2],
    libraries: [u64; 2],
    summary: u64,
    detail: String,
}

/// The library behind handle `handle` is the file of `hash`.
pub(crate) fn library(handle: u64, hash: u64) {
    let Some(mode) = mode().filter(|m| m.libraries && hash != 0) else {
        return;
    };
    let mut names = mode.names.lock().unwrap_or_else(PoisonError::into_inner);
    Mode::line(&mut names, format_args!("library\t{handle}\t{hash:016x}"));
}

/// Writes a library once, and answers its file's hash: 0 without the mode.
pub(crate) fn library_file(bytes: &[u8]) -> u64 {
    let Some(mode) = mode().filter(|m| m.libraries) else {
        return 0;
    };
    let hash = function_hash(&[bytes]);
    let new = {
        let mut names = mode.names.lock().unwrap_or_else(PoisonError::into_inner);
        names.libraries.insert(hash)
    };
    if new {
        if let Some(mut file) = crate::profile::private_file(&format!("library-{hash:016x}.metallib")) {
            let _ = file.write_all(bytes).and_then(|()| file.flush());
        }
    }
    hash
}

pub(crate) fn named(names: [&[u8]; 2], libraries: [u64; 2]) -> Named {
    Named(mode().map(|_| {
        Box::new(Labels {
            names: names.map(<[u8]>::to_vec),
            libraries,
            ..Default::default()
        })
    }))
}

pub(crate) fn targets(named: &mut Named, d: &rt::RenderPipelineDescriptor) {
    let Some(labels) = named.0.as_mut() else {
        return;
    };
    let colors: Vec<_> = d
        .color_attachments
        .iter()
        .flatten()
        .map(|c| c.pixel_format)
        .collect();
    labels.summary = colors.len() as u64
        | u64::from(d.depth_format.is_some()) << 8
        | u64::from(d.stencil_format.is_some()) << 9;
    labels.detail = format!(
        "color={colors:?} depth={:?} stencil={:?}",
        d.depth_format, d.stencil_format
    );
}

pub(crate) fn compute_pipeline(id: u64, state: &rt::ComputePipelineState, named: Named) {
    let Some(labels) = named.0 else { return };
    let (threads, width) = (
        state.max_total_threads_per_threadgroup(),
        state.thread_execution_width(),
    );
    describe(
        1,
        id,
        &[&labels.names[0]],
        u64::from(threads) << 32 | u64::from(width),
        format_args!(
            "max_threads={threads} width={width} libraries={:?}",
            labels.libraries
        ),
    );
}

pub(crate) fn render_pipeline(id: u64, named: Named) {
    let Some(labels) = named.0 else { return };
    describe(
        2,
        id,
        &[&labels.names[0], &labels.names[1]],
        labels.summary,
        format_args!("{} libraries={:?}", labels.detail, labels.libraries),
    );
}

/// The GPU clock is `rt::host_time`, which also counts while the Mac sleeps.
fn on_profile_clock(host: u64, now_host: u64, now: u64) -> u64 {
    host.saturating_sub(now_host.saturating_sub(now))
}

/// Row 48. Only where the runtime pairs the GPU's clock with the host's by clock calibration:
/// without it GPU times are placed by completions, too coarsely to show what lies between them.
pub(crate) fn gpu_row(device: &rt::Device, commands: &rt::CommandBuffer, serial: u64, part: usize) {
    let before = crate::profile::now();
    if before == 0 {
        return;
    }
    static CALIBRATED: OnceLock<bool> = OnceLock::new();
    if !*CALIBRATED.get_or_init(|| device.counters().metrics().calibrations > 0) {
        return;
    }
    let (start, end) = (commands.gpu_start_time(), commands.gpu_end_time());
    if start == 0 || end < start {
        return;
    }
    let host = rt::host_time();
    let now = before + crate::profile::now().saturating_sub(before) / 2;
    crate::profile::record(
        48,
        on_profile_clock(start, host, now),
        on_profile_clock(end, host, now),
        packed_part(serial, part),
        0,
        0,
        0,
    );
}

fn packed_part(serial: u64, part: usize) -> u64 {
    serial << 16 | (part as u64 & 0xffff)
}

fn packed_work(kind: u64, encoder: u64, draws: u64, dispatches: u64) -> u64 {
    const COUNT: u64 = (1 << 20) - 1;
    kind | (encoder & 0xffff) << 8 | draws.min(COUNT) << 24 | dispatches.min(COUNT) << 44
}

/// The records of one command buffer and what they hold.
struct Part<'a> {
    records: Vec<&'a Record>,
    kind: u64,
    encoder: u64,
    draws: u64,
    dispatches: u64,
    pipeline: u64,
}

impl<'a> Part<'a> {
    fn new(kind: u64, encoder: u64) -> Self {
        Part {
            records: Vec::new(),
            kind,
            encoder,
            draws: 0,
            dispatches: 0,
            pipeline: 0,
        }
    }

    fn push(&mut self, record: &'a Record) {
        match u32le(record) {
            5 if self.pipeline == 0 => self.pipeline = u64le(&record[8..]),
            10 | 11 | 39 | 40 => self.draws += 1,
            9 | 38 => self.dispatches += 1,
            _ => {}
        }
        self.records.push(record);
    }
}

fn is_dispatch(record: &Record) -> bool {
    matches!(u32le(record), 9 | 38)
}

/// The slot of compute encoder state that a record sets. A later record of the same slot
/// replaces it; fences and barriers are not state.
fn state_slot(record: &Record) -> Option<(u32, u64, &[u8])> {
    let word = |i: usize| u64le(&record[8 + 8 * i..]);
    match u32le(record) {
        5 => Some((5, 0, &[])),
        // Buffers and inline bytes share the argument indices.
        6 | 7 => Some((6, word(0), &[])),
        op @ (8 | 22) => Some((op, word(0), &[])),
        41 => Some((41, word(1), &[])),
        // Declarations accumulate. Only a repeated one is dropped.
        op @ (27 | 28) => Some((op, 0, record)),
        _ => None,
    }
}

/// One compute encoder, begin and end included, as one encoder per dispatch. Each starts with
/// the state in force after the one before it.
fn split<'a>(group: &[&'a Record], encoder: u64, room: usize, parts: &mut Vec<Part<'a>>) {
    let (begin, end) = (group[0], group[group.len() - 1]);
    let body = &group[1..group.len() - 1];
    let mut left = body.iter().filter(|r| is_dispatch(r)).count();
    let mut state: Vec<&Record> = Vec::new();
    let mut part = Part::new(1, encoder);
    part.push(begin);
    let first = parts.len();
    let mut pipeline = 0;
    for &record in body {
        part.push(record);
        if let Some(slot) = state_slot(record) {
            state.retain(|old| state_slot(old) != Some(slot));
            state.push(record);
            if slot.0 == 5 {
                pipeline = u64le(&record[8..]);
            }
        }
        if !is_dispatch(record) {
            continue;
        }
        // Name the part by the pipeline of its dispatch.
        part.pipeline = pipeline;
        left -= 1;
        if left > 0 && parts.len() - first + 1 < room {
            part.push(end);
            parts.push(part);
            part = Part::new(1, encoder);
            part.push(begin);
            for &record in &state {
                part.push(record);
            }
        }
    }
    part.push(end);
    parts.push(part);
}

/// Cut a command stream after every endEncoding. What precedes an encoder (attachments) goes with
/// it, and whatever is malformed stays in a part, which then fails to encode as the whole would.
fn plan(records: &[Record], dispatches: bool, cap: usize) -> Vec<Part<'_>> {
    let mut parts = Vec::new();
    let mut rest = records;
    let mut encoder = 0;
    while !rest.is_empty() && parts.len() + 1 < cap {
        let length = rest
            .iter()
            .position(|r| u32le(r) == 4)
            .map_or(rest.len(), |i| i + 1);
        let (group, tail) = rest.split_at(length);
        rest = tail;
        let group: Vec<&Record> = group.iter().collect();
        let kind = group
            .iter()
            .find_map(|r| match u32le(*r) {
                1 => Some(1),
                2 | 31 => Some(2),
                3 => Some(3),
                _ => None,
            })
            .unwrap_or(0);
        let whole = u32le(group[0]) == 1 && u32le(group[group.len() - 1]) == 4;
        if dispatches && whole && group.iter().filter(|r| is_dispatch(r)).count() > 1 {
            // One place stays for what follows.
            let room = cap - 1 - parts.len();
            split(&group, encoder, room, &mut parts);
        } else {
            let mut part = Part::new(kind, encoder);
            for record in group {
                part.push(record);
            }
            parts.push(part);
        }
        encoder += 1;
    }
    if !rest.is_empty() || parts.is_empty() {
        let mut part = Part::new(0, encoder);
        for record in rest {
            part.push(record);
        }
        parts.push(part);
    }
    parts
}

#[derive(Clone, Copy, Default)]
struct Work {
    packed: u64,
    pipeline: u64,
}

impl Work {
    fn row(self, commands: &rt::CommandBuffer, committed: u64, serial: u64, part: usize) {
        let ns = commands
            .gpu_end_time()
            .saturating_sub(commands.gpu_start_time());
        let now = crate::profile::now();
        let part = packed_part(serial, part);
        crate::profile::record(46, committed, now, part, ns, self.packed, self.pipeline);
    }
}

#[derive(Default)]
struct Outcome {
    /// GPU start of the first part that has one.
    start: u64,
    error: Option<String>,
}

/// A submission in the opt-in mode: the command buffers ahead of the last, which carries the
/// receipt like the single one of the usual path.
pub(crate) struct Parts {
    serial: u64,
    head: Vec<(rt::CommandBuffer, Work)>,
    last: Work,
    count: usize,
    outcome: Arc<Mutex<Outcome>>,
}

impl Parts {
    /// None where the mode is off or nothing is being recorded.
    pub(crate) fn wanted(serial: u64) -> Option<Self> {
        mode()?;
        (crate::profile::now() != 0).then(|| Parts {
            serial,
            head: Vec::new(),
            last: Work::default(),
            count: 0,
            outcome: Arc::default(),
        })
    }

    /// Encode every part and return the last. Nothing is committed: as on the usual path, a
    /// stream that fails to encode runs no work at all.
    pub(crate) fn encode(
        &mut self,
        renderer: &Renderer,
        work: Commands<'_>,
    ) -> Result<rt::CommandBuffer> {
        let mode = mode().ok_or("GPU timing is off")?;
        let bytes = work.bytes;
        let mut plan = plan(work.records, mode.dispatches, MAX_PARTS);
        let last = plan.pop().ok_or("no command buffer to encode")?;
        self.count = plan.len() + 1;
        for part in plan {
            let commands = renderer.encode_records(part.records.iter().copied(), bytes)?;
            mode.threadgroups(&part);
            self.head.push((commands, part.work()));
        }
        let commands = renderer.encode_records(last.records.iter().copied(), bytes)?;
        mode.threadgroups(&last);
        self.last = last.work();
        Ok(commands)
    }

    /// Commit the parts ahead of the last, in order, without waiting.
    pub(crate) fn commit(
        &mut self,
        device: &rt::Device,
        failure: &Arc<OnceLock<String>>,
    ) -> std::result::Result<(), rt::Error> {
        let mut committed: Option<rt::CommandBuffer> = None;
        for (index, (commands, work)) in self.head.drain(..).enumerate() {
            let (device, failure) = (device.clone(), failure.clone());
            let (outcome, serial) = (self.outcome.clone(), self.serial);
            let start = crate::profile::now();
            let sent = commands
                .add_completed_handler(move |commands| {
                    let mut outcome = outcome.lock().unwrap_or_else(PoisonError::into_inner);
                    if let Err(error) = completion_result(commands, &device) {
                        let reason = error.to_string();
                        let _ = failure.set(reason.clone());
                        outcome.error.get_or_insert(reason);
                    }
                    if outcome.start == 0 {
                        outcome.start = commands.gpu_start_time();
                    }
                    work.row(commands, start, serial, index);
                    gpu_row(&device, commands, serial, index);
                })
                .and_then(|()| commands.commit());
            if let Err(error) = sent {
                // The receipt must not overtake what already runs.
                if let Some(committed) = committed {
                    let _ = committed.wait_until_completed();
                }
                return Err(error);
            }
            committed = Some(commands);
        }
        Ok(())
    }

    /// The submission's outcome, from the completion handler of its last part: handlers run in
    /// queue order, so the others have reported. GPU ns spans the first start to the last end.
    pub(crate) fn finish(
        &self,
        device: &rt::Device,
        commands: &rt::CommandBuffer,
        committed: u64,
        result: std::result::Result<u64, String>,
    ) -> std::result::Result<u64, String> {
        let index = self.count - 1;
        self.last.row(commands, committed, self.serial, index);
        gpu_row(device, commands, self.serial, index);
        let outcome = self.outcome.lock().unwrap_or_else(PoisonError::into_inner);
        if let Some(reason) = &outcome.error {
            return Err(reason.clone());
        }
        result.map(|ns| match outcome.start {
            0 => ns,
            start => commands.gpu_end_time().saturating_sub(start),
        })
    }
}

impl Part<'_> {
    fn work(&self) -> Work {
        Work {
            packed: packed_work(self.kind, self.encoder, self.draws, self.dispatches),
            pipeline: self.pipeline,
        }
    }
}

impl Mode {
    /// The threadgroup size is set by the dispatch, not the pipeline: list each pair once.
    fn threadgroups(&self, part: &Part) {
        let mut pipeline = 0;
        let mut names = self.names.lock().unwrap_or_else(PoisonError::into_inner);
        for record in &part.records {
            let word = |i: usize| u64le(&record[8 + 8 * i..]);
            let size = match u32le(*record) {
                5 => {
                    pipeline = word(0);
                    continue;
                }
                9 => [word(3), word(4), word(5)],
                38 => [word(2), word(3), word(4)],
                _ => continue,
            };
            if names.groups.insert((pipeline, size)) {
                let [x, y, z] = size;
                Mode::line(
                    &mut names,
                    format_args!("threadgroup\t{pipeline}\t{x}x{y}x{z}"),
                );
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn record(op: u32, stage: u32, args: &[u64]) -> Record {
        let mut record = [0; COMMAND];
        record[..4].copy_from_slice(&op.to_le_bytes());
        record[4..8].copy_from_slice(&stage.to_le_bytes());
        for (i, a) in args.iter().enumerate() {
            record[8 + 8 * i..16 + 8 * i].copy_from_slice(&a.to_le_bytes());
        }
        record
    }
    fn ops(part: &Part) -> Vec<u32> {
        part.records.iter().map(|r| u32le(*r)).collect()
    }

    #[test]
    fn packing_keeps_every_field() {
        assert_eq!(packed_part(5, 3), 5 << 16 | 3);
        let c = packed_work(2, 7, 20, 9);
        assert_eq!(
            (c & 0xff, c >> 8 & 0xffff, c >> 24 & 0xf_ffff, c >> 44),
            (2, 7, 20, 9)
        );
        let c = packed_work(1, 0, u64::MAX, u64::MAX);
        assert_eq!(
            (c >> 8 & 0xffff, c >> 24 & 0xf_ffff, c >> 44),
            (0, 0xf_ffff, 0xf_ffff)
        );
        assert_eq!(on_profile_clock(1_000, 5_000, 4_000), 0);
        assert_eq!(on_profile_clock(9_000, 5_000, 4_000), 8_000);
        assert_ne!(function_hash(&[b"ab", b"c"]), function_hash(&[b"a", b"bc"]));
    }

    #[test]
    fn encoders_are_cut_at_end_encoding() {
        let records = [
            record(30, 0, &[1]),
            record(31, 0, &[]),
            record(5, 0, &[11]),
            record(10, 0, &[]),
            record(11, 0, &[]),
            record(4, 0, &[]),
            record(3, 0, &[]),
            record(4, 0, &[]),
            record(1, 0, &[]),
            record(5, 0, &[12]),
            record(9, 0, &[]),
            record(9, 0, &[]),
            record(4, 0, &[]),
        ];
        let parts = plan(&records, false, MAX_PARTS);
        let seen: Vec<_> = parts
            .iter()
            .map(|p| (p.kind, p.encoder, p.draws, p.dispatches, p.pipeline))
            .collect();
        assert_eq!(seen, [(2, 0, 2, 0, 11), (3, 1, 0, 0, 0), (1, 2, 0, 2, 12)]);
        assert_eq!(parts.iter().map(|p| p.records.len()).sum::<usize>(), 13);
        // Past the limit, the rest stays in one command buffer.
        let parts = plan(&records, true, 2);
        assert_eq!(parts.len(), 2);
        assert_eq!((parts[1].kind, parts[1].records.len()), (0, 7));
        assert_eq!(plan(&[], true, MAX_PARTS).len(), 1);
        // A stream without its end stays whole, so encoding it still fails.
        assert_eq!(plan(&records[8..12], true, MAX_PARTS)[0].records.len(), 4);
    }

    #[test]
    fn dispatches_restate_the_state_in_force() {
        let records = [
            record(1, 1, &[]),
            record(37, 0, &[9]),
            record(5, 0, &[11]),
            record(6, 0, &[0, 100]),
            record(7, 0, &[1, 0, 4]),
            record(27, 0, &[100, 1]),
            record(9, 0, &[]),
            record(6, 0, &[1, 101]),
            record(27, 0, &[100, 1]),
            record(27, 0, &[100, 2]),
            record(42, 0, &[1]),
            record(5, 0, &[12]),
            record(38, 0, &[]),
            record(41, 0, &[64, 0]),
            record(9, 0, &[]),
            record(36, 0, &[9]),
            record(4, 0, &[]),
        ];
        let parts = plan(&records, true, MAX_PARTS);
        assert_eq!(parts.len(), 3);
        assert_eq!(ops(&parts[0]), [1, 37, 5, 6, 7, 27, 9, 4]);
        // Buffer 1 replaced the inline bytes of index 1; both uses of 100 stay.
        assert_eq!(ops(&parts[1]), [1, 5, 6, 7, 27, 6, 27, 27, 42, 5, 38, 4]);
        assert_eq!(ops(&parts[2]), [1, 6, 6, 27, 27, 5, 41, 9, 36, 4]);
        assert_eq!(
            parts.iter().map(|p| p.pipeline).collect::<Vec<_>>(),
            [11, 12, 12]
        );
        assert!(parts.iter().all(|p| (p.encoder, p.dispatches) == (0, 1)));
        // With room for two, the last one keeps the remaining dispatches.
        let parts = plan(&records, true, 3);
        assert_eq!(
            parts.iter().map(|p| p.dispatches).collect::<Vec<_>>(),
            [1, 2]
        );
    }

    const KERNELS: &str = "
#include <metal_stdlib>
using namespace metal;
struct Args { device uint *words; };
kernel void mix_buffers(device uint *out [[buffer(0)]], device const uint *in [[buffer(1)]],
    constant uint &seed [[buffer(2)]], constant Args &args [[buffer(3)]],
    texture2d<uint> image [[texture(0)]], sampler s [[sampler(0)]],
    threadgroup uint *scratch [[threadgroup(0)]],
    uint i [[thread_position_in_grid]], uint l [[thread_position_in_threadgroup]]) {
    scratch[l] = image.sample(s, float2(i % 8, i / 8 % 8) + 0.5).x + in[i];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    out[i] = out[i] * 31u + scratch[63 - l] + seed + args.words[i];
}
kernel void add_index(device uint *out [[buffer(0)]], constant uint &seed [[buffer(2)]],
    uint i [[thread_position_in_grid]]) {
    out[i] = out[i] * 7u + i + seed;
}
";

    fn metallib() -> Result<Vec<u8>> {
        let dir = std::env::temp_dir().join(format!("ready-timing-{}", std::process::id()));
        std::fs::create_dir_all(&dir)?;
        std::fs::write(dir.join("k.metal"), KERNELS)?;
        let built = std::process::Command::new("/usr/bin/xcrun")
            .args(["metal", "-std=metal3.0", "k.metal", "-o", "k.metallib"])
            .current_dir(&dir)
            .status()?
            .success();
        let bytes = std::fs::read(dir.join("k.metallib"));
        std::fs::remove_dir_all(dir)?;
        if !built {
            return Err("test kernels did not compile".into());
        }
        Ok(bytes?)
    }

    /// Run by the Apple fixture, on the Mac's GPU: the same compute stream in one command buffer
    /// and in one per dispatch must leave the same bytes, and a submission's largest number of
    /// command buffers must be encodable before any is committed.
    pub(crate) fn exercise(mut r: Renderer) -> Result<()> {
        let call = |r: &mut Renderer, op, head: &[u64], payload: &[u8]| -> Result<u64> {
            let mut args = [0; 8];
            args[..head.len()].copy_from_slice(head);
            let size = payload.len();
            let request = crate::wire::Request { op, args, size };
            Ok(r.process(request, payload)?.0)
        };
        let library = call(&mut r, 2, &[], &metallib()?)?;
        let mix = call(&mut r, 9, &[library], b"mix_buffers")?;
        let add = call(&mut r, 9, &[library], b"add_index")?;
        let mut sampler = [0u32; 16];
        (sampler[6], sampler[11], sampler[13]) = (1, 1000f32.to_bits(), 1);
        let sampler: Vec<u8> = sampler.iter().flat_map(|w| w.to_le_bytes()).collect();
        let sampler = call(&mut r, 19, &[], &sampler)?;
        const WORDS: u64 = 256;
        let buffer = |r: &mut Renderer| call(r, 3, &[WORDS * 8, 0], &[]);
        let outputs = [buffer(&mut r)?, buffer(&mut r)?];
        let (input, indirect) = (buffer(&mut r)?, buffer(&mut r)?);
        let texels = [buffer(&mut r)?, buffer(&mut r)?];
        let words = |r: &Renderer, id| -> Result<*mut u32> {
            let mapped = r.buffer(id)?.contents().ok_or("unmapped test buffer")?;
            Ok(mapped.as_ptr().cast())
        };
        for (id, factor) in [(input, 3), (texels[0], 5), (texels[1], 11)] {
            let p = words(&r, id)?;
            for i in 0..WORDS as usize * 2 {
                // SAFETY: WORDS * 8 mapped bytes and no GPU work yet.
                unsafe { p.add(i).write(i as u32 * factor + 1) };
            }
        }
        let mut images = [0; 2];
        for image in &mut images {
            *image = call(&mut r, 6, &[8, 8, 53, 1, 2], &[])?;
        }
        let address = r.buffer(input)?.gpu_address();
        let mut blob = address.to_le_bytes().to_vec();
        for seed in 1u32..=4 {
            blob.extend(seed.to_le_bytes());
        }
        let seed = |n: u64| record(7, 0, &[2, 8 + 4 * n, 4, u64::MAX]);
        let dispatch = record(9, 0, &[4, 1, 1, 64, 1, 1]);
        let mut records = vec![record(3, 0, &[])];
        for (image, source) in images.iter().zip(texels) {
            records.push(record(15, 0, &[*image, 0, 0, 8, 8, source, 0, 32]));
        }
        records.extend([
            record(4, 0, &[]),
            record(1, 0, &[]),
            record(5, 0, &[mix]),
            record(6, 0, &[0, outputs[0], 0, u64::MAX]),
            record(6, 0, &[1, input, 0, u64::MAX]),
            record(7, 0, &[3, 0, 8, u64::MAX]),
            record(27, 0, &[input, 1]),
            record(8, 0, &[0, images[0]]),
            record(22, 0, &[0, sampler]),
            record(41, 0, &[256, 0]),
            seed(0),
            dispatch,
            seed(1),
            dispatch,
            record(6, 0, &[0, outputs[1], 0, u64::MAX]),
            record(8, 0, &[0, images[1]]),
            record(6, 0, &[1, input, 1024, u64::MAX]),
            dispatch,
            record(5, 0, &[add]),
            seed(2),
            record(9, 1, &[256, 1, 1, 64, 1, 1]),
            record(5, 0, &[mix]),
            record(6, 0, &[0, outputs[0], 1024, u64::MAX]),
            record(38, 0, &[indirect, 0, 64, 1, 1]),
            seed(3),
            dispatch,
            record(4, 0, &[]),
        ]);
        let groups = words(&r, indirect)?;
        for i in 0..3 {
            // SAFETY: mapped, and no GPU work yet.
            unsafe { groups.add(i).write(if i == 0 { 4 } else { 1 }) };
        }
        let run = |r: &Renderer, split: bool| -> Result<(usize, Vec<u32>)> {
            for id in outputs {
                // SAFETY: WORDS * 8 mapped bytes and the earlier run has completed.
                unsafe { words(r, id)?.write_bytes(0, WORDS as usize * 2) };
            }
            let parts = if split {
                plan(&records, true, MAX_PARTS)
            } else {
                let mut whole = Part::new(0, 0);
                for record in &records {
                    whole.push(record);
                }
                vec![whole]
            };
            let mut encoded = Vec::new();
            for part in &parts {
                encoded.push(r.encode_records(part.records.iter().copied(), &blob)?);
            }
            for commands in &encoded {
                commands.commit()?;
            }
            for commands in &encoded {
                commands.wait_until_completed()?;
                completion_result(commands, &r.device)?;
            }
            let mut result = Vec::new();
            for id in outputs {
                // SAFETY: as above, and the GPU is done.
                let out = unsafe { std::slice::from_raw_parts(words(r, id)?, WORDS as usize * 2) };
                result.extend_from_slice(out);
            }
            Ok((parts.len(), result))
        };
        let (whole, expected) = run(&r, false)?;
        let (parts, actual) = run(&r, true)?;
        assert_eq!((whole, parts), (1, 7));
        assert!(expected.iter().filter(|&&w| w != 0).count() >= WORDS as usize);
        assert_eq!(expected, actual, "splitting changed the results");

        // More than a submission may hold, on a queue sized as in the mode.
        r.queue = r.device.new_command_queue(LIVE_COMMANDS)?;
        let mut many = vec![record(1, 0, &[]), record(5, 0, &[add])];
        many.extend([record(6, 0, &[0, outputs[0], 0, u64::MAX]), seed(0)]);
        many.extend((0..MAX_PARTS + 40).map(|_| dispatch));
        many.push(record(4, 0, &[]));
        let planned = plan(&many, true, MAX_PARTS);
        assert!(planned.len() > MAX_PARTS - 8 && planned.len() <= MAX_PARTS);
        let mut encoded = Vec::new();
        for part in &planned {
            encoded.push(r.encode_records(part.records.iter().copied(), &blob)?);
        }
        for commands in &encoded {
            commands.commit()?;
        }
        let last = encoded.last().ok_or("no parts")?;
        last.wait_until_completed()?;
        completion_result(last, &r.device)?;
        let calibrations = r.device.counters().metrics().calibrations;
        eprintln!(
            "READY_NATIVE_METAL verified split_parts={parts} live={} calibrated={}",
            planned.len(),
            calibrations > 0
        );
        Ok(())
    }
}
#[cfg(all(test, target_os = "macos"))]
pub(crate) use tests::exercise;
