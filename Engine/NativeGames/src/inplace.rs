// SPDX-License-Identifier: GPL-3.0-only
//! Sparse markers in one ordinary command buffer; no extra segments or waits.
use crate::commands::Commands;
use crate::profile;
use crate::wire::{u32le, COMMAND};
use metal2vulkan_runtime as rt;

const MIN_DISPATCHES: u64 = 64;
const STRIDE: u8 = 8;
const COMPUTE_BATCH: u64 = 16;
// One slot belongs to the implicit baseline at the first primary.
const MAX_MARKS: usize = 64;

#[derive(Clone, Copy, PartialEq, Eq)]
#[repr(u64)]
pub(crate) enum Kind {
    Other = 0,
    Compute = 1,
    Render = 2,
    Blit = 3,
    ComputeBatch = 4,
    Reordered = 5,
}

#[derive(Clone, Copy)]
#[repr(u64)]
enum Outcome {
    Complete = 0,
    TooFewDispatches = 1,
    StrideSkip = 2,
    // 3 was a packet with broken framing. The request is refused before this now.
    EncodeFailed = 4,
    MarkRefused = 5,
    MarkLimit = 6,
    InvalidResults = 7,
    SubmissionFailed = 8,
    TailUnavailable = 9,
}

fn report_outcome(at: u64, serial: u64, outcome: Outcome, dispatches: u64, count: u64) {
    profile::record(75, at, at, serial, outcome as u64, dispatches, count);
}

/// By opcode alone. The encoder validates every operand.
fn dispatch_count(records: &[[u8; COMMAND]]) -> u64 {
    records
        .iter()
        .filter(|record| matches!(u32le(*record), 9 | 38))
        .count() as u64
}

const PIPELINE_STRIDE: u64 = 32;
const MAX_LIVE_PIPELINES: usize = 16_384;

struct PipelineMode {
    aliases: std::collections::HashMap<u64, u64>,
    next_alias: u64,
    submission: u64,
    offset: u64,
    random: u64,
}

impl PipelineMode {
    fn new() -> Self {
        Self {
            aliases: Default::default(),
            next_alias: 0,
            submission: 0,
            offset: 0,
            random: 0x9e3779b97f4a7c15,
        }
    }

    fn choose(&mut self, n: u64) -> u64 {
        // Choose a different position in each block. This avoids phase locking to a
        // repeated frame and gives work in short and long submissions a known weight.
        self.random ^= self.random << 13;
        self.random ^= self.random >> 7;
        self.random ^= self.random << 17;
        ((u128::from(self.random) * u128::from(n)) >> 64) as u64
    }

    fn sample(&mut self, serial: u64, work: Commands<'_>, at: u64) -> Option<Sample> {
        if self.submission == 0 {
            self.offset = self.choose(PIPELINE_STRIDE);
        }
        let selected = self.offset == self.submission;
        self.submission = (self.submission + 1) % PIPELINE_STRIDE;
        // Count all submissions in the profiled population, including stride omissions.
        if !selected {
            profile::record(88, at, at, serial, 0, 0, 0);
            return None;
        }
        let mut draws = 0;
        let mut dispatches = 0;
        let mut indirect_draws = 0;
        let mut indirect_dispatches = 0;
        for record in work.records {
            let op = u32le(record);
            match pipeline_kind(op) {
                1 => dispatches += 1,
                2 => draws += 1,
                _ => match op {
                    38 => indirect_dispatches += 1,
                    39 | 40 => indirect_draws += 1,
                    _ => (),
                },
            }
        }
        profile::record(
            88, at, at, serial,
            draws | (indirect_draws << 32),
            dispatches | (indirect_dispatches << 32),
            2,
        );
        let work = draws + dispatches;
        if work == 0 {
            return None;
        }
        let mut sample = Sample::new(Selection {
            serial,
            dispatches: 0,
            pipeline: true,
        });
        sample.pipeline = Some(PipelineSample {
            skip: self.choose(work),
            ..PipelineSample::default()
        });
        Some(sample)
    }
}

fn pipeline_kind(op: u32) -> u64 {
    match op {
        9 => 1,
        10 | 11 => 2,
        _ => 0,
    }
}

