// SPDX-License-Identifier: GPL-3.0-only
//! Runs one function of a library, original or translated, with made-up registers and memory, and records what
//! can be seen of it: loads, stores, ways taken, calls, the way out.
//!
//! Integer arithmetic, addresses and branches are computed. Any other instruction gives numbers that depend only
//! on the instruction and on the values it reads, which serves to tell whether both versions gave it the same.
use ready_elf_aot::isa::{self, Address, Flow, Relative};
use ready_elf_aot::virtualize::{destinations, Function, Output, Text};
use std::collections::{HashMap, HashSet};

pub const THREAD: u64 = 0x5a00_0000_4000;
pub const SLOT: u64 = THREAD + 4064;
const STACK: u64 = 0x7e00_0000_0000;

pub fn mix(a: u64, b: u64) -> u64 {
    let mut x = (a ^ b.rotate_left(29)).wrapping_mul(0x9e37_79b9_7f4a_7c15);
    x ^= x >> 32;
    x = x.wrapping_mul(0xd6e8_feb8_6659_fd93);
    x ^ x >> 32
}

/// The library as the emulator sees it.
struct Image<'a> {
    /// The translation: changed words, sequences, where they are. None for the original.
    pub changed: Option<(&'a HashMap<u64, u32>, &'a [u32], i64)>,
    pub start: u64,
    pub end: u64,
    /// Words of the function
    pub words: &'a [u32],
    /// Constant bytes of the library
    pub constant: &'a (dyn Fn(u64) -> Option<u64> + Sync),
    /// Registers that a direct call of an address may change
    pub clobbers: &'a (dyn Fn(u64) -> u32 + Sync),
    /// Registers that the function itself, with all that it calls, may change
    pub own: u32,
    /// Destinations of the jumps through tables. Made-up numbers can point behind the end of a table.
    pub destinations: &'a HashSet<u64>,
}

#[derive(Default)]
struct Run {
    pub trace: Vec<(u8, u64, u64)>,
    /// Addresses of instructions executed, in the function or among the sequences
    pub visited: Vec<i64>,
    /// It was still going on at the limit.
    pub unfinished: bool,
}

struct Machine<'a> {
    image: &'a Image<'a>,
    seed: u64,
    x: [u64; 32],
    flags: u64,
    vectors: u64,
    memory: HashMap<u64, u64>,
    run: Run,
}

const LOAD: u8 = 1;
const STORE: u8 = 2;
const WAY: u8 = 3;
const CALL: u8 = 4;
const REGISTER: u8 = 5;
const LEFT: u8 = 6;

fn truncate(value: u64, wide: bool) -> u64 {
    if wide {
        value
    } else {
        value & 0xffff_ffff
    }
}

fn bits(word: u32, low: u32, count: u32) -> u64 {
    u64::from(word >> low & ((1 << count) - 1))
}

fn extend(value: u64, option: u32) -> u64 {
    match option {
        0 => value & 0xff,
        1 => value & 0xffff,
        2 => value & 0xffff_ffff,
        4 => value as i8 as u64,
        5 => value as i16 as u64,
        6 => value as i32 as u64,
        _ => value,
    }
}

fn holds(condition: u32, flags: u64) -> bool {
    let (n, z, c, v) = (
        flags & 8 != 0,
        flags & 4 != 0,
        flags & 2 != 0,
        flags & 1 != 0,
    );
    let value = match condition >> 1 {
        0 => z,
        1 => c,
        2 => n,
        3 => v,
        4 => c && !z,
        5 => n == v,
        6 => n == v && !z,
        _ => return true,
    };
    value != (condition & 1 != 0)
}

/// Sum and flags
fn add(a: u64, b: u64, carry: bool, wide: bool) -> (u64, u64) {
    let (a, b) = (truncate(a, wide), truncate(b, wide));
    let sum = u128::from(a) + u128::from(b) + u128::from(carry);
    let size = if wide { 64 } else { 32 };
    let value = truncate(sum as u64, wide);
    let sign = |v: u64| v >> (size - 1) & 1;
    let over = sign(a) == sign(b) && sign(a) != sign(value);
    let flags = sign(value) << 3
        | u64::from(value == 0) << 2
        | u64::from(sum >> size != 0) << 1
        | u64::from(over);
    (value, flags)
}

