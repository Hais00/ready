// SPDX-License-Identifier: GPL-3.0-only
//! Control flow and register liveness of the functions of a library, for `virtualize`.
//!
//! Every answer errs on the side of "live". What the ABI promises is used only where the code itself does not
//! tell: a call through a register, a function of another library, the callers a function cannot name.
use crate::isa::{self, Address, Flow, Instruction, Relative};

/// Code, constant data and stored addresses of a library.
#[derive(Clone, Default)]
pub struct Text<'a> {
    parts: Vec<(u64, &'a [u8], bool)>,
    pointers: Option<Vec<u64>>,
    landings: Vec<u64>,
    descriptors: Vec<u64>,
}

impl<'a> Text<'a> {
    pub fn new() -> Self {
        Self::default()
    }

    /// Adds an executable segment.
    pub fn code(mut self, vaddr: u64, bytes: &'a [u8]) -> Self {
        self.parts.push((vaddr, bytes, true));
        self
    }

    /// Adds a segment that is neither executable nor writable. Jump tables are read from it.
    pub fn data(mut self, vaddr: u64, bytes: &'a [u8]) -> Self {
        self.parts.push((vaddr, bytes, false));
        self
    }

    /// Every address that relocations store (the addends of R_AARCH64_RELATIVE). With them it is known that no
    /// address of a label exists, so that a jump through a register leaves the function.
    pub fn pointers(mut self, pointers: impl IntoIterator<Item = u64>) -> Self {
        let mut pointers: Vec<u64> = pointers.into_iter().collect();
        pointers.sort_unstable();
        self.pointers = Some(pointers);
        self
    }

    /// Landing pads, from .gcc_except_table. Without them a run of instructions could move although an exception
    /// enters in its middle.
    pub fn landings(mut self, landings: impl IntoIterator<Item = u64>) -> Self {
        self.landings = landings.into_iter().collect();
        self
    }

    /// The places of TLS descriptors (R_AARCH64_TLSDESC). With them a call of one in a form that is not known is
    /// refused; without them it would be taken for an ordinary call.
    pub fn descriptors(mut self, places: impl IntoIterator<Item = u64>) -> Self {
        self.descriptors = places.into_iter().collect();
        self.descriptors.sort_unstable();
        self
    }

    /// Whether the instruction loads the function of a TLS descriptor: LDR Xt, [Xn, #offset] behind the ADRP of Xn.
    pub(crate) fn is_descriptor(&self, body: &Body, at: usize) -> bool {
        const NEAR: usize = 32;
        let word = body.words[at];
        if self.descriptors.is_empty() || word & 0xffc0_0000 != 0xf940_0000 {
            return false;
        }
        let base = word >> 5 & 31;
        let define = (at.saturating_sub(NEAR)..at)
            .rev()
            .find(|i| body.code[*i].writes() >> base & 1 != 0);
        let Some((define, Some(Relative::Adrp(offset)))) =
            define.map(|i| (i, body.code[i].relative))
        else {
            return false;
        };
        let page = (body.vaddr(define) & !0xfff).wrapping_add_signed(offset);
        let place = page.wrapping_add(u64::from(word >> 10 & 0xfff) * 8);
        self.descriptors.binary_search(&place).is_ok()
    }

    /// Addresses inside functions that are reached without a jump.
    pub(crate) fn entries(&self) -> &[u64] {
        &self.landings
    }

    /// Whether an address strictly inside the range may be stored somewhere.
    fn points_inside(&self, start: u64, end: u64) -> bool {
        self.pointers.as_ref().is_none_or(|pointers| {
            let first = pointers.partition_point(|p| *p <= start);
            pointers.get(first).is_some_and(|p| *p < end)
        })
    }

    fn bytes(&self, vaddr: u64, count: usize, code: bool) -> Option<&'a [u8]> {
        self.parts.iter().find_map(|(start, bytes, executable)| {
            let at = usize::try_from(vaddr.checked_sub(*start)?).ok()?;
            if code && !executable {
                return None;
            }
            bytes.get(at..at.checked_add(count)?)
        })
    }

    /// The instruction at `vaddr`.
    pub fn word(&self, vaddr: u64) -> Option<u32> {
        if vaddr & 3 != 0 {
            return None;
        }
        self.bytes(vaddr, 4, true)
            .map(|b| u32::from_le_bytes(b.try_into().unwrap()))
    }

    fn constant(&self, vaddr: u64, count: usize) -> Option<u64> {
        let bytes = self.bytes(vaddr, count, false)?;
        Some(
            bytes
                .iter()
                .rev()
                .fold(0, |value, byte| value << 8 | u64::from(*byte)),
        )
    }
}

