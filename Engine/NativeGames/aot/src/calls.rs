// SPDX-License-Identifier: GPL-3.0-only
//! What the functions of a library know of each other's registers.
use crate::flow::{self, Body, Exit, Library, Live, Text};
use crate::isa::{self, Flow};
use crate::virtualize::{Error, Function};
use std::collections::HashMap;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Mutex;

/// What the functions of a library require of each other, beyond the ABI.
///
/// A compiler that sees both sides of a direct call may keep a value in a register that the ABI lets the callee
/// change, and assembly may pass or return values in any register. The code shows both: a register is read that
/// this side did not set.
pub(crate) struct Calls<'a> {
    text: &'a Text<'a>,
    index: HashMap<u64, u32>,
    /// Private registers in which a function has an argument.
    arguments: Vec<u32>,
    /// Private registers that a function can read before it writes them, by the ways through its code.
    entered: Vec<u32>,
    /// Private registers that direct callers read after the call.
    after: Vec<u32>,
    /// Registers that a function or anything it calls may change: all of them where something is not known.
    clobbers: Vec<u32>,
    /// Those that the code shows it to change. Only in these can its callers have nothing during a call: the compiler
    /// saw the whole function where this reader does not know a jump's destination.
    writes: Vec<u32>,
    /// Registers that a function puts on the stack before anything else is done with them: it may restore them.
    saves: Vec<u32>,
    /// Addresses inside functions to which other functions jump or exceptions lead, in order.
    entries: Vec<u64>,
    uses_x18: Vec<bool>,
    /// Reads of TPIDR_EL0
    pub thread: Vec<u64>,
    /// Jump tables read, and jumps whose destinations stayed unknown
    pub tables: u32,
    pub unknown_jumps: u32,
}

impl Calls<'_> {
    /// A stub of the procedure linkage table: ADRP x16, LDR x17, ADD x16, BR x17.
    fn stub(&self, target: u64) -> bool {
        let word = |index: u64| self.text.word(target + 4 * index).unwrap_or(0);
        word(0) & 0x9f00_001f == 0x9000_0010
            && word(1) & 0xffc0_03ff == 0xf940_0211
            && word(2) & 0xff80_03ff == 0x9100_0210
            && word(3) == 0xd61f_0220
    }

    /// The registers whose values matter after a function returns.
    pub fn at_return(&self, function: usize) -> u32 {
        flow::returned(self.writes[function] & !self.saves[function]) | self.after[function]
    }

    /// The functions to translate.
    pub fn selected(&self) -> Vec<usize> {
        (0..self.uses_x18.len())
            .filter(|index| self.uses_x18[*index])
            .collect()
    }

    pub fn read(&self, function: &Function) -> Result<Body, Error> {
        read(self.text, function, &self.entries)
    }
}

impl Library for Calls<'_> {
    fn called(&self, target: u64) -> u32 {
        match self.index.get(&target) {
            Some(index) => self.arguments[*index as usize],
            None if self.stub(target) => 0,
            None => flow::PRIVATE,
        }
    }

    fn kills(&self, target: u64) -> u32 {
        match self.index.get(&target) {
            Some(index) => {
                self.writes[*index as usize] & flow::CHANGED & !self.saves[*index as usize]
            }
            None if self.stub(target) => flow::CHANGED,
            None => 0,
        }
    }

    fn changes(&self, target: u64) -> u32 {
        self.index.get(&target).map_or(flow::CHANGED, |index| {
            self.clobbers[*index as usize] & flow::CHANGED
        })
    }

    fn entered(&self, target: u64) -> Option<u32> {
        match self.index.get(&target) {
            Some(index) => Some(flow::ENTERED | self.entered[*index as usize]),
            None if self.stub(target) => Some(flow::ENTERED),
            None => None,
        }
    }
}

const THREADS: usize = 4;