fn logical(word: u32, a: u64, b: u64, wide: bool) -> (u64, Option<u64>) {
    let value = truncate(
        match word >> 29 & 3 {
            0 => a & b,
            1 => a | b,
            2 => a ^ b,
            _ => a & b,
        },
        wide,
    );
    let sign = value >> if wide { 63 } else { 31 } & 1;
    (
        value,
        (word >> 29 & 3 == 3).then_some(sign << 3 | u64::from(value == 0) << 2),
    )
}

fn bitmask(word: u32, wide: bool) -> u64 {
    let (n, rotate, ones) = (bits(word, 22, 1), bits(word, 16, 6), bits(word, 10, 6));
    let length = 63 - (n << 6 | !ones & 63).leading_zeros();
    let size = 1u32 << length;
    let mask = u64::from(size - 1);
    let element = (1u128 << ((ones & mask) + 1)) - 1;
    let rotate = (rotate & mask) as u32;
    let limit = (1u128 << size) - 1;
    let element = ((element >> rotate | element << (size - rotate)) & limit) as u64;
    let mut out = 0;
    for at in (0..64).step_by(size as usize) {
        out |= element << at;
    }
    truncate(out, wide)
}

impl Machine<'_> {
    fn read(&self, register: u8, sp: bool, wide: bool) -> u64 {
        if register == 31 && !sp {
            0
        } else {
            truncate(self.x[usize::from(register)], wide)
        }
    }

    fn write(&mut self, register: u8, sp: bool, wide: bool, value: u64) {
        if register != 31 || sp {
            self.x[usize::from(register)] = truncate(value, wide);
        }
    }

    fn cell(&self, address: u64) -> u64 {
        let address = address & !7;
        if let Some(value) = self.memory.get(&address) {
            return *value;
        }
        if let Some(value) = (self.image.constant)(address) {
            return value;
        }
        let random = mix(self.seed, address);
        match random & 7 {
            0 | 1 => 0,
            2 | 3 => random >> 57,
            4 => 0x6100_0000_0000 | random >> 40 << 4,
            _ => random,
        }
    }

    fn load(&mut self, address: u64, size: u64) -> u64 {
        let shift = (address & 7) * 8;
        let mut value = self.cell(address) >> shift;
        if shift != 0 && (address & 7) + size > 8 {
            value |= self.cell(address + 8) << (64 - shift);
        }
        if size < 8 {
            value & ((1 << (8 * size)) - 1)
        } else {
            value
        }
    }

    fn store(&mut self, address: u64, size: u64, value: u64) {
        for byte in 0..size {
            let at = address + byte;
            let shift = (at & 7) * 8;
            let cell = self.cell(at) & !(0xff << shift) | (value >> (8 * byte) & 0xff) << shift;
            self.memory.insert(at & !7, cell);
        }
    }

    fn event(&mut self, kind: u8, a: u64, b: u64) {
        self.run.trace.push((kind, a, b));
    }

    fn word(&self, pc: i64) -> Option<(u32, bool)> {
        let image = self.image;
        if pc >= image.start as i64 && pc < image.end as i64 {
            let word = image
                .changed
                .and_then(|(words, ..)| words.get(&(pc as u64)).copied());
            return Some((
                word.unwrap_or_else(|| image.words[(pc as u64 - image.start) as usize / 4]),
                false,
            ));
        }
        let (_, sequences, base) = image.changed?;
        let index = pc.checked_sub(base)?;
        (index >= 0).then(|| sequences.get(index as usize / 4).map(|word| (*word, true)))?
    }

    fn registers(&mut self, set: u32) {
        for register in (0..32u64).filter(|r| set & 1 << r != 0) {
            let value = if register == 18 {
                self.virtual_x18()
            } else {
                self.x[register as usize]
            };
            self.event(REGISTER, register, value);
        }
    }

    fn virtual_x18(&self) -> u64 {
        if self.image.changed.is_some() {
            self.cell(SLOT)
        } else {
            self.x[18]
        }
    }

    fn call(&mut self, target: u64, clobbers: u32) {
        const NEEDED: u32 = 0xbff8_01ff;
        self.event(CALL, target, 0);
        self.registers(NEEDED);
        let count = self.run.trace.len() as u64;
        for register in (0..19).filter(|r| clobbers & 1 << r != 0) {
            let value = self.x_after(count, register);
            if register == 18 && self.image.changed.is_some() {
                self.memory.insert(SLOT, value);
            } else {
                self.x[register as usize] = value;
            }
        }
        self.flags = mix(count, 77) & 15;
        self.vectors = mix(self.vectors, count);
    }

    fn x_after(&self, count: u64, register: u64) -> u64 {
        let random = mix(mix(self.seed, count), register);
        if random & 3 == 0 {
            random >> 60
        } else {
            random
        }
    }
}