#[derive(Default)]
struct PipelineSample {
    skip: u64,
    binding: u64,
    kind: u64,
    alias: u64,
    armed: bool,
    finished: bool,
}

#[derive(Default)]
pub(crate) struct Mode {
    next: u8,
    pipeline: Option<PipelineMode>,
}

impl Mode {
    pub(crate) fn from_marker() -> Option<Self> {
        if profile::marker(c"pipeline-times") {
            return Some(Self {
                next: 0,
                pipeline: Some(PipelineMode::new()),
            });
        }
        profile::marker(c"inplace").then(Self::default)
    }

    pub(crate) fn register_pipeline(&mut self, handle: u64) {
        if let Some(mode) = &mut self.pipeline {
            mode.aliases.remove(&handle);
            if mode.aliases.len() < MAX_LIVE_PIPELINES {
                mode.next_alias += 1;
                mode.aliases.insert(handle, mode.next_alias);
            }
        }
    }

    pub(crate) fn forget_pipeline(&mut self, handle: u64) {
        if let Some(mode) = &mut self.pipeline {
            mode.aliases.remove(&handle);
        }
    }

    pub(crate) fn pipeline_alias(&self, handle: u64) -> u64 {
        self.pipeline
            .as_ref()
            .and_then(|mode| mode.aliases.get(&handle))
            .copied()
            .unwrap_or(0)
    }

    fn selected(&mut self, dispatches: u64) -> Result<(), Outcome> {
        if dispatches < MIN_DISPATCHES {
            return Err(Outcome::TooFewDispatches);
        }
        let selected = self.next == 0;
        self.next = (self.next + 1) % STRIDE;
        if selected {
            Ok(())
        } else {
            Err(Outcome::StrideSkip)
        }
    }

    pub(crate) fn sample(&mut self, serial: u64, work: Commands<'_>) -> Option<Sample> {
        if self.pipeline.is_none() && work.count() < MIN_DISPATCHES {
            return None;
        }
        let at = profile::now();
        if at == 0 {
            return None;
        }
        if let Some(mode) = &mut self.pipeline {
            return mode.sample(serial, work, at);
        }
        let dispatches = dispatch_count(work.records);
        match self.selected(dispatches) {
            Ok(()) => (),
            Err(Outcome::TooFewDispatches) => return None,
            Err(outcome) => {
                report_outcome(at, serial, outcome, dispatches, 0);
                return None;
            }
        }
        Some(Sample::new(Selection {
            serial,
            dispatches,
            pipeline: false,
        }))
    }
}

#[derive(Clone, Copy)]
pub(crate) struct Selection {
    serial: u64,
    dispatches: u64,
    pipeline: bool,
}

impl Selection {
    fn outcome(self, at: u64, outcome: Outcome, count: u64) {
        report_outcome(at, self.serial, outcome, self.dispatches, count);
    }

    pub(crate) fn failed(self) {
        let at = profile::now();
        if self.pipeline {
            profile::record(89, at, at, self.serial, 0, 0, 4);
        } else {
            self.outcome(at, Outcome::SubmissionFailed, 0);
        }
    }
}

#[derive(Clone, Copy)]
struct Span {
    kind: Kind,
    draws: u64,
    dispatches: u64,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Tail {
    None,
    Armed,
    Refused,
}

pub(crate) struct Sample {
    selection: Selection,
    pipeline: Option<PipelineSample>,
    spans: Vec<Span>,
    draws: u64,
    dispatches: u64,
    until_batch: u64,
    coalesced: u64,
    pending_kind: Option<Kind>,
    tail: Tail,
    rejected: Option<Outcome>,
}

impl Sample {
    fn new(selection: Selection) -> Self {
        Self {
            selection,
            pipeline: None,
            spans: Vec::new(),
            draws: 0,
            dispatches: 0,
            until_batch: COMPUTE_BATCH,
            coalesced: 0,
            pending_kind: None,
            tail: Tail::None,
            rejected: None,
        }
    }

    pub(crate) fn selection(&self) -> Selection {
        self.selection
    }

