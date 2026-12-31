// SPDX-License-Identifier: GPL-3.0-only
//! x18 of a Linux library in a process where Darwin owns the register.
//!
//! Most values of x18 are short-lived, and somewhere in the function another register is free for as long as one
//! of them lives. Such a value moves to that register: the instructions change in place and cost nothing. The
//! others live in a slot of the thread's data, and the instructions that use them move, a run at a time, to
//! sequences behind the library:
//!
//! ```text
//!     b     run             run:  mrs  t, TPIDRRO_EL0
//!     ...                         ldr  t, [t, #4064]
//!     next                        the instructions of the run, with t for x18
//!                                 mrs  b, TPIDRRO_EL0
//!                                 str  t, [b, #4064]
//!                                 b    next
//! ```
//!
//! The value is loaded only where the run reads it first and stored only where the run changes it and something
//! can read it later. `t` and `b` are registers without a value at that point, or registers put aside below the
//! stack pointer, where Darwin leaves 128 bytes alone and Linux code keeps nothing. No sequence changes a flag.
//!
//! What a function may assume about the others is in `calls`, control flow and liveness are in `flow`. `check`
//! follows both versions of every changed function and compares them; it shares nothing with the choices made
//! here.
use crate::calls::{self, spread, Calls};
use crate::check;
use crate::flow::{self, Body, Exit, Live, X18, X29};
use crate::isa::{self, Address, Flow, Instruction, Relative};
use std::collections::BTreeMap;

pub use crate::flow::Text;

/// Raised when the same input gives another output.
pub const VERSION: u32 = 2;
/// The slot's distance from TPIDRRO_EL0: pthread key 508.
pub const SLOT: u32 = 4064;

/// Addresses of a function, from .eh_frame.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Function {
    pub start: u64,
    pub end: u64,
}

/// An instruction that has no proven translation.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Error {
    pub vaddr: u64,
    pub word: u32,
    pub why: String,
}

impl std::fmt::Display for Error {
    fn fmt(&self, out: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(out, "{:#x} ({:08x}): {}", self.vaddr, self.word, self.why)
    }
}

impl std::error::Error for Error {}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Report {
    pub functions: u32,
    pub instructions: u64,
    /// Functions with x18, and instructions that name it
    pub virtual_functions: u32,
    pub virtual_instructions: u32,
    /// Instructions changed in place: another register for x18
    pub renamed: u32,
    /// Reads of TPIDR_EL0
    pub thread_reads: u32,
    pub runs: u32,
    /// Instructions moved with the runs, and how many of them name x18
    pub moved: u32,
    pub moved_virtual: u32,
    /// Runs that load the slot, that store it
    pub loads: u32,
    pub stores: u32,
    /// Registers used by runs: without a value there, or put aside on the stack
    pub dead: u32,
    pub spilled: u32,
    pub sequence_words: u32,
    /// Jump tables read, and jumps whose destinations stayed unknown
    pub tables: u32,
    pub unknown_jumps: u32,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Output {
    /// Address and new instruction, in order of address.
    pub words: Vec<(u64, u32)>,
    pub sequences: Vec<u32>,
    pub report: Report,
}

/// Registers that may stand in for x18. The frame pointer never does: stack walkers follow it at any moment.
const CANDIDATES: u32 = 0x7fff_ffff & !X18 & !X29;

/// The first register of a set in the order of preference: x9 to x17, x0 to x8, x19 to x28, x30.
fn choose(set: u32) -> Option<u8> {
    [0x3_fe00, 0x1ff, 0x1ff8_0000, 1 << 30]
        .into_iter()
        .map(|part| set & part)
        .find(|part| *part != 0)
        .map(|part| part.trailing_zeros() as u8)
}

fn mask(register: u8) -> u32 {
    1 << register
}

/// The thread pointer of Darwin for that of Linux.
fn thread(word: u32) -> u32 {
    if isa::moves_system_register(word) && isa::system_register(word) == isa::TPIDR_EL0 {
        word | (isa::TPIDR_EL0 ^ isa::TPIDRRO_EL0) << 5
    } else {
        word
    }
}

/// `word` with x18 replaced where it is read and where it is written. A field that does both names one value.
fn rename(instruction: &Instruction, word: u32, read: u8, written: u8) -> u32 {
    instruction
        .operands()
        .iter()
        .filter(|o| o.number == 18)
        .fold(thread(word), |word, operand| {
            let register = if operand.read { read } else { written };
            word & !(31 << operand.shift) | u32::from(register) << operand.shift
        })
}

/// One value of x18, from the instructions that make it to those that read it.
#[derive(Clone, Copy, Debug, Default)]
struct Value {
    /// Registers that hold something else somewhere in the range.
    taken: u32,
    /// It comes from or goes to somewhere outside the function.
    outside: bool,
    /// The register it moves to.
    register: Option<u8>,
}

struct Values {
    all: Vec<Value>,
    /// The value that x18 has before and after each instruction, when it matters.
    before: Vec<Option<u32>>,
    after: Vec<Option<u32>>,
}

/// A union of sets of numbered things, each named by its smallest member.
struct Sets(Vec<u32>);

impl Sets {
    fn root(&mut self, mut at: usize) -> usize {
        while self.0[at] as usize != at {
            self.0[at] = self.0[self.0[at] as usize];
            at = self.0[at] as usize;
        }
        at
    }