/// Runs until the function is left, `limit` instructions of the original are done or `events` recorded.
fn run(image: &Image, seed: u64, limit: usize, events: usize) -> Run {
    let mut m = Machine {
        image,
        seed,
        x: [0; 32],
        flags: mix(seed, 1) & 15,
        vectors: mix(seed, 2),
        memory: HashMap::new(),
        run: Run::default(),
    };
    for register in 0..31u64 {
        let random = mix(mix(seed, 3), register);
        m.x[register as usize] = match random & 3 {
            0 => 0x6000_0000_0000 | (random >> 30 & 0xffff_fff0),
            1 => 0x6000_0000_0000 | register << 32,
            2 => random >> 58,
            _ => random,
        };
    }
    m.x[31] = STACK;
    if image.changed.is_some() {
        m.memory.insert(SLOT, m.x[18]);
    }
    let mut pc = image.start as i64;
    // Jumps and helpers are not counted, but a program of jumps alone has to end too.
    let (mut steps, mut all) = (0, 0);
    // Where a call through a sequence returns to
    let mut calling = false;
    while steps < limit && all < 16 * limit && m.run.trace.len() < events {
        all += 1;
        let Some((word, sequence)) = m.word(pc) else {
            // Left by a jump
            let target = pc as u64;
            m.event(LEFT, target, 0);
            m.registers(!(image.own & 0x7_fe00) & !(1 << 18));
            return m.run;
        };
        m.run.visited.push(pc);
        let i = isa::decode(word).expect("a known word");
        if image.changed.is_some() {
            // Darwin's right at any moment
            m.x[18] = mix(seed, steps as u64);
        }
        let base = (word >> 5 & 31) as u8;
        let helper = sequence
            && match i.memory.map(|memory| memory.address) {
                Some(Address::Offset(4064)) => m.x[usize::from(base)] == THREAD,
                Some(Address::Offset(offset)) => base == 31 && offset < 0,
                _ => false,
            };
        let jump = matches!(i.flow, Flow::Jump(_));
        let mut next = pc + 4;
        steps += usize::from(!helper && !jump);
        match i.flow {
            Flow::Jump(offset) => next = pc + offset,
            Flow::Conditional(offset) => {
                let value = i
                    .operands()
                    .first()
                    .map(|o| m.read(o.number, false, o.wide));
                let zero = match value {
                    None => holds(word & 15, m.flags),
                    Some(value) if word >> 25 & 1 == 0 => (value == 0) == (word >> 24 & 1 == 0),
                    Some(value) => {
                        let bit = bits(word, 19, 5) | bits(word, 31, 1) << 5;
                        (value >> bit & 1 != 0) == (word >> 24 & 1 != 0)
                    }
                };
                // Now and then the other way, to see more of the function. The number of events is the same in
                // both versions at this point.
                let events = m.run.trace.len() as u64;
                let taken = zero ^ (mix(mix(seed, 5), events).is_multiple_of(2 + seed % 4));
                m.event(WAY, u64::from(taken), value.unwrap_or(m.flags));
                if taken {
                    next = pc + offset;
                }
            }
            Flow::Call(offset) => {
                let target = pc + offset;
                m.x[30] = next as u64;
                if m.image.changed.is_some_and(|(_, sequences, from)| {
                    target >= from && target < from + 4 * sequences.len() as i64
                }) {
                    calling = true;
                    next = target;
                } else {
                    m.call(target as u64, (image.clobbers)(target as u64));
                }
            }
            Flow::IndirectCall => {
                let target = m.read(base, false, true);
                m.x[30] = next as u64;
                // The address of a thread-local variable: LDR Xn, [x0]; ADD x0, x0; BLR Xn
                let before = |n: i64| m.word(pc - 4 * n).map_or(0, |(word, _)| word);
                let descriptor = before(1) & 0xff80_03ff == 0x9100_0000
                    && before(2) & 0xffc0_03e0 == 0xf940_0000;
                m.call(target, if descriptor { 1 } else { 0x7_ffff });
            }
            Flow::IndirectJump if calling => {
                calling = false;
                let target = m.read(base, false, true);
                next = m.x[30] as i64;
                // Across a descriptor call other registers survive; the original's words tell.
                let at = |n: u64| {
                    let index = ((next as u64 - image.start) / 4).checked_sub(n);
                    index.map_or(0, |index| image.words[index as usize])
                };
                let descriptor =
                    at(2) & 0xff80_03ff == 0x9100_0000 && at(3) & 0xffc0_03e0 == 0xf940_0000;
                m.call(target, if descriptor { 1 } else { 0x7_ffff });
            }
            Flow::IndirectJump => {
                next = m.read(base, false, true) as i64;
                let target = next as u64;
                // In a function with tables a jump elsewhere can be a tail call too; its registers go unchecked.
                if !image.destinations.is_empty() && !image.destinations.contains(&target) {
                    m.event(LEFT, target, 3);
                    return m.run;
                }
            }
            Flow::Return => {
                let target = m.read(base, false, true);
                m.event(LEFT, target, 1);
                m.registers(!(image.own & 0x7_fe00) & !(1 << 18));
                return m.run;
            }
            Flow::Trap => {
                m.event(LEFT, 0, 2);
                return m.run;
            }
            Flow::Next => step(&mut m, word, pc, &i, helper),
        }
        pc = next;
    }
    m.run.unfinished = true;
    m.run
}