    pub(crate) fn encode_failed(self) {
        let at = profile::now();
        if self.pipeline.is_some() {
            profile::record(89, at, at, self.selection.serial, 0, 0, 3);
        } else {
            self.selection.outcome(at, Outcome::EncodeFailed, 0);
        }
    }

    pub(crate) fn arm(&mut self, command: &rt::CommandBuffer) {
        if self.pipeline.is_none() && !command.ready_arm() {
            self.rejected = Some(Outcome::MarkRefused);
        }
    }

    pub(crate) fn draw(&mut self) {
        if self.pipeline.is_none() {
            self.draws += 1;
        }
    }

    pub(crate) fn dispatch(&mut self, encoder: &mut rt::ComputeCommandEncoder) {
        if self.pipeline.is_some() {
            return;
        }
        self.dispatches += 1;
        if self.rejected.is_some() {
            return;
        }
        self.until_batch -= 1;
        if self.until_batch != 0 {
            return;
        }
        self.until_batch = COMPUTE_BATCH;
        // Reserve room for the mandatory encoder-end mark. An unavailable optional
        // mark preserves the work count in the next span, without losing the sample.
        if self.spans.len() + 2 < MAX_MARKS && encoder.ready_mark() {
            self.captured(Kind::ComputeBatch);
        } else {
            self.coalesced += 1;
        }
    }

    pub(crate) fn boundary(&mut self, command: &rt::CommandBuffer, kind: Kind) {
        if self.pipeline.is_some() || self.rejected.is_some() {
            return;
        }
        if self.spans.len() + 1 >= MAX_MARKS {
            self.rejected = Some(Outcome::MarkLimit);
        } else if command.ready_mark() {
            self.captured(kind);
        } else {
            // A joined rendering, deferred blit or pending first primary can all
            // leave no legal insertion point here. Keep the work and try later.
            self.coalesce(kind);
        }
    }

    fn coalesce(&mut self, kind: Kind) {
        self.pending_kind = Some(self.merged_kind(kind));
        self.coalesced += 1;
    }

    pub(crate) fn seal(&mut self, command: &rt::CommandBuffer) {
        let Some(kind) = self.pending_kind else {
            return;
        };
        if self.rejected.is_some() {
            return;
        }
        // A tail stamp is armed here and written at the natural last primary close,
        // after any deferred blit or rendering settles. Arming never flushes work.
        if self.spans.len() + 1 < MAX_MARKS && command.ready_tail() {
            self.tail = Tail::Armed;
            self.captured(kind);
        } else {
            self.tail = Tail::Refused;
        }
    }

    fn merged_kind(&self, kind: Kind) -> Kind {
        match (self.pending_kind, kind) {
            (None, kind) => kind,
            (Some(earlier), kind) if earlier == kind => kind,
            (Some(Kind::Compute | Kind::ComputeBatch), Kind::Compute | Kind::ComputeBatch) => {
                Kind::Compute
            }
            _ => Kind::Other,
        }
    }

    fn captured(&mut self, kind: Kind) {
        let kind = self.merged_kind(kind);
        self.pending_kind = None;
        self.spans.push(Span {
            kind,
            draws: std::mem::take(&mut self.draws),
            dispatches: std::mem::take(&mut self.dispatches),
        });
        self.until_batch = COMPUTE_BATCH;
    }

    pub(crate) fn bind_pipeline(&mut self, alias: impl FnOnce() -> u64) {
        if let Some(sample) = &mut self.pipeline {
            sample.binding = alias();
        }
    }

    pub(crate) fn want_pipeline_work(&mut self, op: u32) -> bool {
        let Some(sample) = &mut self.pipeline else {
            return false;
        };
        let kind = pipeline_kind(op);
        if sample.kind != 0 || kind == 0 {
            return false;
        }
        if sample.skip != 0 {
            sample.skip -= 1;
            return false;
        }
        sample.kind = kind;
        sample.alias = sample.binding;
        sample.alias != 0
    }

    pub(crate) fn pipeline_armed(&mut self, armed: bool) {
        if let Some(sample) = &mut self.pipeline {
            sample.armed = armed;
        }
    }

    pub(crate) fn pipeline_finished(&mut self, finished: bool) {
        if let Some(sample) = &mut self.pipeline {
            sample.finished = finished;
        }
    }