    fn join(&mut self, a: usize, b: usize) {
        let (a, b) = (self.root(a), self.root(b));
        self.0[a.max(b)] = a.min(b) as u32;
    }
}

struct Transform<'a> {
    body: &'a Body,
    before: Vec<u32>,
    after: Vec<u32>,
    values: Values,
    /// Points before an instruction at which no memory access may be added: a store-exclusive is to follow.
    reserved: Vec<bool>,
}

/// Whether the registers of an instruction have to differ from each other.
fn strict(instruction: &Instruction) -> bool {
    instruction.exclusive
        || instruction
            .memory
            .is_some_and(|m| !matches!(m.address, Address::Offset(_) | Address::Register { .. }))
}

fn calls_something(instruction: &Instruction) -> bool {
    matches!(instruction.flow, Flow::Call(_) | Flow::IndirectCall)
}

impl<'a> Transform<'a> {
    fn new(body: &'a Body, live: &Live) -> Self {
        let (before, after) = live.points();
        let count = body.code.len();
        let mut reserved = vec![false; count + 1];
        for (at, instruction) in body.code.iter().enumerate() {
            let load = instruction.exclusive && instruction.memory.is_some_and(|m| m.load);
            if load {
                const LONGEST: usize = 64;
                let rest = &body.code[at + 1..count.min(at + LONGEST)];
                let end = rest
                    .iter()
                    .position(|i| i.exclusive && !i.memory.is_some_and(|m| m.load));
                let end = end.map_or(at + 1, |end| at + 1 + end);
                reserved[at + 1..=end].fill(true);
            }
        }
        let values = values(body, live, &before, &after);
        Transform {
            body,
            before,
            after,
            values,
            reserved,
        }
    }

    /// The register that holds a value, None for the slot.
    fn register(&self, value: Option<u32>) -> Option<u8> {
        self.values.all[value.expect("a value of x18 without a range") as usize].register
    }

    /// Whether x18 is read from the slot, and written to it, by an instruction.
    fn uses_slot(&self, at: usize) -> (bool, bool) {
        let instruction = &self.body.code[at];
        let reads =
            instruction.reads() & X18 != 0 && self.register(self.values.before[at]).is_none();
        let writes =
            instruction.writes() & X18 != 0 && self.register(self.values.after[at]).is_none();
        (reads, writes)
    }

    /// The instruction with registers for x18; `slot` stands in for a value that lives in the slot.
    fn word(&self, at: usize, slot: u8) -> u32 {
        let instruction = &self.body.code[at];
        let read = if instruction.reads() & X18 != 0 {
            self.register(self.values.before[at])
        } else {
            None
        };
        let written = if instruction.writes() & X18 != 0 {
            self.register(self.values.after[at])
        } else {
            None
        };
        rename(
            instruction,
            self.body.words[at],
            read.unwrap_or(slot),
            written.unwrap_or(slot),
        )
    }