fn step(m: &mut Machine, word: u32, pc: i64, i: &isa::Instruction, helper: bool) {
    let (rd, rn, rm) = (
        (word & 31) as u8,
        (word >> 5 & 31) as u8,
        (word >> 16 & 31) as u8,
    );
    let wide = word >> 31 != 0;
    match i.relative {
        Some(Relative::Adr(offset)) => return m.write(rd, false, true, (pc + offset) as u64),
        Some(Relative::Adrp(offset)) => {
            return m.write(rd, false, true, ((pc & !0xfff) + offset) as u64)
        }
        _ => {}
    }
    if isa::moves_system_register(word)
        && matches!(
            isa::system_register(word),
            isa::TPIDR_EL0 | isa::TPIDRRO_EL0
        )
    {
        return m.write(rd, false, true, THREAD);
    }
    if i.memory.is_some() {
        return access(m, word, i, helper);
    }
    let group = word >> 23 & 63;
    if group >> 1 == 0b10001 && group & 1 == 0 {
        // ADD and SUB (immediate)
        let value = bits(word, 10, 12) << if word >> 22 & 1 != 0 { 12 } else { 0 };
        let subtract = word >> 30 & 1 != 0;
        let (sum, flags) = add(
            m.read(rn, true, wide),
            if subtract { !value } else { value },
            subtract,
            wide,
        );
        let sets = word >> 29 & 1 != 0;
        if sets {
            m.flags = flags;
        }
        return m.write(rd, !sets, wide, sum);
    }
    if group == 0b100100 {
        let (value, flags) = logical(word, m.read(rn, false, wide), bitmask(word, wide), wide);
        m.flags = flags.unwrap_or(m.flags);
        return m.write(rd, flags.is_none(), wide, value);
    }
    if group == 0b100101 {
        let (value, shift) = (bits(word, 5, 16), 16 * bits(word, 21, 2));
        let value = match word >> 29 & 3 {
            0 => !(value << shift),
            2 => value << shift,
            _ => m.read(rd, false, wide) & !(0xffff << shift) | value << shift,
        };
        return m.write(rd, false, wide, value);
    }
    if group == 0b100110 && word >> 29 & 3 != 1 {
        // SBFM and UBFM
        let size = if wide { 64 } else { 32 };
        let (rotate, last) = (bits(word, 16, 6) as u32, bits(word, 10, 6) as u32);
        let source = m.read(rn, false, wide);
        let (width, left) = if last >= rotate {
            (last - rotate + 1, 0)
        } else {
            (last + 1, size - rotate)
        };
        let field = if last >= rotate {
            source >> rotate
        } else {
            source
        };
        let mut value = field << (64 - width);
        value = if word >> 29 & 3 == 0 {
            (value as i64 >> (64 - width)) as u64
        } else {
            value >> (64 - width)
        };
        return m.write(rd, false, wide, value << left);
    }
    let shifted = |value: u64| {
        let amount = bits(word, 10, 6) as u32;
        match word >> 22 & 3 {
            0 => value << amount,
            1 => value >> amount,
            2 if wide => (value as i64 >> amount) as u64,
            2 => truncate((value as u32 as i32 >> amount) as u32 as u64, false),
            _ if wide => value.rotate_right(amount),
            _ => u64::from((value as u32).rotate_right(amount)),
        }
    };
    if word >> 24 & 31 == 0b01010 {
        let mut other = truncate(shifted(m.read(rm, false, wide)), wide);
        if word >> 21 & 1 != 0 {
            other = !other;
        }
        let (value, flags) = logical(word, m.read(rn, false, wide), other, wide);
        m.flags = flags.unwrap_or(m.flags);
        return m.write(rd, false, wide, value);
    }
    if word >> 24 & 31 == 0b01011 {
        let extended = word >> 21 & 1 != 0;
        let other = if extended {
            extend(m.read(rm, false, true), word >> 13 & 7) << bits(word, 10, 3)
        } else {
            shifted(m.read(rm, false, wide))
        };
        let subtract = word >> 30 & 1 != 0;
        let sets = word >> 29 & 1 != 0;
        let (sum, flags) = add(
            m.read(rn, extended, wide),
            if subtract { !other } else { other },
            subtract,
            wide,
        );
        if sets {
            m.flags = flags;
        }
        return m.write(rd, extended && !sets, wide, sum);
    }
    if word >> 21 & 255 == 0b11010100 {
        // CSEL, CSINC, CSINV and CSNEG
        let value = if holds(word >> 12 & 15, m.flags) {
            m.read(rn, false, wide)
        } else {
            let value = m.read(rm, false, wide);
            let value = if word >> 30 & 1 != 0 { !value } else { value };
            value.wrapping_add(bits(word, 10, 1))
        };
        return m.write(rd, false, wide, value);
    }
    if word >> 21 & 255 == 0b11010010 {
        // CCMP and CCMN
        m.flags = if holds(word >> 12 & 15, m.flags) {
            let other = if word >> 11 & 1 != 0 {
                u64::from(rm)
            } else {
                m.read(rm, false, wide)
            };
            let subtract = word >> 30 & 1 != 0;
            add(
                m.read(rn, false, wide),
                if subtract { !other } else { other },
                subtract,
                wide,
            )
            .1
        } else {
            bits(word, 0, 4)
        };
        return;
    }
    // Everything else: numbers made of what it is and what it reads
    let result = other(m, word, i, 0);
    for (index, operand) in i.operands().iter().enumerate().filter(|(_, o)| o.write) {
        m.write(
            operand.number,
            operand.sp,
            operand.wide,
            mix(result, index as u64),
        );
    }
}