/// Runs `work` for each item on a few threads; the results in order.
pub(crate) fn spread<I: Sync, T: Send>(items: &[I], work: impl Fn(&I) -> T + Sync) -> Vec<T> {
    let next = AtomicUsize::new(0);
    let done = Mutex::new(Vec::with_capacity(items.len()));
    std::thread::scope(|scope| {
        for _ in 0..THREADS.min(items.len()) {
            scope.spawn(|| loop {
                let first = next.fetch_add(64, Ordering::Relaxed);
                if first >= items.len() {
                    break;
                }
                let part: Vec<T> = items[first..items.len().min(first + 64)]
                    .iter()
                    .map(&work)
                    .collect();
                done.lock().unwrap().push((first, part));
            });
        }
    });
    let mut done = done.into_inner().unwrap();
    done.sort_unstable_by_key(|(first, _)| *first);
    done.into_iter().flat_map(|(_, part)| part).collect()
}

pub(crate) fn read(text: &Text, function: &Function, entries: &[u64]) -> Result<Body, Error> {
    Body::read(text, function.start, function.end, entries).map_err(|unknown| Error {
        vaddr: unknown.vaddr,
        word: unknown.word,
        why: "unknown instruction".into(),
    })
}

/// The registers whose first mention is a store to the stack.
fn saved(body: &Body) -> u32 {
    let (mut seen, mut saved) = (0, 0);
    for instruction in &body.code {
        let named = instruction.reads() | instruction.writes();
        let stack = instruction.memory.is_some_and(|m| m.store) && named & 1 << 31 != 0;
        if stack {
            saved |= named & !seen;
        }
        seen |= named;
    }
    saved & flow::CHANGED
}

/// The functions that a function calls or jumps to.
fn targets<'b>(body: &'b Body, index: &'b HashMap<u64, u32>) -> impl Iterator<Item = u32> + 'b {
    let called = body
        .code
        .iter()
        .enumerate()
        .filter_map(|(at, instruction)| match instruction.flow {
            Flow::Call(offset) => Some(body.target(at, offset)),
            _ => None,
        });
    let entered = body.blocks.iter().filter_map(|block| match block.exit {
        Exit::Tail(target) => Some(target),
        _ => None,
    });
    called
        .chain(entered)
        .filter_map(|target| index.get(&target).copied())
}