    fn error(&self, at: usize, why: &str) -> Error {
        Error {
            vaddr: self.body.vaddr(at),
            word: self.body.words[at],
            why: why.into(),
        }
    }
}

/// Follows every value of x18 through the function.
fn values(body: &Body, live: &Live, before: &[u32], after: &[u32]) -> Values {
    let count = body.code.len();
    // Point n is before instruction n, point count + n after instruction n.
    let mut sets = Sets((0..2 * count as u32).collect());
    let mut outside = Vec::new();
    for at in 0..count {
        let instruction = &body.code[at];
        let writes = instruction.writes() & X18 != 0;
        let updates = instruction
            .operands()
            .iter()
            .any(|o| o.number == 18 && o.read && o.write);
        let through = !writes && before[at] & after[at] & X18 != 0;
        if through || updates {
            sets.join(at, count + at);
        }
        if instruction.group && instruction.names(18) {
            outside.push(if writes { count + at } else { at });
        }
        // What a call finds in x18 and leaves there is in the slot.
        if live.arguments(at) & X18 != 0 {
            outside.push(at);
        }
        if calls_something(instruction) && body.changed(at, live.library) & after[at] & X18 != 0 {
            outside.push(count + at);
        }
    }
    for (index, block) in body.blocks.iter().enumerate() {
        for at in block.first + 1..block.end {
            if before[at] & X18 != 0 {
                sets.join(at, count + at - 1);
            }
        }
        if before[block.first] & X18 != 0 && block.start {
            outside.push(block.first);
        }
        let last = block.end - 1;
        if after[last] & X18 != 0 {
            for next in &block.next {
                let first = body.blocks[*next as usize].first;
                if before[first] & X18 != 0 {
                    sets.join(count + last, first);
                }
            }
            if block.exit != Exit::None && live.leaving(index) & X18 != 0 {
                outside.push(count + last);
            }
        }
    }
    let mut numbers = vec![None; 2 * count];
    let mut values = Values {
        all: Vec::new(),
        before: vec![None; count],
        after: vec![None; count],
    };
    let mut number = |sets: &mut Sets, point: usize, all: &mut Vec<Value>| {
        let root = sets.root(point);
        *numbers[root].get_or_insert_with(|| {
            all.push(Value::default());
            all.len() as u32 - 1
        })
    };
    for at in 0..count {
        let instruction = &body.code[at];
        let (reads, writes) = (instruction.reads(), instruction.writes());
        let more = if strict(instruction) && instruction.names(18) {
            reads | writes
        } else {
            0
        };
        if before[at] & X18 != 0 {
            let value = number(&mut sets, at, &mut values.all);
            values.before[at] = Some(value);
            values.all[value as usize].taken |= before[at] | more;
        }
        if (after[at] | writes) & X18 != 0 {
            let value = number(&mut sets, count + at, &mut values.all);
            values.after[at] = Some(value);
            values.all[value as usize].taken |= after[at] | writes | more;
            if writes & X18 == 0 {
                values.all[value as usize].taken |= body.changed(at, live.library);
            }
        }
    }
    for point in outside {
        let value = number(&mut sets, point, &mut values.all);
        values.all[value as usize].outside = true;
    }
    // With unknown jumps around, any instruction could be reached with a value from anywhere.
    if body.unknown_jumps == 0 {
        for value in &mut values.all {
            if !value.outside {
                value.register = choose(CANDIDATES & !value.taken);
            }
        }
    }
    values
}

/// A part of a sequence, before its address is known.
#[derive(Clone, Copy, Debug)]
enum Piece {
    Word(u32),
    /// B to an address of the library.
    Jump(u64),
    /// ADRP and ADD, or ADRP alone when the address is that of a page.
    Address(u8, u64),
    Page(u8, u64),
}

impl Piece {
    fn words(&self) -> usize {
        1 + usize::from(matches!(self, Piece::Address(..)))
    }
}

struct Run {
    first: usize,
    last: usize,
    /// Reached with BL in place of BLR: the return address is that of the call.
    call: bool,
    pieces: Vec<Piece>,
}

