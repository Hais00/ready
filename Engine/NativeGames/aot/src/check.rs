// SPDX-License-Identifier: GPL-3.0-only
//! Proves a translated function equal to the original.
//!
//! Both versions are followed together from the entry. For every register of the new version, for the slot and for
//! the places below the stack pointer, a set says which registers of the original have the same value at that
//! point, whatever way led there. Each original instruction must have its counterpart, which must be the same
//! instruction reading registers with the same values; what it writes is then equal too. Where the function
//! calls, returns or jumps away, every register that the other side can read must hold its own value.
//!
//! This knows the control flow and what callers and callees need (`flow`, `calls`), and nothing of how
//! `virtualize` chose registers or divided runs.
use crate::flow::{Exit, Live, X18};
use crate::isa::{self, Address, Flow, Instruction, Relative};
use crate::virtualize::{Error, Output, SLOT};

/// For each place, the registers of the original with the same value: x0 to x30 of the new version, the slot of
/// x18, the two places below the stack pointer, and TPIDRRO_EL0.
#[derive(Clone, PartialEq, Eq)]
struct State([u32; 35]);

const IN_SLOT: usize = 31;
const BELOW: [usize; 2] = [32, 33];
const THREAD: usize = 34;
/// Besides registers of the original: the place holds TPIDRRO_EL0.
const IS_THREAD: u32 = 1 << 31;

impl State {
    fn new() -> Self {
        let mut places = [0; 35];
        for register in (0..31).filter(|register| *register != 18) {
            places[register] = 1 << register;
        }
        places[IN_SLOT] = X18;
        places[THREAD] = IS_THREAD;
        State(places)
    }

    fn holds(&self, place: u8, register: u8) -> bool {
        self.0[usize::from(place)] & 1 << register != 0
    }

    /// Whether each register of the set is in its own place, x18 in the slot.
    fn missing(&self, registers: u32) -> Option<u32> {
        (0..31).find(|register| {
            let place = if *register == 18 {
                IN_SLOT
            } else {
                *register as usize
            };
            registers & 1 << register != 0 && self.0[place] & 1 << register == 0
        })
    }

    /// The original changes `old` registers.
    fn change(&mut self, old: u32) {
        self.0.iter_mut().for_each(|set| *set &= !old);
    }

    fn meet(&mut self, other: &State) -> bool {
        let mut changed = false;
        for (set, other) in self.0.iter_mut().zip(&other.0) {
            changed |= *set & other != *set;
            *set &= other;
        }
        changed
    }
}

/// Where a way through a block ends: at an instruction of the block, behind the block's last one having taken
/// its jump, or outside having taken a jump away.
enum End {
    At(usize),
    Next(u64),
    Left,
}

struct Check<'a> {
    live: &'a Live<'a>,
    words: Vec<u32>,
    sequences: &'a [u32],
    base: i64,
}

/// Follows a changed function and reports the first instruction for which the versions can differ.
pub(crate) fn function(live: &Live, output: &Output, base: i64) -> Result<(), Error> {
    let body = live.body;
    let mut check = Check {
        live,
        words: body.words.clone(),
        sequences: &output.sequences,
        base,
    };
    let first = output
        .words
        .partition_point(|(vaddr, _)| *vaddr < body.start);
    for (vaddr, word) in &output.words[first..] {
        let Some(at) = body.inside(*vaddr) else { break };
        check.words[at] = *word;
    }
    for (at, word) in check.words.iter().enumerate() {
        let changed =
            body.code[at].names(18) || isa::system_register(body.words[at]) == isa::TPIDR_EL0;
        if !changed && *word != body.words[at] {
            return Err(check.error(at, "changed without need"));
        }
        if isa::decode(*word).is_none_or(|i| i.names(18)) {
            return Err(check.error(at, "still names x18"));
        }
    }
    let mut states: Vec<Option<State>> = vec![None; body.blocks.len()];
    let mut work = Vec::new();
    for (index, block) in body.blocks.iter().enumerate() {
        if block.start {
            states[index] = Some(State::new());
            work.push(index);
        }
    }
    while let Some(index) = work.pop() {
        let state = states[index]
            .clone()
            .expect("a state for every block in line");
        for (next, state) in check.block(index, state)? {
            let next = body.block_of[next] as usize;
            let changed = match &mut states[next] {
                Some(old) => old.meet(&state),
                empty => {
                    *empty = Some(state);
                    true
                }
            };
            if changed && !work.contains(&next) {
                work.push(next);
            }
        }
    }
    Ok(())
}