pub const X18: u32 = 1 << 18;
/// The frame pointer is left alone: stack walkers follow it at any moment.
pub const X29: u32 = 1 << 29;
pub const X30: u32 = 1 << 30;
/// x0 to x7 and the address of a returned structure
const ARGUMENTS: u32 = 0x1ff;
/// x19 to x29
const PRESERVED: u32 = 0x3ff8_0000;
/// x9 to x18: neither arguments nor preserved. Private agreements between functions would use these.
pub const PRIVATE: u32 = 0x7_fe00;
/// x0 to x18: a call may change them.
pub const CHANGED: u32 = 0x7_ffff;
const ALL: u32 = 0x7fff_ffff;

/// What a block does besides going on to its successors.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Exit {
    None,
    Return,
    /// A jump to another function or into a part of one.
    Tail(u64),
    /// A jump through a register to another function.
    TailIndirect,
    /// A jump whose destinations are not known.
    Unknown,
}

pub struct Block {
    pub first: usize,
    pub end: usize,
    pub next: Vec<u32>,
    pub exit: Exit,
    /// Another function jumps here, or an exception lands.
    pub entered: bool,
    /// Registers have here what the original has in them, whatever way leads to it: `entered`, the first block, and
    /// where nothing is known to lead, be it a block or a loop.
    pub start: bool,
}

pub struct Body {
    pub start: u64,
    pub words: Vec<u32>,
    pub code: Vec<Instruction>,
    pub blocks: Vec<Block>,
    /// Block of each instruction.
    pub block_of: Vec<u32>,
    pub before: Vec<Vec<u32>>,
    pub writes: u32,
    pub tables: usize,
    pub unknown_jumps: usize,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Unknown {
    pub vaddr: u64,
    pub word: u32,
}

impl Body {
    /// Fails with the first word that is not a known instruction. `entries` are the addresses inside functions
    /// to which other functions jump, in order.
    pub fn read(text: &Text, start: u64, end: u64, entries: &[u64]) -> Result<Body, Unknown> {
        let count = ((end - start) / 4) as usize;
        let mut words = Vec::with_capacity(count);
        let mut code = Vec::with_capacity(count);
        let mut writes = 0;
        for vaddr in (start..end).step_by(4) {
            let word = text.word(vaddr).ok_or(Unknown { vaddr, word: 0 })?;
            let instruction = isa::decode(word).ok_or(Unknown { vaddr, word })?;
            writes |= instruction.writes();
            words.push(word);
            code.push(instruction);
        }
        let mut body = Body {
            start,
            words,
            code,
            blocks: Vec::new(),
            block_of: Vec::new(),
            before: Vec::new(),
            writes,
            tables: 0,
            unknown_jumps: 0,
        };
        let first = entries.partition_point(|entry| *entry <= start);
        let entries: Vec<usize> = entries[first..]
            .iter()
            .take_while(|entry| **entry < end)
            .filter_map(|e| body.inside(*e))
            .collect();
        let jumps: Vec<usize> = (0..count)
            .filter(|at| body.code[*at].flow == Flow::IndirectJump)
            .collect();
        let mut tables: Vec<(usize, Vec<usize>)> = Vec::new();
        body.split(&tables, &entries);
        // A table can hide behind another one, whose destinations are blocks nothing is known to reach before.
        // At the end every table is read again with all the edges in place, and only what still holds counts.
        while tables.len() < jumps.len() {
            let known = tables.len();
            for jump in &jumps {
                if !tables.iter().any(|(at, _)| at == jump) {
                    if let Some(table) = body.table(text, *jump, true) {
                        tables.push((*jump, table));
                    }
                }
            }
            if tables.len() == known {
                break;
            }
            body.split(&tables, &entries);
        }
        for _ in 0..8 {
            let held: Vec<_> = tables
                .iter()
                .filter_map(|(at, _)| body.table(text, *at, false).map(|targets| (*at, targets)))
                .collect();
            if held == tables {
                break;
            }
            tables = held;
            body.split(&tables, &entries);
        }
        tables.retain(|(at, targets)| body.table(text, *at, false).as_ref() == Some(targets));
        body.split(&tables, &entries);
        body.tables = tables.len();
        body.unknown_jumps = jumps.len() - tables.len();
        if body.unknown_jumps != 0 && !body.has_labels(text, &tables) {
            for index in 0..body.blocks.len() {
                let (last, exit) = (body.blocks[index].end - 1, body.blocks[index].exit);
                if body.code[last].flow == Flow::IndirectJump
                    && exit == Exit::Unknown
                    && body.pointer(last, (body.words[last] >> 5 & 31) as u8, 6)
                {
                    body.blocks[index].exit = Exit::TailIndirect;
                    body.unknown_jumps -= 1;
                }
            }
        }
        Ok(body)
    }