/// How a run gets its registers.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Plan {
    /// The instructions that move: those that use the slot, and the rest of a load-exclusive's section.
    first: usize,
    last: usize,
    cost: u32,
    value: u8,
    value_spilled: bool,
    load: bool,
    store: Option<Store>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Store {
    base: u8,
    base_spilled: bool,
    /// The base is there from the start and serves the load too.
    shared: bool,
}

/// Below the stack pointer
const FIRST_PLACE: i32 = -16;
const SECOND_PLACE: i32 = -8;

fn base(register: u8) -> Piece {
    Piece::Word(0xd53b_d060 | u32::from(register))
}

fn slot(load: bool, value: u8, base: u8) -> Piece {
    let word = if load { 0xf940_0000 } else { 0xf900_0000 };
    Piece::Word(word | (SLOT / 8) << 10 | u32::from(base) << 5 | u32::from(value))
}

/// LDUR and STUR with the stack pointer
fn spill(load: bool, register: u8, place: i32) -> Piece {
    let word = if load { 0xf840_0000 } else { 0xf800_0000 };
    Piece::Word(word | (place as u32 & 0x1ff) << 12 | 31 << 5 | u32::from(register))
}

/// LDP and STP of both places
fn spill_pair(load: bool, first: u8, second: u8) -> Piece {
    let word = if load { 0xa940_0000 } else { 0xa900_0000 };
    let offset = (FIRST_PLACE / 8) as u32 & 0x7f;
    Piece::Word(word | offset << 15 | u32::from(second) << 10 | 31 << 5 | u32::from(first))
}