impl Check<'_> {
    fn error(&self, at: usize, why: &str) -> Error {
        let body = self.live.body;
        Error {
            vaddr: body.vaddr(at),
            word: body.words[at],
            why: format!("not proven: {why}"),
        }
    }

    /// The index of a sequence word at an address.
    fn sequence(&self, address: i64) -> Option<usize> {
        let index = address.checked_sub(self.base)? / 4;
        (index >= 0 && (index as usize) < self.sequences.len()).then_some(index as usize)
    }

    /// Follows a block. Returns the instructions that come next, with the states there.
    fn block(&self, index: usize, state: State) -> Result<Vec<(usize, State)>, Error> {
        let body = self.live.body;
        let block = &body.blocks[index];
        let last = block.end - 1;
        let mut ends = Vec::new();
        let mut ways = vec![(block.first, state)];
        while let Some((mut at, mut state)) = ways.pop() {
            while at < block.end {
                let target = match isa::decode(self.words[at]).map(|i| i.flow) {
                    Some(Flow::Jump(offset)) | Some(Flow::Call(offset))
                        if self.words[at] != body.words[at] =>
                    {
                        self.sequence((body.vaddr(at) as i64).wrapping_add(offset))
                    }
                    _ => None,
                };
                let Some(target) = target else {
                    self.step(at, self.words[at], &mut state)?;
                    at += 1;
                    continue;
                };
                let call = self.words[at] >> 31 != 0;
                for (end, state) in self.run(at, target, call, block.end, state.clone())? {
                    match end {
                        End::At(next) if next < block.end => ways.push((next, state)),
                        End::At(_) => ends.push((Some(body.vaddr(block.end)), state)),
                        End::Next(target) => ends.push((Some(target), state)),
                        End::Left => ends.push((None, state)),
                    }
                }
                break;
            }
            if at == block.end {
                ends.push((None, state));
            }
        }
        let mut out = Vec::new();
        for (target, state) in ends {
            // Ways that the last instruction chose already; None stands for all that it can choose.
            let inside = target.map(|t| body.inside(t));
            if block.exit != Exit::None && !matches!(inside, Some(Some(_))) {
                if let Some(register) = state.missing(self.live.leaving(index)) {
                    return Err(self.error(
                        last,
                        &format!("x{register} differs where the function is left"),
                    ));
                }
            }
            match inside {
                None => out.extend(
                    block
                        .next
                        .iter()
                        .map(|n| (body.blocks[*n as usize].first, state.clone())),
                ),
                Some(Some(next)) => {
                    let known = block
                        .next
                        .iter()
                        .any(|n| body.blocks[*n as usize].first == next);
                    if !known {
                        return Err(self.error(last, "goes where the original does not"));
                    }
                    out.push((next, state));
                }
                Some(None) => {}
            }
        }
        Ok(out)
    }

    /// Follows a sequence in place of the instructions from `at`.
    fn run(
        &self,
        mut at: usize,
        mut place: usize,
        call: bool,
        end: usize,
        mut state: State,
    ) -> Result<Vec<(End, State)>, Error> {
        let body = self.live.body;
        loop {
            let error = |why: &str| self.error(at.min(end - 1), why);
            let word = *self
                .sequences
                .get(place)
                .ok_or_else(|| error("a sequence without an end"))?;
            let here = self.base + 4 * place as i64;
            let instruction =
                isa::decode(word).ok_or_else(|| error("unknown word in a sequence"))?;
            if instruction.names(18) {
                return Err(error("a sequence names x18"));
            }
            if self.helps(at, word, &instruction, &mut state) {
                place += 1;
                continue;
            }
            if let Flow::Jump(offset) = instruction.flow {
                let target = here.wrapping_add(offset) as u64;
                if call {
                    return Err(error("a call that goes elsewhere"));
                }
                if target == body.vaddr(at) {
                    return Ok(vec![(End::At(at), state)]);
                }
                // The original's own jump, taken at once
                return match body.code.get(at).map(|i| i.flow) {
                    Some(Flow::Jump(offset)) if at < end && target == body.target(at, offset) => {
                        Ok(vec![(End::Next(target), state)])
                    }
                    _ => Err(error("a sequence that ends elsewhere")),
                };
            }
            if at >= end {
                return Err(error("a sequence that goes on after its block"));
            }
            let original = &body.code[at];
            match (original.flow, original.relative) {
                (Flow::IndirectCall, _) if call => {
                    // BL set the return address; only the jump is left.
                    let target = (body.words[at] >> 5 & 31) as u8;
                    let jump = word & 0xffff_fc1f == 0xd61f_0000;
                    if !jump || !state.holds((word >> 5 & 31) as u8, target) {
                        return Err(error("a call that goes elsewhere"));
                    }
                    self.call(at, &mut state)?;
                    return Ok(vec![(End::At(at + 1), state)]);
                }
                (Flow::Conditional(offset), _) => {
                    let Flow::Conditional(skip) = instruction.flow else {
                        return Err(error("a branch of the original is missing"));
                    };
                    let field = if original.operands().is_empty() || body.words[at] >> 25 & 1 == 0 {
                        19
                    } else {
                        14
                    };
                    let cover = !(((1u32 << field) - 1) << 5);
                    self.same(at, body.words[at] & cover, word & cover, &mut state)?;
                    let mut out = Vec::new();
                    for (first, wanted) in [
                        (place + 1, body.vaddr(at + 1)),
                        (place + (skip / 4) as usize, body.target(at, offset)),
                    ] {
                        let mut state = state.clone();
                        let mut place = first;
                        loop {
                            let word = *self
                                .sequences
                                .get(place)
                                .ok_or_else(|| error("a sequence without an end"))?;
                            let instruction = isa::decode(word)
                                .ok_or_else(|| error("unknown word in a sequence"))?;
                            if let Flow::Jump(offset) = instruction.flow {
                                let target =
                                    (self.base + 4 * place as i64).wrapping_add(offset) as u64;
                                if target != wanted {
                                    return Err(error("a branch that goes elsewhere"));
                                }
                                out.push((End::Next(target), state));
                                break;
                            }
                            if !self.helps(at, word, &instruction, &mut state) {
                                return Err(error("more than the original after a branch"));
                            }
                            place += 1;
                        }
                    }
                    return Ok(out);
                }
                (Flow::Next, Some(Relative::Adr(_) | Relative::Adrp(_))) => {
                    let mut address = match instruction.relative {
                        Some(Relative::Adrp(offset)) => (here & !0xfff).wrapping_add(offset),
                        _ => return Err(error("an address of the original is missing")),
                    };
                    let register = word & 31;
                    let wanted = match original.relative {
                        Some(Relative::Adr(offset)) => {
                            place += 1;
                            let add = self.sequences.get(place).copied().unwrap_or(0);
                            if add & 0xffc0_03ff != 0x9100_0000 | register << 5 | register {
                                return Err(error("half an address"));
                            }
                            address = address.wrapping_add(i64::from(add >> 10 & 0xfff));
                            body.target(at, offset)
                        }
                        Some(Relative::Adrp(offset)) => {
                            (body.vaddr(at) & !0xfff).wrapping_add_signed(offset)
                        }
                        _ => 0,
                    };
                    if address as u64 != wanted {
                        return Err(error("another address"));
                    }
                    let old = body.words[at] & 31;
                    state.change(1 << old);
                    state.0[register as usize] = 1 << old;
                }
                (Flow::Next, None) => self.step(at, word, &mut state)?,
                (Flow::IndirectJump | Flow::Return, None) => {
                    self.step(at, word, &mut state)?;
                    return Ok(vec![(End::Left, state)]);
                }
                _ => return Err(error("an instruction that cannot move")),
            }
            at += 1;
            place += 1;
        }
    }

    /// Whether a word of a sequence only moves values between registers, the slot and the stack.
    fn helps(&self, at: usize, word: u32, instruction: &Instruction, state: &mut State) -> bool {
        let body = self.live.body;
        let register = (word & 31) as usize;
        if isa::moves_system_register(word) && isa::system_register(word) == isa::TPIDRRO_EL0 {
            let original = body.words.get(at).copied().unwrap_or(0);
            let reads_too = isa::moves_system_register(original)
                && isa::system_register(original) == isa::TPIDR_EL0;
            if word & isa::READS_SYSTEM_REGISTER == 0
                || register == 31
                || (reads_too && matches!(original & 31, r if r == 18 || r as usize == register))
            {
                return false;
            }
            state.0[register] = state.0[THREAD];
            return true;
        }
        let Some(memory) = instruction.memory else {
            return false;
        };
        let base = (word >> 5 & 31) as usize;
        let thread = base < 31 && state.0[base] & IS_THREAD != 0;
        let Address::Offset(offset) = memory.address else {
            return false;
        };
        let load = memory.load;
        // LDR and STR, LDUR and STUR, LDP and STP of 64-bit registers
        let single = word & 0xff80_0000 == 0xf900_0000 || word & 0xffa0_0c00 == 0xf800_0000;
        let pair = word & 0xff80_0000 == 0xa900_0000;
        if register == 31 || !(single || pair) {
            return false;
        }
        let mut place = |place: usize, register: usize| {
            if load {
                state.0[register] = state.0[place];
            } else {
                state.0[place] = state.0[register];
            }
        };
        if single && thread && offset == SLOT as i32 {
            place(IN_SLOT, register);
            return true;
        }
        let below = |offset: i32| match offset {
            -16 => Some(BELOW[0]),
            -8 => Some(BELOW[1]),
            _ => None,
        };
        if base != 31 {
            return false;
        }
        let second = (word >> 10 & 31) as usize;
        match (below(offset), pair) {
            (Some(at), false) => place(at, register),
            (Some(at), true) if at == BELOW[0] && second < 31 => {
                place(at, register);
                place(BELOW[1], second);
            }
            _ => return false,
        }
        true
    }
    /// Follows an instruction and its counterpart.
    fn step(&self, at: usize, word: u32, state: &mut State) -> Result<(), Error> {
        let original = &self.live.body.code[at];
        self.same(at, self.live.body.words[at], word, state)?;
        if matches!(original.flow, Flow::Call(_) | Flow::IndirectCall) {
            return self.call(at, state);
        }
        // What is below the stack pointer does not outlive a change of it or a store there.
        let below = original.memory.is_some_and(|m| {
            let kept = match m.address {
                Address::Offset(offset) => offset >= 0,
                Address::Register { .. } => true,
                _ => false,
            };
            m.store && word >> m.base & 31 == 31 && !kept
        });
        if below || original.writes() & 1 << 31 != 0 {
            BELOW.iter().for_each(|place| state.0[*place] = 0);
        }
        Ok(())
    }

    /// Requires that two words are the same instruction with the same values, and follows what it writes.
    fn same(&self, at: usize, old: u32, new: u32, state: &mut State) -> Result<(), Error> {
        let (Some(a), Some(b)) = (isa::decode(old), isa::decode(new)) else {
            return Err(self.error(at, "unknown word"));
        };
        let bare = |word: u32, instruction: &Instruction| {
            instruction
                .operands()
                .iter()
                .fold(word, |word, o| word & !(31 << o.shift))
        };
        let mut expected = bare(old, &a);
        let thread = isa::moves_system_register(old) && isa::system_register(old) == isa::TPIDR_EL0;
        if thread {
            expected ^= (isa::TPIDR_EL0 ^ isa::TPIDRRO_EL0) << 5;
        }
        if expected != bare(new, &b) || a.operands().len() != b.operands().len() {
            return Err(self.error(at, "another instruction"));
        }
        for (a, b) in a.operands().iter().zip(b.operands()) {
            if (a.number == 31) != (b.number == 31)
                || (a.read && a.number != 31 && !state.holds(b.number, a.number))
            {
                return Err(self.error(
                    at,
                    &format!("x{} does not have the value of x{}", b.number, a.number),
                ));
            }
        }
        if let Some(register) = state.missing(a.implied_reads & !(1 << 31)) {
            return Err(self.error(at, &format!("x{register} differs")));
        }
        state.change(a.writes() & !(1 << 31));
        let written =
            |i: &Instruction, at: usize| i.operands()[at].write && i.operands()[at].number != 31;
        for at in (0..a.operands().len()).filter(|at| written(&b, *at)) {
            state.0[usize::from(b.operands()[at].number)] = 0;
        }
        for at in (0..a.operands().len()).filter(|at| written(&b, *at)) {
            state.0[usize::from(b.operands()[at].number)] |= 1 << a.operands()[at].number;
        }
        for register in (0..31).filter(|register| a.implied_writes & 1 << register != 0) {
            state.0[register] = 1 << register;
        }
        if thread && written(&b, 0) {
            // Other places can hold the same value already.
            let old = 1 << a.operands()[0].number;
            state
                .0
                .iter_mut()
                .filter(|set| **set & IS_THREAD != 0)
                .for_each(|set| *set |= old);
            state.0[usize::from(b.operands()[0].number)] = state.0[THREAD];
        }
        Ok(())
    }

    /// Follows a call, whose own registers have been compared.
    fn call(&self, at: usize, state: &mut State) -> Result<(), Error> {
        let body = self.live.body;
        if let Some(register) = state.missing(self.live.arguments(at)) {
            return Err(self.error(at, &format!("x{register} differs at a call")));
        }
        // What the function behind it leaves in a register is either what it returns there, and then the same in
        // both versions as its own check says, or nothing that the original could rely on.
        let changed = body.changed(at, self.live.library);
        state.change(changed);
        for register in (0..31).filter(|register| changed & 1 << register != 0) {
            state.0[if register == 18 { IN_SLOT } else { register }] = 1 << register;
        }
        BELOW.iter().for_each(|place| state.0[*place] = 0);
        Ok(())
    }
}