    /// Whether the program can hold the address of an instruction inside the function, except its first and
    /// except the anchors of the tables.
    fn has_labels(&self, text: &Text, tables: &[(usize, Vec<usize>)]) -> bool {
        if text.points_inside(self.start, self.vaddr(self.code.len())) {
            return true;
        }
        let anchors: Vec<usize> = tables
            .iter()
            .filter_map(|(jump, _)| self.anchor(*jump))
            .collect();
        (0..self.code.len()).any(|at| {
            let address = match self.code[at].relative {
                Some(Relative::Adr(offset)) => Some(self.target(at, offset)),
                Some(Relative::Adrp(_)) => None,
                // The low half of an address formed by ADRP
                _ if self.words[at] >> 23 == 0b100100010 => {
                    let (rd, rn) = (self.words[at] & 31, self.words[at] >> 5 & 31);
                    if rn == 31 || rd == 31 {
                        None
                    } else {
                        self.sum(at, true, 6)
                    }
                }
                _ => None,
            };
            address
                .and_then(|a| self.inside(a))
                .is_some_and(|label| label != 0)
                && !anchors.contains(&at)
        })
    }

    /// Whether every value that `register` can have before `at` was loaded or handed in as it is. An address that was
    /// calculated is the destination of a switch, even where the entries of its table count from the table itself and
    /// no label has an address.
    fn pointer(&self, at: usize, register: u8, depth: u32) -> bool {
        depth != 0
            && self
                .definitions(at, register, false)
                .0
                .into_iter()
                .all(|define| {
                    let word = self.words[define];
                    if word & 0xffe0_ffe0 == 0xaa00_03e0 {
                        return self.pointer(define, (word >> 16 & 31) as u8, depth - 1);
                    }
                    self.code[define].memory.is_some_and(|m| m.load)
                })
    }

    /// The instruction that makes the address to which the entries of a table are added.
    fn anchor(&self, jump: usize) -> Option<usize> {
        let sum = self.definition(jump, (self.words[jump] >> 5 & 31) as u8, false)?;
        self.definition(sum, (self.words[sum] >> 5 & 31) as u8, false)
    }

    /// The value of ADD (immediate) at `at` when its source is a constant.
    fn sum(&self, at: usize, partial: bool, depth: u32) -> Option<u64> {
        let word = self.words[at];
        let value = u64::from(word >> 10 & 0xfff) << if word >> 22 & 1 != 0 { 12 } else { 0 };
        Some(
            self.constant(at, (word >> 5 & 31) as u8, partial, depth)?
                .wrapping_add(value),
        )
    }

    pub fn vaddr(&self, at: usize) -> u64 {
        self.start + 4 * at as u64
    }

    /// The index of an address inside the function.
    pub fn inside(&self, vaddr: u64) -> Option<usize> {
        let offset = vaddr.checked_sub(self.start)?;
        (offset & 3 == 0 && offset / 4 < self.code.len() as u64).then_some((offset / 4) as usize)
    }

    pub fn target(&self, at: usize, offset: i64) -> u64 {
        self.vaddr(at).wrapping_add_signed(offset)
    }