impl Transform<'_> {
    /// Whether words put below the stack pointer stay there and stay reachable.
    fn leaves_stack(&self, at: usize) -> bool {
        let instruction = &self.body.code[at];
        let on_stack = instruction
            .memory
            .is_some_and(|m| self.body.words[at] >> m.base & 31 == 31);
        let below = match instruction.memory.map(|m| m.address) {
            Some(Address::Offset(offset)) => offset < 0,
            Some(Address::Register { .. }) => false,
            _ => true,
        };
        instruction.writes() & 1 << 31 == 0 && !(on_stack && below)
    }

    /// The cheapest registers for moving the instructions `first` to `last` of one block, both of which use the
    /// slot. None when they cannot move together.
    fn plan(&self, mut first: usize, mut last: usize) -> Option<Plan> {
        let code = &self.body.code;
        let block = &self.body.blocks[self.body.block_of[first] as usize];
        let load = self.uses_slot(first).0;
        // Loads and stores of the slot stay outside the section of a load-exclusive.
        while self.reserved[first] || self.reserved[last + 1] {
            if self.reserved[first] {
                first = first
                    .checked_sub(1)
                    .filter(|at| *at >= block.first && self.uses_slot(*at) == (false, false))?;
            } else {
                last += 1;
                if last >= block.end || self.uses_slot(last) != (false, false) {
                    return None;
                }
            }
        }
        let leaves = |at: usize| matches!(code[at].flow, Flow::IndirectJump | Flow::Return);
        let branches = matches!(code[last].flow, Flow::Conditional(_));
        for at in first..=last {
            let moves = match code[at].flow {
                Flow::Next => true,
                Flow::Conditional(_) | Flow::IndirectJump | Flow::Return => at == last,
                _ => false,
            };
            if !moves || matches!(code[at].relative, Some(Relative::Literal(_))) {
                return None;
            }
        }
        let in_slot = |value: Option<u32>| {
            value.is_some_and(|v| self.values.all[v as usize].register.is_none())
        };
        let made = (first..=last)
            .rev()
            .find(|at| code[*at].writes() & X18 != 0);
        let store = made.is_some_and(|at| self.uses_slot(at).1) && in_slot(self.values.after[last]);
        // Registers with a value of their own where the stand-in holds x18, anywhere in the run, and named in it
        let (mut taken, mut busy, mut named) = (0, 0, 0);
        for at in first..=last {
            let word = isa::decode(self.word(at, 18))?;
            let own = (code[at].reads() | code[at].writes() | word.reads() | word.writes()) & !X18;
            named |= own;
            busy |= self.before[at] | self.after[at];
            let (reads, writes) = self.uses_slot(at);
            if in_slot(self.values.before[at]) && (at > first || load) {
                taken |= self.before[at];
            }
            if writes || (in_slot(self.values.after[at]) && (at < last || store)) {
                taken |= self.after[at] | code[at].writes();
            }
            if (reads || writes) && strict(&code[at]) {
                taken |= own;
            }
        }
        let still = (first..=last).all(|at| self.leaves_stack(at));
        let mut cost = 2;
        let mut set_aside = 0;
        let (value, value_spilled) = match choose(CANDIDATES & !taken) {
            Some(value) => (value, false),
            None if still && !leaves(last) => (choose(CANDIDATES & !named)?, true),
            None => return None,
        };
        set_aside += u32::from(value_spilled);
        cost += if load { 2 } else { 0 };
        let store = if store {
            // Before a branch the value is stored first, while the branch still needs its registers.
            let live = if branches {
                self.before[last]
            } else {
                self.after[last]
            } | mask(value);
            let free = choose(CANDIDATES & !(busy | named) & !mask(value));
            let store = if let Some(base) = free.filter(|_| load) {
                Store {
                    base,
                    base_spilled: false,
                    shared: true,
                }
            } else if let Some(base) = choose(CANDIDATES & !live) {
                Store {
                    base,
                    base_spilled: false,
                    shared: false,
                }
            } else {
                let shared = choose(CANDIDATES & !named & !mask(value)).filter(|_| value_spilled);
                let base = shared.or_else(|| choose(CANDIDATES & !mask(value)))?;
                Store {
                    base,
                    base_spilled: true,
                    shared: shared.is_some(),
                }
            };
            set_aside += u32::from(store.base_spilled);
            cost += if store.shared && load { 1 } else { 2 };
            Some(store)
        } else {
            None
        };
        cost += 2 * set_aside
            - if set_aside == 2 && store.is_some_and(|s| s.shared) {
                2
            } else {
                0
            };
        // Among equals the shorter, and no long detours for one use at each end
        cost = 16 * cost + (last - first) as u32;
        Some(Plan {
            first,
            last,
            cost,
            value,
            value_spilled,
            load,
            store,
        })
    }

    fn sequence(&self, plan: &Plan) -> Vec<Piece> {
        let body = self.body;
        let (first, last) = (plan.first, plan.last);
        let value = plan.value;
        let mut out = Vec::new();
        let pair = plan
            .store
            .filter(|s| plan.value_spilled && s.base_spilled && s.shared);
        if let Some(store) = pair {
            out.push(spill_pair(false, value, store.base));
        } else if plan.value_spilled {
            out.push(spill(false, value, FIRST_PLACE));
        }
        let shared = plan.store.filter(|s| s.shared);
        if let Some(store) = shared {
            out.push(base(store.base));
        }
        if plan.load {
            let from = shared.map_or(value, |s| s.base);
            if shared.is_none() {
                out.push(base(value));
            }
            out.push(slot(true, value, from));
        }
        let branch = matches!(body.code[last].flow, Flow::Conditional(_));
        for at in first..last + 1 - usize::from(branch) {
            let word = self.word(at, value);
            let register = (word & 31) as u8;
            out.push(match body.code[at].relative {
                Some(Relative::Adr(offset)) => Piece::Address(register, body.target(at, offset)),
                Some(Relative::Adrp(offset)) => Piece::Page(
                    register,
                    (body.vaddr(at) & !0xfff).wrapping_add_signed(offset),
                ),
                _ => Piece::Word(word),
            });
        }
        if let Some(store) = plan.store {
            if store.base_spilled && !store.shared {
                out.push(spill(false, store.base, SECOND_PLACE));
            }
            if !store.shared {
                out.push(base(store.base));
            }
            out.push(slot(false, value, store.base));
            if store.base_spilled && !store.shared {
                out.push(spill(true, store.base, SECOND_PLACE));
            }
        }
        let mut restore = Vec::new();
        if let Some(store) = pair {
            restore.push(spill_pair(true, value, store.base));
        } else if plan.value_spilled {
            restore.push(spill(true, value, FIRST_PLACE));
        }
        let next = body.vaddr(last + 1);
        match body.code[last].flow {
            Flow::Conditional(offset) => {
                // Over the way that is not taken
                let skip = 2 + restore.len() as u32;
                let word = self.word(last, value);
                let field = if word >> 24 & 0x7f == 0x54 || word >> 25 & 0x3f == 0b011010 {
                    19
                } else {
                    14
                };
                let cleared = word & !(((1 << field) - 1) << 5);
                out.push(Piece::Word(cleared | skip << 5));
                out.extend_from_slice(&restore);
                out.push(Piece::Jump(next));
                out.extend_from_slice(&restore);
                out.push(Piece::Jump(body.target(last, offset)));
            }
            Flow::Next => {
                out.extend_from_slice(&restore);
                // Straight to where the block goes when only that is left
                let block = &body.blocks[body.block_of[last] as usize];
                let next = match body.code[block.end - 1].flow {
                    Flow::Jump(offset) if block.end == last + 2 => body.target(last + 1, offset),
                    _ => next,
                };
                out.push(Piece::Jump(next));
            }
            _ => {}
        }
        out
    }

    /// BLR x18: the call goes to a sequence that loads the address and jumps.
    fn call(&self, at: usize) -> Result<Run, Error> {
        let word = self.body.words[at];
        if word & 0xffff_fc1f != 0xd63f_0000 {
            return Err(self.error(at, "authenticated call through x18"));
        }
        let free = CANDIDATES & !self.before[at] & !flow::X30;
        let value = choose(free & 0x3_0000).or_else(|| choose(free));
        let value =
            value.ok_or_else(|| self.error(at, "no free register for the address of a call"))?;
        let jump = 0xd61f_0000 | u32::from(value) << 5;
        let pieces = vec![base(value), slot(true, value, value), Piece::Word(jump)];
        Ok(Run {
            first: at,
            last: at,
            call: true,
            pieces,
        })
    }

    /// Divides the instructions of a block that use the slot into runs, at the least cost.
    fn runs(
        &self,
        block: &flow::Block,
        report: &mut Report,
        out: &mut Vec<Run>,
    ) -> Result<(), Error> {
        let code = &self.body.code;
        let uses: Vec<usize> = (block.first..block.end)
            .filter(|at| {
                let (reads, writes) = self.uses_slot(*at);
                reads || writes
            })
            .collect();
        // Cheapest cost of the first n uses, and the first use of the last run in it. Some numbers of uses can have
        // no cost: the rest of a load-exclusive's run is still to come.
        const NO_WAY: u32 = u32::MAX;
        let mut best: Vec<(u32, usize, Option<Plan>)> = vec![(0, 0, None)];
        for end in 0..uses.len() {
            let last = uses[end];
            if calls_something(&code[last]) {
                let (cost, ..) = best[end];
                best.push((cost, end, None));
                continue;
            }
            let mut choice = (NO_WAY, end, None);
            for start in (0..=end).rev() {
                const LONGEST_GAP: usize = 24;
                if start < end && uses[start + 1] - uses[start] > LONGEST_GAP {
                    break;
                }
                if start < end
                    && (self.body.unknown_jumps != 0 || calls_something(&code[uses[start]]))
                {
                    break;
                }
                if best[start].0 == NO_WAY {
                    continue;
                }
                if let Some(plan) = self.plan(uses[start], last) {
                    let cost = best[start].0 + plan.cost;
                    if cost < choice.0 {
                        choice = (cost, start, Some(plan));
                    }
                }
            }
            best.push(choice);
        }
        if best[uses.len()].0 == NO_WAY {
            let at = best
                .iter()
                .position(|(cost, ..)| *cost == NO_WAY)
                .unwrap_or(1)
                - 1;
            return Err(self.error(uses[at], "no register can stand in for x18"));
        }
        let mut end = uses.len();
        let from = out.len();
        while end > 0 {
            let (_, start, plan) = best[end];
            let last = uses[end - 1];
            let run = match plan {
                None => {
                    report.loads += 1;
                    report.dead += 1;
                    self.call(last)?
                }
                Some(plan) => {
                    report.loads += u32::from(plan.load);
                    report.stores += u32::from(plan.store.is_some());
                    let registers = 1 + u32::from(plan.store.is_some());
                    let spilled = u32::from(plan.value_spilled)
                        + u32::from(plan.store.is_some_and(|s| s.base_spilled));
                    report.spilled += spilled;
                    report.dead += registers - spilled;
                    Run {
                        first: plan.first,
                        last: plan.last,
                        call: false,
                        pieces: self.sequence(&plan),
                    }
                }
            };
            report.runs += 1;
            report.moved += (run.last - run.first + 1) as u32;
            report.moved_virtual += (run.first..=run.last)
                .filter(|at| code[*at].names(18))
                .count() as u32;
            out.push(run);
            end = start;
        }
        out[from..].reverse();
        Ok(())
    }
}