    pub(crate) fn completed(self, command: &rt::CommandBuffer, succeeded: bool, at: u64) {
        let selection = self.selection;
        if let Some(sample) = self.pipeline {
            let time = if succeeded && sample.finished {
                command.ready_pipeline_ns()
            } else {
                None
            };
            let status = match (succeeded, time) {
                (false, _) => 4,
                (_, Some(_)) => 0,
                _ if sample.alias == 0 => 1,
                _ if !sample.armed => 6,
                _ if !sample.finished => 2,
                _ => 5,
            };
            profile::record(
                89,
                at,
                at,
                selection.serial,
                sample.kind,
                sample.alias,
                status,
            );
            if let Some(ns) = time {
                profile::record(90, at, at, selection.serial, ns, 0, 0);
            }
            return;
        }
        if !succeeded {
            selection.outcome(at, Outcome::SubmissionFailed, 0);
            return;
        }
        // This pair is independent of the range trace. Both values are GPU ticks
        // converted to ns on this command stream, not additive barrier/wait costs.
        if let Some((control, bracket)) = command.ready_barrier_sample() {
            profile::record(76, at, at, selection.serial, control, bracket, 1);
        }
        if let Some(outcome) = self.rejected {
            selection.outcome(at, outcome, 1);
            return;
        }
        let marks = command.ready_marks();
        let Some((outcome, spans)) = coverage(&self.spans, &marks, selection.dispatches, self.tail)
        else {
            selection.outcome(at, Outcome::InvalidResults, 0);
            return;
        };
        let mut cross_segment = 0;
        for (ordinal, (span, pair)) in spans.iter().zip(marks.windows(2)).enumerate() {
            let (start, end) = (&pair[0], &pair[1]);
            cross_segment += u64::from(start.segment != end.segment);
            let kind = attributed_kind(span.kind, start, end);
            let key = ordinal as u64 | (kind as u64) << 16;
            let segment = (u64::from(start.segment) << 32) | u64::from(end.segment);
            let serial = selection.serial;
            profile::record(70, at, at, serial, key, span.draws, span.dispatches);
            profile::record(71, at, at, serial, key, start.ns, end.ns);
            if kind == Kind::Reordered {
                // Preserve paired rows and segment IDs, but omit unreliable cause counts.
                profile::record(72, at, at, serial, key, 0, segment);
                profile::record(73, at, at, serial, key, 0, 0);
                profile::record(74, at, at, serial, key, 0, 0);
            } else {
                profile::record(
                    72,
                    at,
                    at,
                    serial,
                    key,
                    end.barriers - start.barriers,
                    segment,
                );
                profile::record(
                    73,
                    at,
                    at,
                    serial,
                    key,
                    end.dispatch_hazard_barriers - start.dispatch_hazard_barriers,
                    end.pass_home_barriers - start.pass_home_barriers,
                );
                profile::record(
                    74,
                    at,
                    at,
                    serial,
                    key,
                    end.pass_start_barriers - start.pass_start_barriers,
                    end.blit_barriers - start.blit_barriers,
                );
            }
        }
        if !spans.is_empty() {
            profile::record(
                77,
                at,
                at,
                selection.serial,
                self.coalesced,
                cross_segment,
                marks.len() as u64,
            );
        }
        selection.outcome(at, outcome, spans.len() as u64);
    }
}

fn attributed_kind(kind: Kind, start: &rt::ReadyMark, end: &rt::ReadyMark) -> Kind {
    if start.copies_ahead != end.copies_ahead {
        Kind::Reordered
    } else {
        kind
    }
}

fn coverage<'a>(
    spans: &'a [Span],
    marks: &[rt::ReadyMark],
    dispatches: u64,
    tail: Tail,
) -> Option<(Outcome, &'a [Span])> {
    if tail != Tail::Refused && aligned(spans, marks, dispatches) {
        return Some((Outcome::Complete, spans));
    }
    let prefix = match tail {
        Tail::None => return None,
        // The profiler may withhold every mark when a tail cannot be read.
        _ if marks.is_empty() => return Some((Outcome::TailUnavailable, &[])),
        Tail::Armed if marks.len() == spans.len() => spans.split_last()?.1,
        Tail::Armed => return None,
        Tail::Refused => spans,
    };
    if paired(prefix, marks) && prefix.iter().map(|span| span.dispatches).sum::<u64>() <= dispatches
    {
        Some((Outcome::TailUnavailable, prefix))
    } else {
        None
    }
}