    fn split(&mut self, tables: &[(usize, Vec<usize>)], entries: &[usize]) {
        let count = self.code.len();
        let mut leaders = vec![false; count + 1];
        leaders[0] = true;
        for (at, instruction) in self.code.iter().enumerate() {
            match instruction.flow {
                Flow::Next | Flow::Call(_) | Flow::IndirectCall => continue,
                Flow::Jump(offset) | Flow::Conditional(offset) => {
                    if let Some(target) = self.inside(self.target(at, offset)) {
                        leaders[target] = true;
                    }
                }
                _ => {}
            }
            leaders[at + 1] = true;
        }
        for target in tables
            .iter()
            .flat_map(|(_, targets)| targets)
            .chain(entries)
        {
            leaders[*target] = true;
        }
        let mut block_of = vec![0; count];
        let mut blocks: Vec<Block> = Vec::new();
        for at in 0..count {
            if leaders[at] {
                blocks.push(Block {
                    first: at,
                    end: at,
                    next: Vec::new(),
                    exit: Exit::None,
                    entered: entries.contains(&at),
                    start: false,
                });
            }
            block_of[at] = blocks.len() as u32 - 1;
            blocks.last_mut().unwrap().end = at + 1;
        }
        let mut before = vec![Vec::new(); blocks.len()];
        for index in 0..blocks.len() {
            let last = blocks[index].end - 1;
            let mut next = Vec::new();
            let mut exit = Exit::None;
            let mut jump = |target: u64, next: &mut Vec<u32>| match self.inside(target) {
                Some(target) => next.push(block_of[target]),
                None => exit = Exit::Tail(target),
            };
            let mut falls = false;
            match self.code[last].flow {
                Flow::Next | Flow::Call(_) | Flow::IndirectCall => falls = true,
                Flow::Jump(offset) => jump(self.target(last, offset), &mut next),
                Flow::Conditional(offset) => {
                    jump(self.target(last, offset), &mut next);
                    falls = true;
                }
                Flow::IndirectJump => match tables.iter().find(|(at, _)| *at == last) {
                    Some((_, targets)) => next.extend(targets.iter().map(|t| block_of[*t])),
                    None => exit = Exit::Unknown,
                },
                Flow::Return => exit = Exit::Return,
                Flow::Trap => {}
            }
            if falls {
                if last + 1 < count {
                    next.push(block_of[last + 1]);
                } else if !matches!(self.code[last].flow, Flow::Call(_) | Flow::IndirectCall) {
                    // The function runs into what follows it. After a call it cannot: that call does not return.
                    exit = Exit::Unknown;
                }
            }
            next.sort_unstable();
            next.dedup();
            blocks[index].next = next;
            blocks[index].exit = exit;
        }
        let mut reached = vec![false; blocks.len()];
        blocks
            .iter()
            .flat_map(|b| &b.next)
            .for_each(|next| reached[*next as usize] = true);
        for (index, block) in blocks.iter_mut().enumerate() {
            // Padding between blocks leads nowhere that matters.
            const NOP: u32 = 0xd503_201f;
            if index != 0
                && !reached[index]
                && !block.entered
                && self.words[block.first..block.end].iter().all(|w| *w == NOP)
            {
                block.next.clear();
                block.exit = Exit::None;
            }
            for target in &block.next {
                before[*target as usize].push(index as u32);
            }
        }
        let mut seen = vec![false; blocks.len()];
        for loops in [false, true] {
            for index in 0..blocks.len() {
                let start = index == 0 || blocks[index].entered || before[index].is_empty();
                if !(start || loops && !seen[index]) {
                    continue;
                }
                blocks[index].start = true;
                let mut work = vec![index];
                while let Some(index) = work.pop() {
                    if !std::mem::replace(&mut seen[index], true) {
                        work.extend(blocks[index].next.iter().map(|n| *n as usize));
                    }
                }
            }
        }
        self.blocks = blocks;
        self.block_of = block_of;
        self.before = before;
    }

    /// Where a value of `register` before `at` can come from: this function, its caller. `kills` are the
    /// registers whose value ends at a call.
    pub fn sources(&self, at: usize, register: u8, kills: impl Fn(usize) -> u32) -> (bool, bool) {
        let mask = 1 << register;
        let (mut own, mut caller) = (false, false);
        let mut seen = vec![false; self.blocks.len()];
        let mut work = vec![(self.block_of[at] as usize, at)];
        while let Some((block, end)) = work.pop() {
            let first = self.blocks[block].first;
            let stop = (first..end)
                .rev()
                .find(|i| (self.code[*i].writes() | kills(*i)) & mask != 0);
            if let Some(stop) = stop {
                own |= self.code[stop].writes() & mask != 0;
                continue;
            }
            caller |= block == 0;
            own |= self.blocks[block].entered; // set by the function that jumps here, for all that is known
            for previous in &self.before[block] {
                let previous = *previous as usize;
                if !seen[previous] {
                    seen[previous] = true;
                    work.push((previous, self.blocks[previous].end));
                }
            }
        }
        (own, caller)
    }

    /// The only instruction whose value of `register` can arrive at `at`, not counting `at` itself.
    fn definition(&self, at: usize, register: u8, partial: bool) -> Option<usize> {
        match self.definitions(at, register, partial) {
            (defines, true) if defines.len() == 1 => Some(defines[0]),
            _ => None,
        }
    }

    /// Every instruction whose value of `register` can arrive at `at`, and whether that is all: a value can also
    /// come from the caller or from a call. `partial` skips blocks that nothing is known to reach yet.
    fn definitions(&self, at: usize, register: u8, partial: bool) -> (Vec<usize>, bool) {
        let mask = 1 << register;
        let mut found = Vec::new();
        let mut complete = true;
        let mut seen = vec![false; self.blocks.len()];
        // Blocks, each with the instruction before which to look
        let mut work = vec![(self.block_of[at] as usize, at)];
        while let Some((block, end)) = work.pop() {
            let first = self.blocks[block].first;
            let define = (first..end).rev().find(|i| self.changes(*i) & mask != 0);
            if let Some(define) = define {
                if self.code[define].writes() & mask == 0 {
                    complete = false;
                } else if !found.contains(&define) {
                    found.push(define);
                }
                continue;
            }
            if block == 0 || self.blocks[block].entered {
                complete = false;
            }
            if self.before[block].is_empty() && !partial {
                // Reached by unwinding from a call, if at all.
                for (index, instruction) in self.code.iter().enumerate() {
                    if matches!(instruction.flow, Flow::Call(_) | Flow::IndirectCall) {
                        let caller = self.block_of[index] as usize;
                        if !seen[caller] {
                            seen[caller] = true;
                            work.push((caller, self.blocks[caller].end));
                        }
                    }
                }
            }
            for previous in &self.before[block] {
                let previous = *previous as usize;
                if !seen[previous] {
                    seen[previous] = true;
                    work.push((previous, self.blocks[previous].end));
                }
            }
        }
        (found, complete)
    }