/// The changes of one function.
struct Change {
    words: Vec<(u64, u32)>,
    runs: Vec<Run>,
    report: Report,
}

/// What stands in the place of an instruction that moved with a run it does not begin. Nothing comes here.
const NEVER: u32 = 0xd420_0000 | 0x5218 << 5;

fn change(body: &Body, live: &Live) -> Result<Change, Error> {
    let transform = Transform::new(body, live);
    let mut change = Change {
        words: Vec::new(),
        runs: Vec::new(),
        report: Report::default(),
    };
    for (at, instruction) in body.code.iter().enumerate() {
        if !instruction.names(18) {
            continue;
        }
        change.report.virtual_instructions += 1;
        if instruction.group || (instruction.implied_reads | instruction.implied_writes) & X18 != 0
        {
            return Err(transform.error(at, "x18 in a group of registers"));
        }
        if transform.uses_slot(at) == (false, false) {
            change.words.push((body.vaddr(at), transform.word(at, 18)));
        } else {
            change.words.push((body.vaddr(at), NEVER));
        }
    }
    for block in &body.blocks {
        transform.runs(block, &mut change.report, &mut change.runs)?;
    }
    change.report.renamed = change.report.virtual_instructions - change.report.moved_virtual;
    Ok(change)
}

/// B or BL between two addresses of the library.
fn jump(from: i64, to: i64, call: bool) -> Option<u32> {
    let offset = (to - from) >> 2;
    let word = if call { 0x9400_0000 } else { 0x1400_0000 };
    (-(1 << 25)..1 << 25)
        .contains(&offset)
        .then_some(word | (offset as u32 & 0x3ff_ffff))
}