/// Reads every function, and again those that depend on something found meanwhile, until nothing changes. All
/// answers only grow.
pub(crate) fn calls<'a>(text: &'a Text, functions: &[Function]) -> Result<Calls<'a>, Error> {
    let count = functions.len();
    let mut calls = Calls {
        text,
        index: functions
            .iter()
            .enumerate()
            .map(|(index, f)| (f.start, index as u32))
            .collect(),
        arguments: vec![0; count],
        entered: vec![0; count],
        after: vec![0; count],
        clobbers: Vec::with_capacity(count),
        writes: Vec::with_capacity(count),
        saves: Vec::with_capacity(count),
        entries: Vec::new(),
        uses_x18: Vec::with_capacity(count),
        thread: Vec::new(),
        tables: 0,
        unknown_jumps: 0,
    };
    // (called, caller)
    let mut callers: Vec<(u32, u32)> = Vec::new();
    struct First {
        clobbers: u32,
        writes: u32,
        saves: u32,
        targets: Vec<u32>,
        inside: Vec<u64>,
        uses_x18: bool,
        thread: Vec<u64>,
        tables: usize,
        unknown_jumps: usize,
    }
    let first = spread(functions, |function| {
        let body = read(text, function, &[])?;
        let mut targets: Vec<u32> = targets(&body, &calls.index).collect();
        targets.sort_unstable();
        targets.dedup();
        let mut first = First {
            clobbers: body.writes,
            writes: body.writes,
            saves: saved(&body),
            targets,
            inside: Vec::new(),
            uses_x18: false,
            thread: Vec::new(),
            tables: body.tables,
            unknown_jumps: body.unknown_jumps,
        };
        // Whether something is not known; whether it goes to another library or through a pointer, before which a
        // compiler gives up every register that a call may change.
        let (mut known, mut outside) = (true, false);
        let mut leaves = |target: u64| {
            if !calls.index.contains_key(&target) {
                known = false;
                outside |= calls.stub(target);
                // Functions are in order, so that this is the only one that can contain the address.
                let next = functions.partition_point(|f| f.start <= target);
                if next > 0 && target < functions[next - 1].end {
                    first.inside.push(target);
                }
            }
        };
        let mut indirect = false;
        for (at, instruction) in body.code.iter().enumerate() {
            first.uses_x18 |= instruction.names(18);
            match instruction.flow {
                Flow::Call(offset) => leaves(body.target(at, offset)),
                Flow::IndirectCall => {
                    if !body.descriptor(at) {
                        indirect = true;
                        first.writes |= flow::CHANGED;
                    }
                }
                _ => {}
            }
            let word = body.words[at];
            let called =
                |at: usize| body.descriptor(at) && body.code[at].flow == Flow::IndirectCall;
            if text.is_descriptor(&body, at) && !called(at + 2) {
                // Taken for an ordinary call it would end the values that the caller keeps in x1 to x18.
                return Err(Error {
                    vaddr: body.vaddr(at),
                    word,
                    why: "a TLS descriptor that is called in another way".into(),
                });
            }
            let refuse = |why: &str| {
                Err(Error {
                    vaddr: body.vaddr(at),
                    word,
                    why: why.into(),
                })
            };
            if word & 0xffe0_001f == 0xd400_0001 {
                return refuse("a system call of Linux");
            }
            if isa::moves_system_register(word) && isa::system_register(word) == isa::TPIDR_EL0 {
                if word & isa::READS_SYSTEM_REGISTER == 0 {
                    return refuse("writes the thread pointer");
                }
                first.thread.push(body.vaddr(at));
            }
        }
        for block in &body.blocks {
            match block.exit {
                Exit::Tail(target) => leaves(target),
                Exit::TailIndirect => {
                    indirect = true;
                    first.writes |= flow::CHANGED;
                }
                Exit::Unknown => indirect = true,
                _ => {}
            }
        }
        if outside {
            first.writes |= flow::CHANGED;
        }
        if !known || indirect {
            first.clobbers |= flow::CHANGED;
        }
        Ok(first)
    });
    for (index, first) in first.into_iter().enumerate() {
        let first = first?;
        calls.clobbers.push(first.clobbers);
        calls.writes.push(first.writes);
        calls.saves.push(first.saves);
        calls.uses_x18.push(first.uses_x18);
        calls.thread.extend(first.thread);
        calls.tables += first.tables as u32;
        calls.unknown_jumps += first.unknown_jumps as u32;
        calls.entries.extend(first.inside);
        callers.extend(
            first
                .targets
                .into_iter()
                .map(|target| (target, index as u32)),
        );
    }
    calls.entries.extend(text.entries());
    calls.entries.sort_unstable();
    calls.entries.dedup();
    callers.sort_unstable();
    let callers_of = |index: u32| {
        let from = callers.partition_point(|(target, _)| *target < index);
        callers[from..]
            .iter()
            .take_while(move |(target, _)| *target == index)
            .map(|(_, caller)| *caller)
    };
    let mut work: Vec<u32> = (0..count as u32).collect();
    while let Some(index) = work.pop() {
        let index = index as usize;
        let (clobbers, writes) = (
            calls.clobbers[index] & flow::CHANGED,
            calls.writes[index] & flow::CHANGED,
        );
        for caller in callers_of(index as u32) {
            let at = caller as usize;
            let more = (clobbers & !calls.clobbers[at]) | (writes & !calls.writes[at]);
            if more != 0 {
                calls.clobbers[at] |= clobbers;
                calls.writes[at] |= writes;
                work.push(caller);
            }
        }
    }
    calls.arguments = arguments(functions, &calls, &callers)?;
    // A part of a function that was laid elsewhere is entered by a jump, and it can read a variable that has a value
    // only on one of the ways there. So nothing is refuted for jumps.
    let mut work: Vec<u32> = (0..count as u32).collect();
    while !work.is_empty() {
        let found = spread(&work, |index| {
            let body = calls.read(&functions[*index as usize])?;
            Ok(Live::new(&body, &calls, 0).entry[0] & flow::PRIVATE)
        });
        let mut dirty = Vec::new();
        for (index, registers) in work.iter().zip(found) {
            let entered = &mut calls.entered[*index as usize];
            let all = *entered | registers?;
            if all != *entered {
                *entered = all;
                dirty.extend(callers_of(*index));
            }
        }
        dirty.sort_unstable();
        dirty.dedup();
        work = dirty;
    }
    let mut work: Vec<u32> = (0..count as u32).collect();
    while !work.is_empty() {
        let found = spread(&work, |index| {
            let body = calls.read(&functions[*index as usize])?;
            let own = calls.after[*index as usize];
            let live = Live::new(&body, &calls, own);
            let mut after = Vec::new();
            for (number, block) in body.blocks.iter().enumerate() {
                if let Exit::Tail(target) = block.exit {
                    after.push((target, own));
                }
                let mut now = live.after(number);
                for at in (block.first..block.end).rev() {
                    if let Flow::Call(offset) = body.code[at].flow {
                        after.push((body.target(at, offset), now & flow::PRIVATE));
                    }
                    now = live.step(at, now);
                }
            }
            Ok(after)
        });
        let mut dirty = vec![false; count];
        for found in found {
            for (target, registers) in found? {
                let Some(target) = calls.index.get(&target) else {
                    continue;
                };
                let target = *target as usize;
                if calls.after[target] | registers != calls.after[target] {
                    calls.after[target] |= registers;
                    dirty[target] = true;
                }
            }
        }
        work = (0..count as u32)
            .filter(|index| dirty[*index as usize])
            .collect();
    }
    Ok(calls)
}