    /// Registers that the instruction may change, when nothing is known about the functions it calls.
    fn changes(&self, at: usize) -> u32 {
        let instruction = &self.code[at];
        match instruction.flow {
            Flow::Call(_) | Flow::IndirectCall => instruction.writes() | !PRESERVED,
            _ => instruction.writes(),
        }
    }

    /// The constant in `register` before `at`, the same from every definition.
    fn constant(&self, at: usize, register: u8, partial: bool, depth: u32) -> Option<u64> {
        if depth == 0 || register == 31 {
            return None;
        }
        let (defines, complete) = self.definitions(at, register, partial);
        if !complete || defines.len() > 4 {
            return None;
        }
        let mut value = None;
        for define in defines {
            let one = self.made(define, partial, depth)?;
            if value.is_some_and(|v| v != one) {
                return None;
            }
            value = Some(one);
        }
        value
    }

    /// The address of the table in `register` before the load at `at`. The load only makes sense with an address of a
    /// table: what a call or the caller seems to leave there comes along ways that are not taken. A value made in
    /// another way could be that of a second table.
    fn base(&self, at: usize, register: u8, partial: bool, depth: u32) -> Option<u64> {
        let (defines, _) = self.definitions(at, register, partial);
        let mut values: Vec<u64> = defines
            .iter()
            .map(|d| self.made(*d, partial, depth))
            .collect::<Option<_>>()?;
        values.dedup();
        match values[..] {
            [value] => Some(value),
            _ => None,
        }
    }

    /// The constant that an instruction makes: ADR, ADRP, sums with an immediate, copies, spilled values.
    fn made(&self, define: usize, partial: bool, depth: u32) -> Option<u64> {
        let word = self.words[define];
        match self.code[define].relative {
            Some(Relative::Adr(offset)) => return Some(self.target(define, offset)),
            Some(Relative::Adrp(offset)) => {
                return Some((self.vaddr(define) & !0xfff).wrapping_add_signed(offset))
            }
            Some(Relative::Literal(_)) => return None,
            None => {}
        }
        if word >> 23 == 0b100100010 {
            return self.sum(define, partial, depth - 1);
        }
        if word & 0xffe0_ffe0 == 0xaa00_03e0 {
            return self.constant(define, (word >> 16 & 31) as u8, partial, depth - 1);
        }
        if word & 0xffc0_03e0 == 0xf940_03e0 {
            // Reloaded from the stack: the only store to that place
            let slot = (word >> 10 & 0xfff) as i32 * 8;
            let mut stores = (0..self.code.len()).filter_map(|i| {
                let memory = self.code[i].memory?;
                let Address::Offset(offset) = memory.address else {
                    return None;
                };
                let near = offset < slot + 8 && offset + i32::from(memory.size) > slot;
                (self.words[i] >> 5 & 31 == 31 && memory.store && near).then_some((i, offset))
            });
            let (store, offset) = stores.next()?;
            if stores.next().is_some() {
                return None;
            }
            // STR and STP (64 bits)
            let stored = match (self.words[store] >> 22, slot - offset) {
                (0b11_1110_0100, 0) | (0b10_1010_0100, 0) => self.words[store] & 31,
                (0b10_1010_0100, 8) => self.words[store] >> 10 & 31,
                _ => return None,
            };
            return self.constant(store, stored as u8, partial, depth - 1);
        }
        None
    }