/// A number for an instruction and its inputs; vector registers count as one input and one output.
fn other(m: &mut Machine, word: u32, i: &isa::Instruction, more: u64) -> u64 {
    let bare = i
        .operands()
        .iter()
        .filter(|o| o.number != 31)
        .fold(word, |word, o| word & !(31 << o.shift));
    let mut result = mix(u64::from(bare), more);
    for operand in i.operands().iter().filter(|o| o.read) {
        result = mix(result, m.read(operand.number, operand.sp, operand.wide));
    }
    for register in (0..31).filter(|r| i.implied_reads & 1 << r != 0) {
        result = mix(result, m.x[register as usize]);
    }
    if i.reads_flags {
        result = mix(result, m.flags);
    }
    if word >> 26 & 1 != 0 && word >> 28 & 1 == 0 || word >> 25 & 7 == 7 {
        result = mix(result, m.vectors);
        m.vectors = mix(result, 9);
    }
    if i.writes_flags {
        m.flags = mix(result, 8) & 15;
    }
    for register in (0..31u64).filter(|r| i.implied_writes & 1 << r != 0) {
        m.x[register as usize] = mix(result, 100 + register);
    }
    result
}

fn access(m: &mut Machine, word: u32, i: &isa::Instruction, helper: bool) {
    let memory = i.memory.unwrap();
    let base = (word >> memory.base & 31) as u8;
    let start = m.read(base, true, true);
    let rm = (word >> 16 & 31) as u8;
    let (address, after) = match memory.address {
        Address::Offset(offset) => (start.wrapping_add_signed(offset.into()), None),
        Address::Pre(offset) => {
            let address = start.wrapping_add_signed(offset.into());
            (address, Some(address))
        }
        Address::Post(offset) => (start, Some(start.wrapping_add_signed(offset.into()))),
        Address::PostRegister => (start, Some(start.wrapping_add(m.read(rm, false, true)))),
        Address::Register { option, shift } => (
            start.wrapping_add(extend(m.read(rm, false, true), option.into()) << shift),
            None,
        ),
        Address::Other => (start, None),
    };
    // What a sequence puts below the stack pointer stays apart: the original has nothing there, and could find it
    // later where it reads stack memory before writing it.
    let address = if helper && base == 31 {
        address | 1 << 62
    } else {
        address
    };
    let size = u64::from(memory.size);
    let plain = word >> 26 & 1 == 0
        && word >> 28 & 3 != 0
        && !i.exclusive
        && !(memory.load && memory.store);
    let pair = word >> 27 & 7 == 0b101;
    if !helper {
        m.event(if memory.store { STORE } else { LOAD }, address, size);
    }
    if plain && size != 0 {
        // Single registers and pairs of general-purpose registers
        let part = if pair { size / 2 } else { size };
        let data: Vec<_> = i
            .operands()
            .iter()
            .filter(|o| o.shift == 0 || (pair && o.shift == 10))
            .copied()
            .collect();
        for operand in data {
            let at = address.wrapping_add(if operand.shift == 10 { part } else { 0 });
            if memory.store {
                let value = m.read(operand.number, false, operand.wide);
                if !helper {
                    m.event(
                        STORE,
                        value & if part < 8 { (1 << (8 * part)) - 1 } else { !0 },
                        0,
                    );
                }
                m.store(at, part, value);
            } else {
                let mut value = m.load(at, part);
                // LDRSB to LDRSW and LDPSW extend the sign.
                let signed = if pair {
                    word >> 30 == 1
                } else {
                    word >> 23 & 1 != 0 && part < 8
                };
                if signed {
                    let shift = 64 - 8 * part;
                    value = ((value << shift) as i64 >> shift) as u64;
                }
                m.write(operand.number, false, operand.wide, value);
            }
        }
    } else if size != 0 {
        let mut loaded = 0;
        if memory.load {
            for at in (0..size).step_by(8) {
                loaded = mix(loaded, m.load(address + at, 8.min(size)));
            }
        }
        let result = other(m, word, i, loaded);
        if memory.store {
            m.event(STORE, result, 0);
            for at in (0..size).step_by(8) {
                m.store(address + at, 8.min(size), mix(result, at));
            }
        }
        for (index, operand) in i
            .operands()
            .iter()
            .enumerate()
            .filter(|(_, o)| o.write && o.shift != memory.base)
        {
            m.write(
                operand.number,
                operand.sp,
                operand.wide,
                mix(result, index as u64),
            );
        }
    }
    if let Some(after) = after {
        m.write(base, true, true, after);
    }
}