fn page(register: u8, from: i64, to: i64) -> Option<u32> {
    let pages = (to >> 12) - (from >> 12);
    let bits = pages as u32;
    (-(1 << 20)..1 << 20).contains(&pages).then_some(
        0x9000_0000 | (bits & 3) << 29 | (bits >> 2 & 0x7_ffff) << 5 | u32::from(register),
    )
}

/// Translates a library: `text` holds its segments, `functions` are the ranges of its code in order of address,
/// and `sequences_vaddr` is where the first of the returned sequences will be, in the same address space.
pub fn translate(
    text: &Text,
    functions: &[Function],
    sequences_vaddr: i64,
) -> Result<Output, Error> {
    for (index, function) in functions.iter().enumerate() {
        let follows = index == 0 || functions[index - 1].end <= function.start;
        if (function.start | function.end) & 3 != 0 || function.start >= function.end || !follows {
            return Err(Error {
                vaddr: function.start,
                word: 0,
                why: "function ranges out of order".into(),
            });
        }
    }
    // Code without a description: nothing is known about it, so it must have nothing to translate.
    for pair in functions.windows(2) {
        for vaddr in (pair[0].end..pair[1].start).step_by(4) {
            let word = text.word(vaddr).unwrap_or(0);
            let thread =
                isa::moves_system_register(word) && isa::system_register(word) == isa::TPIDR_EL0;
            if thread || isa::decode(word).is_some_and(|i| i.names(18)) {
                return Err(Error {
                    vaddr,
                    word,
                    why: "needs translation but is in no function".into(),
                });
            }
        }
    }
    let calls = calls::calls(text, functions)?;
    let selected = calls.selected();
    let changes = spread(&selected, |index| {
        let body = calls.read(&functions[*index])?;
        let live = Live::new(&body, &calls, calls.at_return(*index));
        change(&body, &live)
    });
    let mut report = Report {
        functions: functions.len() as u32,
        instructions: functions.iter().map(|f| (f.end - f.start) / 4).sum(),
        virtual_functions: selected.len() as u32,
        thread_reads: calls.thread.len() as u32,
        tables: calls.tables,
        unknown_jumps: calls.unknown_jumps,
        ..Report::default()
    };
    let mut words: BTreeMap<u64, u32> = BTreeMap::new();
    for vaddr in &calls.thread {
        words.insert(*vaddr, thread(text.word(*vaddr).unwrap_or(0)));
    }
    let mut sequences: Vec<u32> = Vec::new();
    for (index, change) in selected.iter().zip(changes) {
        let change = change?;
        let start = functions[*index].start;
        for (total, part) in [
            (
                &mut report.virtual_instructions,
                change.report.virtual_instructions,
            ),
            (&mut report.renamed, change.report.renamed),
            (&mut report.runs, change.report.runs),
            (&mut report.moved, change.report.moved),
            (&mut report.moved_virtual, change.report.moved_virtual),
            (&mut report.loads, change.report.loads),
            (&mut report.stores, change.report.stores),
            (&mut report.dead, change.report.dead),
            (&mut report.spilled, change.report.spilled),
        ] {
            *total += part;
        }
        words.extend(change.words);
        for run in change.runs {
            let from = start + 4 * run.first as u64;
            let far = || Error {
                vaddr: from,
                word: 0,
                why: "sequence out of reach".into(),
            };
            let mut here = sequences_vaddr + 4 * sequences.len() as i64;
            words.insert(from, jump(from as i64, here, run.call).ok_or_else(far)?);
            for piece in &run.pieces {
                match *piece {
                    Piece::Word(word) => sequences.push(word),
                    Piece::Jump(target) => {
                        sequences.push(jump(here, target as i64, false).ok_or_else(far)?)
                    }
                    Piece::Page(register, target) => {
                        sequences.push(page(register, here, target as i64).ok_or_else(far)?);
                    }
                    Piece::Address(register, target) => {
                        sequences.push(page(register, here, target as i64).ok_or_else(far)?);
                        let register = u32::from(register);
                        let low = (target & 0xfff) as u32;
                        sequences.push(0x9100_0000 | low << 10 | register << 5 | register);
                    }
                }
                here += 4 * piece.words() as i64;
            }
        }
    }
    report.sequence_words = sequences.len() as u32;
    let output = Output {
        words: words.into_iter().collect(),
        sequences,
        report,
    };
    prove(&calls, functions, &output, sequences_vaddr)?;
    Ok(output)
}