    /// Reads the table behind an indirect jump: destination = anchor + (table[index] << shift).
    fn table(&self, text: &Text, jump: usize, partial: bool) -> Option<Vec<usize>> {
        const DEPTH: u32 = 6;
        const LONGEST: u64 = 4096;
        let target = (self.words[jump] >> 5 & 31) as u8;
        let sum = self.definition(jump, target, partial)?;
        let word = self.words[sum];
        let (left, right) = ((word >> 5 & 31) as u8, (word >> 16 & 31) as u8);
        // ADD (extended register) or ADD (shifted register), 64 bits
        let (sign, shift) = if word & 0xffe0_0000 == 0x8b20_0000 {
            (Some(word >> 13 & 7), word >> 10 & 7)
        } else if word & 0xffe0_0000 == 0x8b00_0000 {
            (None, word >> 10 & 63)
        } else {
            return None;
        };
        let read = |anchor: u8, entry: u8| {
            let anchor = self.constant(sum, anchor, partial, DEPTH)?;
            let load = self.definition(sum, entry, partial)?;
            let memory = self.code[load].memory?;
            let Address::Register {
                option,
                shift: scale,
            } = memory.address
            else {
                return None;
            };
            let word = self.words[load];
            // Not a store, not a vector
            if !memory.load || memory.store || word >> 26 & 1 != 0 {
                return None;
            }
            let table = self.base(load, (word >> 5 & 31) as u8, partial, DEPTH)?;
            if 1u16 << scale != memory.size {
                return None;
            }
            // Without a comparison the compiler knew that every value has an entry. The table then ends at the
            // latest where a destination would lie outside and not at the end: one too many does no harm here.
            let bound = self.bound(load, (word >> 16 & 31) as u8, option & 1 != 0, partial);
            let signed_load = word >> 23 & 1 != 0;
            let mut targets = Vec::new();
            for index in 0..bound.unwrap_or(LONGEST) {
                let size = usize::from(memory.size);
                let raw = text.constant(table + index * size as u64, size)?;
                let extend =
                    |value: u64, bits: u32| ((value << (64 - bits)) as i64 >> (64 - bits)) as u64;
                let mut value = if signed_load {
                    extend(raw, 8 * size as u32)
                } else {
                    raw
                };
                value = match sign {
                    Some(0) => value & 0xff,
                    Some(1) => value & 0xffff,
                    Some(2) => value & 0xffff_ffff,
                    Some(4) => extend(value, 8),
                    Some(5) => extend(value, 16),
                    Some(6) => extend(value, 32),
                    _ => value,
                };
                let target = anchor.wrapping_add(value << shift);
                match self.inside(target) {
                    Some(target) => targets.push(target),
                    // The end of the function stands for "cannot happen". The table goes on behind it.
                    None if target == self.vaddr(self.code.len()) => {}
                    None if bound.is_none() && !targets.is_empty() => break,
                    None => return None,
                }
                if bound.is_none() && index + 1 == LONGEST {
                    // No end in sight. Bytes can still name only so many destinations.
                    if size != 1 || signed_load || !matches!(sign, None | Some(0) | Some(4)) {
                        return None;
                    }
                    let value = |byte: u64| {
                        if sign == Some(4) {
                            extend(byte, 8)
                        } else {
                            byte
                        }
                    };
                    targets = (0..256)
                        .filter_map(|byte| self.inside(anchor.wrapping_add(value(byte) << shift)))
                        .collect();
                }
            }
            targets.sort_unstable();
            targets.dedup();
            Some(targets)
        };
        read(left, right).or_else(|| if shift == 0 { read(right, left) } else { None })
    }

    /// How many values, from zero, `register` can have before `at`.
    fn bound(&self, at: usize, register: u8, wide: bool, partial: bool) -> Option<u64> {
        let block = self.block_of[at] as usize;
        let compared = if self.redefined(self.blocks[block].first, at, register) {
            None
        } else {
            self.guarded(block, register, wide, partial, &mut Vec::new())
        };
        let made = self.limited(at, register, wide, partial);
        compared.map_or(made, |c| Some(made.map_or(c, |m| m.min(c))))
    }

    /// The bound that the instruction gives which makes the value.
    fn limited(&self, at: usize, register: u8, wide: bool, partial: bool) -> Option<u64> {
        if let Some(define) = self.definition(at, register, partial) {
            let word = self.words[define];
            // AND with low bits, UBFX, copies. A mask of 32 bits in 64 (N clear) is there twice.
            let (long, twice) = (word >> 31 != 0, word >> 22 & 1 == 0);
            if word >> 23 & 0xff == 0b0_0010_0100
                && word >> 16 & 63 == 0
                && word >> 10 & 63 < 12
                && (long != twice || !wide)
            {
                return Some(1 << ((word >> 10 & 63) + 1));
            }
            if word >> 23 & 0xff == 0b1010_0110 {
                let (rotate, last) = (word >> 16 & 63, word >> 10 & 63);
                if last >= rotate && last - rotate < 12 {
                    return Some(1 << (last - rotate + 1));
                }
            }
            if word & 0x7fe0_ffe0 == 0x2a00_03e0 {
                let source = (word >> 16 & 31) as u8;
                return self.bound(define, source, wide && word >> 31 != 0, partial);
            }
        }
        None
    }