/// Registers that each function, with all that it calls, may change; from the code alone.
fn clobbers(text: &Text, functions: &[Function]) -> HashMap<u64, u32> {
    const ANY: u32 = 0x7_ffff;
    let starts: HashMap<u64, usize> = functions
        .iter()
        .enumerate()
        .map(|(i, f)| (f.start, i))
        .collect();
    let mut own = vec![0; functions.len()];
    let mut callers: Vec<Vec<u32>> = vec![Vec::new(); functions.len()];
    for (index, f) in functions.iter().enumerate() {
        for vaddr in (f.start..f.end).step_by(4) {
            let word = |vaddr| text.word(vaddr).unwrap();
            let i = isa::decode(word(vaddr)).unwrap();
            own[index] |= i.writes() & ANY;
            match i.flow {
                Flow::Call(offset) | Flow::Jump(offset) | Flow::Conditional(offset) => {
                    let target = vaddr.wrapping_add_signed(offset);
                    if target < f.start || target >= f.end {
                        match starts.get(&target) {
                            Some(callee) => callers[*callee].push(index as u32),
                            None => own[index] |= ANY,
                        }
                    }
                }
                Flow::IndirectCall => {
                    let before = |n: u64| {
                        if vaddr >= f.start + 4 * n {
                            word(vaddr - 4 * n)
                        } else {
                            0
                        }
                    };
                    if before(1) & 0xff80_03ff != 0x9100_0000
                        || before(2) & 0xffc0_03e0 != 0xf940_0000
                    {
                        own[index] |= ANY;
                    }
                }
                Flow::IndirectJump => own[index] |= ANY,
                _ => {}
            }
        }
    }
    let mut work: Vec<usize> = (0..own.len()).collect();
    while let Some(index) = work.pop() {
        for caller in &callers[index] {
            let caller = *caller as usize;
            if own[caller] | own[index] != own[caller] {
                own[caller] |= own[index];
                work.push(caller);
            }
        }
    }
    functions
        .iter()
        .zip(own)
        .map(|(f, own)| (f.start, own))
        .collect()
}