/// The private registers in which functions have arguments: those that a function reads before writing them,
/// and that every direct call sets or has as an argument itself. Code that leaves a variable unset on some
/// way looks the same from the inside, but not to its callers.
fn arguments(
    functions: &[Function],
    calls: &Calls,
    callers: &[(u32, u32)],
) -> Result<Vec<u32>, Error> {
    let mut candidates = spread(functions, |function| {
        let body = calls.read(function)?;
        Ok(Live::new(&body, calls, 0).entry[0] & flow::PRIVATE)
    })
    .into_iter()
    .collect::<Result<Vec<u32>, Error>>()?;
    let callers_of = |index: u32| {
        let from = callers.partition_point(|(target, _)| *target < index);
        callers[from..]
            .iter()
            .take_while(move |(target, _)| *target == index)
            .map(|(_, caller)| *caller)
    };
    // (caller, callee, registers): the callee's argument is the caller's
    let mut passed: Vec<(u32, u32, u32)> = Vec::new();
    let mut refuted = vec![0u32; functions.len()];
    let mut work: Vec<(u32, u32)> = (0..)
        .zip(&candidates)
        .filter(|(_, mask)| **mask != 0)
        .map(|(index, mask)| (index, *mask))
        .collect();
    while !work.is_empty() {
        let mut sites: Vec<(u32, u32, u32)> = Vec::new();
        for (callee, registers) in &work {
            let before = sites.len();
            sites.extend(callers_of(*callee).map(|caller| (caller, *callee, *registers)));
            if sites.len() == before {
                refuted[*callee as usize] |= registers;
            }
        }
        let answers = spread(&sites, |(caller, callee, registers)| {
            let body = calls.read(&functions[*caller as usize])?;
            let target = functions[*callee as usize].start;
            let kills = |at: usize| body.kills(at, calls);
            let (mut unset, mut inherited) = (0, 0);
            for (at, instruction) in body.code.iter().enumerate() {
                // Who jumps here refutes nothing: for a jump all that is read counts, see `entered`.
                if !matches!(instruction.flow, Flow::Call(offset) if body.target(at, offset) == target)
                {
                    continue;
                }
                for register in (0..32).filter(|register| registers & 1 << register != 0) {
                    match body.sources(at, register, kills) {
                        (true, _) => {}
                        (false, true) => inherited |= 1 << register,
                        (false, false) => unset |= 1 << register,
                    }
                }
            }
            Ok((unset, inherited))
        });
        work.clear();
        for ((caller, callee, _), answer) in sites.into_iter().zip(answers) {
            let (unset, inherited) = answer?;
            refuted[callee as usize] |= unset;
            if inherited != 0 {
                passed.push((caller, callee, inherited));
                let new = inherited & !candidates[caller as usize];
                if new != 0 {
                    candidates[caller as usize] |= new;
                    work.push((caller, new));
                }
            }
        }
    }
    loop {
        let mut changed = false;
        for (caller, callee, registers) in &passed {
            let unset = refuted[*caller as usize] & registers & !refuted[*callee as usize];
            changed |= unset != 0;
            refuted[*callee as usize] |= unset;
        }
        if !changed {
            return Ok(candidates
                .iter()
                .zip(&refuted)
                .map(|(mask, refuted)| mask & !refuted)
                .collect());
        }
    }
}