    /// The bound that the comparisons on every way into a block give.
    fn guarded(
        &self,
        block: usize,
        register: u8,
        wide: bool,
        partial: bool,
        seen: &mut Vec<usize>,
    ) -> Option<u64> {
        if block == 0
            || self.blocks[block].entered
            || seen.len() > 32
            || (self.before[block].is_empty() && !partial)
        {
            return None;
        }
        seen.push(block);
        let mut widest = None;
        for previous in &self.before[block] {
            let previous = *previous as usize;
            let bound = match self.compared(previous, block, register, wide, partial) {
                Some(bound) => bound,
                None if self.redefined(
                    self.blocks[previous].first,
                    self.blocks[previous].end,
                    register,
                ) =>
                {
                    return None
                }
                None if seen.contains(&previous) => continue,
                None => self.guarded(previous, register, wide, partial, seen)?,
            };
            widest = widest.max(Some(bound));
        }
        widest
    }

    /// The bound given by the comparison and conditional jump that end `previous`, on the way to `block`.
    fn compared(
        &self,
        previous: usize,
        block: usize,
        register: u8,
        wide: bool,
        partial: bool,
    ) -> Option<u64> {
        let last = self.blocks[previous].end - 1;
        let Flow::Conditional(offset) = self.code[last].flow else {
            return None;
        };
        let word = self.words[last];
        if word >> 24 != 0x54 {
            return None;
        }
        let taken = self
            .inside(self.target(last, offset))
            .map(|t| self.block_of[t] as usize)
            == Some(block);
        if taken && self.block_of.get(last + 1).map(|b| *b as usize) == Some(block) {
            return None;
        }
        // The flags can come from the only block before this one.
        let mut at = (previous, last);
        let compare = loop {
            let (block, end) = at;
            let start = self.blocks[block].first;
            if let Some(compare) = (start..end).rev().find(|i| self.code[*i].writes_flags) {
                break compare;
            }
            let [before] = self.before[block][..] else {
                return None;
            };
            if block == 0
                || self.blocks[block].entered
                || before as usize >= block
                || self.redefined(start, end, register)
            {
                return None;
            }
            at = (before as usize, self.blocks[before as usize].end);
        };
        let end = self.blocks[at.0].end.min(last);
        let compared = self.words[compare];
        // CMP with an immediate, or with a register that holds a small one
        let limit = if compared & 0x7f80_001f == 0x7100_001f {
            u64::from(compared >> 10 & 0xfff) << if compared >> 22 & 1 != 0 { 12 } else { 0 }
        } else if compared & 0x7fe0_fc1f == 0x6b00_001f {
            let limit =
                self.words[self.definition(compare, (compared >> 16 & 31) as u8, partial)?];
            if limit & 0x7fe0_0000 != 0x5280_0000 {
                return None;
            }
            u64::from(limit >> 5 & 0xffff)
        } else {
            return None;
        };
        if (compared >> 5 & 31) as u8 != register
            || (wide && compared >> 31 == 0 && !self.narrow(compare, register, partial))
            || self.redefined(compare, end, register)
        {
            return None;
        }
        // Lower or same, lower
        match (word & 15) ^ u32::from(!taken) {
            9 => Some(limit + 1),
            3 => Some(limit),
            _ => None,
        }
    }

    /// Whether a call through a register asks for the address of a thread-local variable. The function behind it
    /// changes no register but x0, and compilers rely on that: LDR Xn, [x0]; ADD x0, x0; BLR Xn.
    pub fn descriptor(&self, at: usize) -> bool {
        at >= 2
            && at < self.words.len()
            && self.words[at - 1] & 0xff80_03ff == 0x9100_0000
            && self.words[at - 2] & 0xffc0_03e0 == 0xf940_0000
            && self.words[at - 2] & 31 == self.words[at] >> 5 & 31
    }

    /// Registers in which no value can survive the instruction because it is a call.
    pub fn kills(&self, at: usize, library: &dyn Library) -> u32 {
        match self.code[at].flow {
            Flow::Call(offset) => library.kills(self.target(at, offset)),
            Flow::IndirectCall if !self.descriptor(at) => CHANGED,
            _ => 0,
        }
    }

    /// Registers that may have another value after the instruction, for calls as far as the library shows.
    pub fn changed(&self, at: usize, library: &dyn Library) -> u32 {
        let instruction = &self.code[at];
        match instruction.flow {
            Flow::Call(offset) => instruction.writes() | library.changes(self.target(at, offset)),
            Flow::IndirectCall if self.descriptor(at) => {
                instruction.writes() | instruction.reads() | 1
            }
            Flow::IndirectCall => instruction.writes() | CHANGED,
            _ => instruction.writes(),
        }
    }