/// Proves a translation equal to the original without looking at how it was made. `translate` has done this.
pub fn verify(
    text: &Text,
    functions: &[Function],
    output: &Output,
    sequences_vaddr: i64,
) -> Result<(), Error> {
    prove(
        &calls::calls(text, functions)?,
        functions,
        output,
        sequences_vaddr,
    )
}

/// The indirect jumps of a function whose destinations are known, with these. For tests.
#[doc(hidden)]
pub fn destinations(text: &Text, function: &Function) -> Result<Vec<(u64, Vec<u64>)>, Error> {
    let body = calls::read(text, function, &[])?;
    let jumps = body
        .blocks
        .iter()
        .filter(|b| body.code[b.end - 1].flow == Flow::IndirectJump && b.exit == Exit::None);
    let first = |block: &u32| body.vaddr(body.blocks[*block as usize].first);
    Ok(jumps
        .map(|b| (body.vaddr(b.end - 1), b.next.iter().map(first).collect()))
        .collect())
}

fn prove(
    calls: &Calls,
    functions: &[Function],
    output: &Output,
    sequences_vaddr: i64,
) -> Result<(), Error> {
    let checked = spread(&calls.selected(), |index| {
        let body = calls.read(&functions[*index])?;
        let live = Live::new(&body, calls, calls.at_return(*index));
        check::function(&live, output, sequences_vaddr)
    });
    checked.into_iter().collect()
}