/// Everything needed to run the functions of a library.
pub struct Emulation<'a> {
    text: &'a Text<'a>,
    /// Eight constant bytes of the library
    constant: &'a (dyn Fn(u64) -> Option<u64> + Sync),
    clobbers: HashMap<u64, u32>,
}

#[derive(Default)]
pub struct Seen {
    pub runs: usize,
    pub left: usize,
    pub events: usize,
    pub x18: HashSet<i64>,
    pub sequences: HashSet<i64>,
}

impl<'a> Emulation<'a> {
    pub fn new(
        text: &'a Text<'a>,
        functions: &[Function],
        constant: &'a (dyn Fn(u64) -> Option<u64> + Sync),
    ) -> Self {
        Emulation {
            text,
            constant,
            clobbers: clobbers(text, functions),
        }
    }

    /// Runs a function and its translation from several states. An error is the first difference.
    pub fn compare(
        &self,
        f: &Function,
        changed: &HashMap<u64, u32>,
        output: &Output,
        base: i64,
        seeds: u64,
    ) -> Result<Seen, String> {
        const LIMIT: usize = 4000;
        let clobbered = |target: u64| self.clobbers.get(&target).copied().unwrap_or(0x7_ffff);
        let words: Vec<u32> = (f.start..f.end)
            .step_by(4)
            .map(|v| self.text.word(v).unwrap())
            .collect();
        let original = Image {
            changed: None,
            start: f.start,
            end: f.end,
            words: &words,
            constant: self.constant,
            clobbers: &clobbered,
            own: self.clobbers[&f.start],
            destinations: &destinations(self.text, f)
                .unwrap()
                .into_iter()
                .flat_map(|(_, to)| to)
                .collect(),
        };
        let translated = Image {
            changed: Some((changed, &output.sequences, base)),
            ..original
        };
        let mut seen = Seen::default();
        for seed in 0..seeds {
            let a = run(&original, seed, LIMIT, usize::MAX);
            // A sequence can take several instructions for one, so that the translation needs more to get as far.
            let events = if a.unfinished {
                a.trace.len()
            } else {
                usize::MAX
            };
            let b = run(&translated, seed, 5 * LIMIT, events);
            let short = a.trace.len().min(b.trace.len());
            let same = a.trace[..short] == b.trace[..short] && short == a.trace.len();
            if !same || (!a.unfinished && a.trace.len() != b.trace.len()) {
                let at = a
                    .trace
                    .iter()
                    .zip(&b.trace)
                    .position(|(a, b)| a != b)
                    .unwrap_or(short);
                let common = &a.trace;
                let (a, b) = (a.trace.get(at), b.trace.get(at));
                let before: Vec<_> = common[at.saturating_sub(40)..at]
                    .iter()
                    .filter(|(kind, ..)| *kind != 5)
                    .collect();
                return Err(format!(
                    "{:#x} seed {seed} event {at}: {a:x?} {b:x?} after {before:x?}",
                    f.start
                ));
            }
            seen.runs += 1;
            seen.left += usize::from(!a.unfinished);
            seen.events += a.trace.len();
            seen.x18.extend(a.visited);
            seen.sequences
                .extend(b.visited.into_iter().filter(|v| *v < 0));
        }
        seen.x18.retain(|v| {
            isa::decode(self.text.word(*v as u64).unwrap())
                .unwrap()
                .names(18)
        });
        Ok(seen)
    }
}