    /// Whether the upper half of `register` is known to be zero before `at`.
    fn narrow(&self, at: usize, register: u8, partial: bool) -> bool {
        self.definition(at, register, partial)
            .is_some_and(|define| {
                self.code[define]
                    .operands()
                    .iter()
                    .any(|o| o.write && o.number == register && !o.wide)
            })
    }

    fn redefined(&self, first: usize, end: usize, register: u8) -> bool {
        (first..end).any(|i| self.changes(i) & 1 << register != 0)
    }
}

/// What a function has to know about the rest of the library.
pub trait Library: Sync {
    /// Registers read by a call of an address, besides those of the ABI.
    fn called(&self, target: u64) -> u32;
    /// Registers in which no caller can keep a value during a call of an address.
    fn kills(&self, target: u64) -> u32;
    /// Registers that a call of an address may change.
    fn changes(&self, target: u64) -> u32;
    /// Registers read after a jump to an address outside the function; None when nothing is known.
    fn entered(&self, target: u64) -> Option<u32>;
}

/// Liveness in one function.
pub struct Live<'a> {
    pub body: &'a Body,
    /// Registers live at the start of each block.
    pub entry: Vec<u32>,
    pub library: &'a dyn Library,
    pub at_return: u32,
}

impl<'a> Live<'a> {
    /// `at_return` are the registers whose values matter to the callers.
    pub fn new(body: &'a Body, library: &'a dyn Library, at_return: u32) -> Self {
        let mut live = Live {
            body,
            entry: vec![0; body.blocks.len()],
            library,
            at_return,
        };
        // use and kill of each block
        let mut effect = Vec::with_capacity(body.blocks.len());
        for block in &body.blocks {
            let none = (block.first..block.end)
                .rev()
                .fold(0, |after, at| live.step(at, after));
            let all = (block.first..block.end)
                .rev()
                .fold(ALL, |after, at| live.step(at, after));
            effect.push((none, all));
        }
        let mut waiting: Vec<bool> = vec![true; body.blocks.len()];
        let mut work: Vec<u32> = (0..body.blocks.len() as u32).collect();
        while let Some(index) = work.pop() {
            let index = index as usize;
            waiting[index] = false;
            let (used, passed) = effect[index];
            let before = used | live.after(index) & passed;
            if before != live.entry[index] {
                live.entry[index] = before;
                for previous in &body.before[index] {
                    if !waiting[*previous as usize] {
                        waiting[*previous as usize] = true;
                        work.push(*previous);
                    }
                }
            }
        }
        live
    }

    /// Live registers at the end of a block.
    pub fn after(&self, block: usize) -> u32 {
        let next = &self.body.blocks[block].next;
        next.iter().fold(self.leaving(block), |live, next| {
            live | self.entry[*next as usize]
        })
    }

    /// Registers that can be read after leaving the function at the end of a block.
    pub fn leaving(&self, block: usize) -> u32 {
        match self.body.blocks[block].exit {
            Exit::None => 0,
            Exit::Return => self.at_return,
            Exit::Tail(target) => self
                .library
                .entered(target)
                .map_or(ALL, |used| used | self.at_return),
            Exit::TailIndirect => ENTERED | self.at_return,
            Exit::Unknown => ALL,
        }
    }

    /// Live registers before an instruction from those after it.
    pub fn step(&self, at: usize, after: u32) -> u32 {
        let instruction = &self.body.code[at];
        let kills = self.body.kills(at, self.library);
        (after & !(instruction.writes() | kills) | instruction.reads() | self.arguments(at)) & ALL
    }

    /// Live registers before and after every instruction.
    pub fn points(&self) -> (Vec<u32>, Vec<u32>) {
        let count = self.body.code.len();
        let (mut before, mut after) = (vec![0; count], vec![0; count]);
        for (index, block) in self.body.blocks.iter().enumerate() {
            let mut live = self.after(index);
            for at in (block.first..block.end).rev() {
                after[at] = live;
                live = self.step(at, live);
                before[at] = live;
            }
        }
        (before, after)
    }

    /// Registers that the function behind a call can read.
    pub fn arguments(&self, at: usize) -> u32 {
        match self.body.code[at].flow {
            Flow::Call(offset) => {
                ARGUMENTS | PRESERVED | self.library.called(self.body.target(at, offset))
            }
            Flow::IndirectCall => ARGUMENTS | PRESERVED,
            _ => 0,
        }
    }
}

/// The registers whose values matter to the callers of a function that changes `clobbers`, itself or through what
/// it calls. A caller in the same library can know that a register is not changed and keep a value there.
pub fn returned(clobbers: u32) -> u32 {
    (ARGUMENTS | PRESERVED | X30 | !clobbers) & ALL
}

/// Registers of the ABI at the entry of a function.
pub const ENTERED: u32 = ARGUMENTS | PRESERVED | X30;