fn aligned(spans: &[Span], marks: &[rt::ReadyMark], dispatches: u64) -> bool {
    !spans.is_empty()
        && paired(spans, marks)
        && spans.iter().map(|span| span.dispatches).sum::<u64>() == dispatches
}

fn paired(spans: &[Span], marks: &[rt::ReadyMark]) -> bool {
    marks.len() == spans.len() + 1
        && marks[0].ns == 0
        && marks.windows(2).all(|pair| {
            let (a, b) = (&pair[0], &pair[1]);
            a.segment <= b.segment
                && a.ns <= b.ns
                && a.barriers <= b.barriers
                && a.copies_ahead <= b.copies_ahead
                && a.dispatch_hazard_barriers <= b.dispatch_hazard_barriers
                && a.pass_home_barriers <= b.pass_home_barriers
                && a.pass_start_barriers <= b.pass_start_barriers
                && a.blit_barriers <= b.blit_barriers
        })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn missing_tail_preserves_only_the_valid_prefix() {
        let prefix = Span {
            kind: Kind::Compute,
            draws: 0,
            dispatches: 62,
        };
        let tail = Span {
            kind: Kind::Compute,
            draws: 0,
            dispatches: 2,
        };
        let spans = [prefix, tail];
        let start = rt::ReadyMark::default();
        let middle = rt::ReadyMark { ns: 10, ..start };
        let end = rt::ReadyMark { ns: 20, ..middle };
        let (outcome, retained) = coverage(&spans, &[start, middle, end], 64, Tail::Armed).unwrap();
        assert!(matches!(outcome, Outcome::Complete));
        assert_eq!(retained.len(), 2);
        for (spans, tail) in [(&spans[..], Tail::Armed), (&spans[..1], Tail::Refused)] {
            let (outcome, retained) = coverage(spans, &[start, middle], 64, tail).unwrap();
            assert!(matches!(outcome, Outcome::TailUnavailable));
            assert_eq!(retained.len(), 1);
            assert_eq!(retained[0].dispatches, 62);
        }
        let (outcome, retained) = coverage(&spans, &[], 64, Tail::Armed).unwrap();
        assert!(matches!(outcome, Outcome::TailUnavailable));
        assert!(retained.is_empty());
        let regressed = rt::ReadyMark {
            copies_ahead: 3,
            ..start
        };
        assert!(coverage(&spans, &[regressed, middle], 64, Tail::Armed).is_none());
        assert!(coverage(&spans, &[start, middle], 64, Tail::None).is_none());
    }

    #[test]
    fn only_framed_records_count_as_dispatches() {
        let mut records = vec![0; COMMAND * 3];
        for (index, op) in [9u32, 38, 9].into_iter().enumerate() {
            records[index * COMMAND..][..4].copy_from_slice(&op.to_le_bytes());
        }
        let work = Commands::split(2, &records).unwrap();
        assert_eq!((dispatch_count(work.records), work.bytes.len()), (2, COMMAND));
        assert_eq!((work.count(), work.size()), (2, COMMAND * 3));
        assert!(Commands::split(4, &records).is_err());
        assert!(Commands::split(u64::MAX, &records).is_err());
    }

    #[test]
    fn pipeline_sampling_selects_one_direct_operation_and_uses_its_last_binding() {
        let mut sample = Sample::new(Selection {
            serial: 3,
            dispatches: 0,
            pipeline: true,
        });
        sample.pipeline = Some(PipelineSample {
            skip: 1,
            ..PipelineSample::default()
        });
        sample.bind_pipeline(|| 7);
        assert!(!sample.want_pipeline_work(38));
        assert!(!sample.want_pipeline_work(9));
        sample.bind_pipeline(|| 8);
        assert!(sample.want_pipeline_work(11));
        assert!(!sample.want_pipeline_work(10));
        sample.bind_pipeline(|| 9);
        let selected = sample.pipeline.unwrap();
        assert_eq!((selected.kind, selected.alias), (2, 8));
    }

    #[test]
    fn ineligible_packets_do_not_advance_the_sampling_stride() {
        let mut mode = Mode::default();
        assert!(matches!(mode.selected(63), Err(Outcome::TooFewDispatches)));
        assert!(mode.selected(64).is_ok());
        for _ in 1..STRIDE {
            assert!(matches!(mode.selected(64), Err(Outcome::StrideSkip)));
            assert!(matches!(mode.selected(0), Err(Outcome::TooFewDispatches)));
        }
        assert!(mode.selected(80).is_ok());
    }

    #[test]
    fn coalescing_keeps_counts_and_does_not_label_mixed_work_as_compute() {
        let mut sample = Sample::new(Selection {
            serial: 3,
            dispatches: 64,
            pipeline: false,
        });
        sample.draw();
        sample.coalesce(Kind::Render);
        sample.draw();
        sample.captured(Kind::Render);
        assert!(sample.spans[0].kind == Kind::Render);
        assert_eq!(sample.spans[0].draws, 2);
        sample.draw();
        sample.coalesce(Kind::Render);
        sample.dispatches += 16;
        sample.captured(Kind::ComputeBatch);
        assert!(sample.spans[1].kind == Kind::Other);
        assert_eq!((sample.spans[1].draws, sample.spans[1].dispatches), (1, 16));
        assert_eq!(sample.coalesced, 2);
    }

    #[test]
    fn deferred_blit_and_compute_boundaries_keep_absolute_work_counts() {
        let mut sample = Sample::new(Selection {
            serial: 3,
            dispatches: 64,
            pipeline: false,
        });
        sample.coalesce(Kind::Blit);
        sample.dispatches += 16;
        sample.captured(Kind::ComputeBatch);
        assert!(sample.spans[0].kind == Kind::Other);
        assert_eq!(sample.spans[0].dispatches, 16);
        sample.dispatches += 33;
        sample.coalesce(Kind::Compute);
        sample.dispatches += 15;
        sample.captured(Kind::ComputeBatch);
        assert!(sample.spans[1].kind == Kind::Compute);
        assert_eq!(sample.spans[1].dispatches, 48);
        assert_eq!(sample.coalesced, 2);
    }

    #[test]
    fn prepended_copies_make_ranges_unknown_even_across_segments() {
        let start = rt::ReadyMark {
            copies_ahead: 3,
            ..Default::default()
        };
        let reordered = rt::ReadyMark {
            copies_ahead: 4,
            ..start
        };
        let next_segment = rt::ReadyMark {
            segment: 1,
            ..reordered
        };
        assert!(attributed_kind(Kind::Blit, &start, &start) == Kind::Blit);
        assert!(attributed_kind(Kind::Blit, &start, &reordered) == Kind::Reordered);
        assert!(attributed_kind(Kind::Compute, &start, &next_segment) == Kind::Reordered);
        let spans = [Span {
            kind: Kind::Blit,
            draws: 0,
            dispatches: 0,
        }];
        assert!(aligned(&spans, &[start, next_segment], 0));
        assert!(!aligned(&spans, &[reordered, start], 0));
    }

    #[test]
    fn only_complete_monotone_ranges_with_matching_dispatches_are_reported() {
        let mark = |ns, segment, barriers| rt::ReadyMark {
            ns,
            segment,
            barriers,
            ..Default::default()
        };
        let spans = [Span {
            kind: Kind::Compute,
            draws: 0,
            dispatches: 64,
        }];
        assert!(aligned(&spans, &[mark(0, 0, 1), mark(0, 1, 2)], 64));
        assert!(!aligned(&spans, &[mark(0, 0, 1)], 64));
        assert!(!aligned(&spans, &[mark(0, 0, 1), mark(1, 0, 0)], 64));
        assert!(!aligned(&spans, &[mark(0, 1, 1), mark(1, 0, 2)], 64));
        assert!(!aligned(&spans, &[mark(0, 0, 1), mark(1, 0, 2)], 65));
    }
}
