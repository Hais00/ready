// SPDX-License-Identifier: GPL-3.0-only
//! The general-purpose register operands of A64 instructions.
//!
//! `decode` names every bit field of a word that selects a general-purpose register, how the register is
//! used, and what else the translation has to know: implied registers, control flow, PC-relative forms,
//! memory and flags. A word it does not know is `None`, never "no register". Of SVE and SME it knows what a
//! program that does not use them contains: reading the vector length and saving the ZA array.

/// One five-bit register field.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Operand {
    /// Lowest bit of the field.
    pub shift: u8,
    /// Value of the field, 0 to 31.
    pub number: u8,
    /// The instruction uses the 64-bit register. A write of the 32-bit one clears the upper half.
    pub wide: bool,
    /// 31 is the stack pointer here; otherwise it is the zero register.
    pub sp: bool,
    pub read: bool,
    pub write: bool,
}

impl Operand {
    /// The bit of the register in a mask: 0 to 30, 31 for the stack pointer, none for the zero register.
    pub fn mask(&self) -> u32 {
        if self.number == 31 && !self.sp {
            0
        } else {
            1 << self.number
        }
    }
}

/// Where the instruction can continue. Offsets are in bytes from its own address.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Flow {
    Next,
    Jump(i64),
    /// Taken or not taken.
    Conditional(i64),
    Call(i64),
    IndirectJump,
    IndirectCall,
    Return,
    /// Does not continue: udf, brk, hlt, eret.
    Trap,
}

/// Data addresses formed from the instruction's own address.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Relative {
    Adr(i64),
    /// Offset from the 4 KiB page of the instruction.
    Adrp(i64),
    Literal(i64),
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Address {
    /// base + offset
    Offset(i32),
    /// base += offset, then base
    Pre(i32),
    /// base, then base += offset
    Post(i32),
    /// base, then base += register
    PostRegister,
    /// base + register, extended by `option` (bits 15:13 of the word) and shifted left
    Register { option: u8, shift: u8 },
    /// Anything whose extent this module does not describe.
    Other,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Memory {
    pub load: bool,
    pub store: bool,
    /// Bit position of the base register's field.
    pub base: u8,
    pub address: Address,
    /// Bytes touched, 0 for a prefetch or an unknown extent.
    pub size: u16,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Instruction {
    list: [Operand; 4],
    length: u8,
    /// Registers used without a field of their own, or by a field that names a group of registers.
    pub implied_reads: u32,
    pub implied_writes: u32,
    /// A field names a pair or group (CASP, LD64B, SYSP), so it cannot be exchanged alone.
    pub group: bool,
    pub flow: Flow,
    pub relative: Option<Relative>,
    pub memory: Option<Memory>,
    /// Load-exclusive, store-exclusive or CLREX.
    pub exclusive: bool,
    pub reads_flags: bool,
    pub writes_flags: bool,
}

const X30: u32 = 1 << 30;
const SP: u32 = 1 << 31;

const R: u8 = 1;
const W: u8 = 2;
const RW: u8 = 3;

const RD: u8 = 0;
const RN: u8 = 5;
const RA: u8 = 10;
const RM: u8 = 16;

fn bits(word: u32, low: u32, count: u32) -> u32 {
    word >> low & ((1 << count) - 1)
}

fn bit(word: u32, at: u32) -> bool {
    word >> at & 1 != 0
}

fn signed(word: u32, low: u32, count: u32) -> i64 {
    let value = i64::from(bits(word, low, count));
    if value >> (count - 1) != 0 {
        value - (1 << count)
    } else {
        value
    }
}

impl Instruction {
    fn new() -> Self {
        let none = Operand {
            shift: 0,
            number: 31,
            wide: true,
            sp: false,
            read: false,
            write: false,
        };
        Self {
            list: [none; 4],
            length: 0,
            implied_reads: 0,
            implied_writes: 0,
            group: false,
            flow: Flow::Next,
            relative: None,
            memory: None,
            exclusive: false,
            reads_flags: false,
            writes_flags: false,
        }
    }

    fn add(mut self, word: u32, shift: u8, wide: bool, sp: bool, access: u8) -> Self {
        self.list[usize::from(self.length)] = Operand {
            shift,
            number: bits(word, u32::from(shift), 5) as u8,
            wide,
            sp,
            read: access & R != 0,
            write: access & W != 0,
        };
        self.length += 1;
        self
    }

    fn zr(self, word: u32, shift: u8, wide: bool, access: u8) -> Self {
        self.add(word, shift, wide, false, access)
    }

    fn sp(self, word: u32, shift: u8, wide: bool, access: u8) -> Self {
        self.add(word, shift, wide, true, access)
    }

    fn implied(mut self, reads: u32, writes: u32) -> Self {
        self.implied_reads |= reads;
        self.implied_writes |= writes;
        self
    }

    fn flow(mut self, flow: Flow) -> Self {
        self.flow = flow;
        self
    }

    fn flags(mut self, access: u8) -> Self {
        self.reads_flags = access & R != 0;
        self.writes_flags = access & W != 0;
        self
    }

    fn exclusive(mut self) -> Self {
        self.exclusive = true;
        self
    }

    /// Adds the base register (Rn, always 64 bits and SP) and describes the access.
    fn memory(self, word: u32, access: u8, address: Address, size: u32) -> Self {
        let writeback = matches!(
            address,
            Address::Pre(_) | Address::Post(_) | Address::PostRegister
        );
        let mut out = self.sp(word, RN, true, if writeback { RW } else { R });
        out.memory = Some(Memory {
            load: access & R != 0,
            store: access & W != 0,
            base: RN,
            address,
            size: size as u16,
        });
        out
    }

    /// Fields and implied registers of a group of `count` consecutive registers whose first is `number`.
    fn grouped(mut self, number: u32, count: u32, access: u8) -> Self {
        self.group = true;
        for register in number..number + count {
            if register < 31 {
                self = self.implied(
                    if access & R != 0 { 1 << register } else { 0 },
                    if access & W != 0 { 1 << register } else { 0 },
                );
            }
        }
        self
    }

    /// The explicit fields, in the order in which they were found.
    pub fn operands(&self) -> &[Operand] {
        &self.list[..usize::from(self.length)]
    }

    /// Every register read, bit 31 is the stack pointer.
    pub fn reads(&self) -> u32 {
        self.operands()
            .iter()
            .filter(|o| o.read)
            .fold(self.implied_reads, |mask, o| mask | o.mask())
    }

    /// Every register written, bit 31 is the stack pointer.
    pub fn writes(&self) -> u32 {
        self.operands()
            .iter()
            .filter(|o| o.write)
            .fold(self.implied_writes, |mask, o| mask | o.mask())
    }

    pub fn names(&self, register: u8) -> bool {
        (self.reads() | self.writes()) & (1 << register) != 0
    }

    pub fn touches_sp(&self) -> bool {
        (self.reads() | self.writes()) & SP != 0
    }

    pub fn is_branch(&self) -> bool {
        self.flow != Flow::Next
    }

    /// `word` with every explicit field naming `from` changed to `to`.
    pub fn rename(&self, word: u32, from: u8, to: u8) -> u32 {
        self.operands()
            .iter()
            .filter(|o| o.number == from)
            .fold(word, |word, o| {
                word & !(31 << o.shift) | u32::from(to) << o.shift
            })
    }
}

/// `None` for a word this module does not know or that is unallocated.
pub fn decode(word: u32) -> Option<Instruction> {
    match bits(word, 25, 4) {
        0b0000 if word >> 16 == 0 => Some(Instruction::new().flow(Flow::Trap)),
        0b0000 | 0b0010 => scalable(word),
        0b1000 | 0b1001 => immediate(word),
        0b1010 | 0b1011 => system(word),
        0b0100 | 0b0110 | 0b1100 | 0b1110 => memory(word),
        0b0101 | 0b1101 => register(word),
        0b0111 | 0b1111 => vector(word),
        _ => None,
    }
}

/// Vector lengths and the ZA array, as compiler support and unwinding code uses them.
fn scalable(word: u32) -> Option<Instruction> {
    let new = Instruction::new();
    if word >> 24 == 0x04 {
        return match (bits(word, 20, 2), bits(word, 11, 5)) {
            // CNTB to CNTD, then INCB to DECD (scalar)
            (2, 0b11100) if !bit(word, 10) => Some(new.zr(word, RD, true, W)),
            (3, 0b11100) => Some(new.zr(word, RD, true, RW)),
            // ADDVL, ADDPL, RDVL and the streaming forms
            (2 | 3, 0b01010 | 0b01011) if !bit(word, 23) => {
                Some(new.sp(word, RD, true, W).sp(word, RM, true, R))
            }
            (2 | 3, 0b01010 | 0b01011) if bits(word, 16, 7) == 0b0111111 => {
                Some(new.zr(word, RD, true, W))
            }
            _ => None,
        };
    }
    // LDR and STR of a ZA array vector, numbered by W12 to W15
    if word >> 22 == 0b1110000100
        && bits(word, 15, 6) == 0
        && bits(word, 10, 3) == 0
        && !bit(word, 4)
    {
        let index = 1 << (12 + bits(word, 13, 2));
        let access = if bit(word, 21) { W } else { R };
        return Some(
            new.implied(index, 0)
                .memory(word, access, Address::Other, 0),
        );
    }
    None
}

fn immediate(word: u32) -> Option<Instruction> {
    let new = Instruction::new();
    let wide = bit(word, 31);
    let opc = bits(word, 29, 2);
    match bits(word, 23, 3) {
        0b000 | 0b001 => {
            let value = signed(word, 5, 19) << 2 | i64::from(bits(word, 29, 2));
            let mut out = new.zr(word, RD, true, W);
            out.relative = Some(if wide {
                Relative::Adrp(value << 12)
            } else {
                Relative::Adr(value)
            });
            Some(out)
        }
        0b010 => Some(add_subtract(word, wide).sp(word, RN, wide, R)),
        0b011 if !bit(word, 22) => {
            // ADDG and SUBG
            if !wide || bit(word, 29) || bits(word, 14, 2) != 0 {
                return None;
            }
            Some(new.sp(word, RD, true, W).sp(word, RN, true, R))
        }
        0b011 => {
            // Minimum and maximum with an immediate
            if opc != 0 || bits(word, 18, 4) > 3 {
                return None;
            }
            Some(new.zr(word, RD, wide, W).zr(word, RN, wide, R))
        }
        0b100 => {
            let n = bits(word, 22, 1);
            let ones = bits(word, 10, 6);
            // The element size is the highest set bit of N:NOT(imms); an element of ones alone is reserved.
            let length = 31 - (n << 6 | !ones & 63).leading_zeros() as i32;
            if (!wide && n != 0) || length < 1 || ones & ((1 << length) - 1) == (1 << length) - 1 {
                return None;
            }
            let out = if opc == 3 {
                new.zr(word, RD, wide, W).flags(W)
            } else {
                new.sp(word, RD, wide, W)
            };
            Some(out.zr(word, RN, wide, R))
        }
        0b101 => {
            if opc == 1 || (!wide && bit(word, 22)) {
                return None;
            }
            Some(new.zr(word, RD, wide, if opc == 3 { RW } else { W }))
        }
        0b110 => {
            if opc == 3 || bit(word, 22) != wide || (!wide && (bit(word, 21) || bit(word, 15))) {
                return None;
            }
            Some(
                new.zr(word, RD, wide, if opc == 1 { RW } else { W })
                    .zr(word, RN, wide, R),
            )
        }
        _ => {
            if opc != 0 || bit(word, 22) != wide || bit(word, 21) || (!wide && bit(word, 15)) {
                return None;
            }
            Some(
                new.zr(word, RD, wide, W)
                    .zr(word, RN, wide, R)
                    .zr(word, RM, wide, R),
            )
        }
    }
}

/// Destination and flags of the additive forms with an immediate or an extended register.
fn add_subtract(word: u32, wide: bool) -> Instruction {
    if bit(word, 29) {
        Instruction::new().zr(word, RD, wide, W).flags(W)
    } else {
        Instruction::new().sp(word, RD, wide, W)
    }
}

fn system(word: u32) -> Option<Instruction> {
    let new = Instruction::new();
    if word >> 24 == 0b01010100 {
        // B.cond and BC.cond
        return Some(
            new.flow(Flow::Conditional(signed(word, 5, 19) << 2))
                .flags(R),
        );
    }
    if bits(word, 26, 5) == 0b00101 {
        let offset = signed(word, 0, 26) << 2;
        return Some(if bit(word, 31) {
            new.implied(0, X30).flow(Flow::Call(offset))
        } else {
            new.flow(Flow::Jump(offset))
        });
    }
    if bits(word, 25, 6) == 0b011010 {
        return Some(
            new.zr(word, RD, bit(word, 31), R)
                .flow(Flow::Conditional(signed(word, 5, 19) << 2)),
        );
    }
    if bits(word, 25, 6) == 0b011011 {
        return Some(
            new.zr(word, RD, bit(word, 31), R)
                .flow(Flow::Conditional(signed(word, 5, 14) << 2)),
        );
    }
    if bits(word, 25, 7) == 0b1101011 {
        return indirect(word);
    }
    match word >> 24 {
        0b11010100 => match (bits(word, 21, 3), bits(word, 0, 5)) {
            (0, 1..=3) => Some(new),
            (1 | 2, 0) | (5, 1..=3) => Some(new.flow(Flow::Trap)),
            _ => None,
        },
        0b11010101 if !bit(word, 23) => special(word),
        _ => None,
    }
}

fn indirect(word: u32) -> Option<Instruction> {
    let new = Instruction::new();
    let (opc, modifier) = (bits(word, 21, 4), bits(word, 0, 5));
    if bits(word, 16, 5) != 31 {
        return None;
    }
    let authenticated = bits(word, 11, 5) == 1;
    let plain = bits(word, 10, 6) == 0 && modifier == 0;
    match opc {
        0b0000 | 0b0001 | 0b1000 | 0b1001 => {
            let out = if opc & 8 != 0 {
                if !authenticated {
                    return None;
                }
                new.zr(word, RN, true, R).sp(word, RD, true, R)
            } else if plain || (authenticated && modifier == 31) {
                new.zr(word, RN, true, R)
            } else {
                return None;
            };
            Some(if opc & 1 != 0 {
                out.implied(0, X30).flow(Flow::IndirectCall)
            } else {
                out.flow(Flow::IndirectJump)
            })
        }
        0b0010 if plain => Some(new.zr(word, RN, true, R).flow(Flow::Return)),
        0b0010 if authenticated && bits(word, 5, 5) == 31 && modifier == 31 => {
            Some(new.implied(X30 | SP, 0).flow(Flow::Return))
        }
        0b0100 | 0b0101 if bits(word, 5, 5) == 31 && plain => Some(new.flow(Flow::Trap)),
        0b0100 if bits(word, 5, 5) == 31 && authenticated && modifier == 31 => {
            Some(new.flow(Flow::Trap))
        }
        _ => None,
    }
}

fn special(word: u32) -> Option<Instruction> {
    let new = Instruction::new();
    let zero_target = bits(word, 0, 5) == 31;
    let (crn, crm, op2) = (bits(word, 12, 4), bits(word, 8, 4), bits(word, 5, 3));
    if bit(word, 22) {
        // SYSP, MSRR and MRRS move an even pair of registers.
        let first = bits(word, 0, 5);
        let load = bit(word, 21);
        return match bits(word, 19, 2) {
            1 if !load && first & 1 == 0 => Some(new.grouped(first, 2, R)),
            1 if !load && first == 31 => Some(new),
            2 | 3 if first & 1 == 0 => Some(new.grouped(first, 2, if load { W } else { R })),
            _ => None,
        };
    }
    match bits(word, 19, 3) {
        0b000 if bits(word, 16, 3) == 0b011 && crn == 0b0010 && zero_target => {
            let (x16, x17) = (1 << 16, 1 << 17);
            Some(match crm << 3 | op2 {
                7 | 24 | 26 | 28 | 30 => new.implied(X30, X30),
                8 | 10 | 12 | 14 => new.implied(x16 | x17, x17),
                25 | 27 | 29 | 31 => new.implied(X30 | SP, X30),
                40 => new.implied(x16, x16),
                _ => new,
            })
        }
        0b000 if bits(word, 16, 3) == 0b011 && crn == 0b0011 && zero_target => match op2 {
            0b010 => Some(new.exclusive()),
            0b100..=0b110 => Some(new),
            0b001 if crm & 3 == 2 => Some(new),
            0b111 if crm == 0 => Some(new),
            _ => None,
        },
        0b000 if bits(word, 16, 3) == 0b011 && crn == 0b0001 && crm == 0 && op2 < 2 => {
            // WFET and WFIT
            Some(new.zr(word, RD, true, R))
        }
        0b000 if crn == 0b0100 && zero_target => {
            // CFINV, XAFLAG and AXFLAG, else MSR (immediate)
            Some(if bits(word, 16, 3) == 0 && op2 < 3 {
                new.flags(RW)
            } else {
                new
            })
        }
        0b001 => Some(new.zr(word, RD, true, R)),
        0b101 => Some(new.zr(word, RD, true, W)),
        0b010 | 0b011 => {
            let out = new.zr(word, RD, true, R);
            Some(if system_register(word) == NZCV {
                out.flags(W)
            } else {
                out
            })
        }
        0b110 | 0b111 => {
            let out = new.zr(word, RD, true, W);
            Some(match system_register(word) {
                NZCV => out.flags(R),
                RNDR | RNDRRS => out.flags(W),
                _ => out,
            })
        }
        _ => None,
    }
}

/// op0 to op2 of MRS and MSR (register), bits 20:5 of the word.
pub fn system_register(word: u32) -> u32 {
    bits(word, 5, 16)
}

/// S3_3_C4_C2_0
const NZCV: u32 = 0xda10;
/// S3_3_C2_C4_0 and S3_3_C2_C4_1
const RNDR: u32 = 0xd920;
const RNDRRS: u32 = 0xd921;
/// S3_3_C13_C0_2, the thread pointer of Linux
pub const TPIDR_EL0: u32 = 0xde82;
/// S3_3_C13_C0_3, the thread pointer of Darwin
pub const TPIDRRO_EL0: u32 = 0xde83;

/// The bit that tells MRS from MSR.
pub const READS_SYSTEM_REGISTER: u32 = 1 << 21;

/// MRS and MSR (register).
pub fn moves_system_register(word: u32) -> bool {
    word & 0xffd0_0000 == 0xd510_0000
}

fn memory(word: u32) -> Option<Instruction> {
    let new = Instruction::new();
    let size = bits(word, 30, 2);
    let vector = bit(word, 26);
    match (bits(word, 27, 3), bits(word, 24, 2)) {
        (0b001, 0b00) if !vector => ordered(word),
        (0b001, _) if vector => structures(word),
        (0b011, 0b00) => {
            let offset = signed(word, 5, 19) << 2;
            let mut out = match (vector, size) {
                (true, 3) => return None,
                (true, _) | (false, 3) => new,
                (false, _) => new.zr(word, RD, size != 0, W),
            };
            out.relative = Some(Relative::Literal(offset));
            Some(out)
        }
        (0b011, 0b01) => unscaled_ordered(word),
        (0b101, 0b00 | 0b01) => pair(word),
        (0b111, 0b01) => {
            let shift = scale(word)?;
            let (out, access) = transfer(word)?;
            Some(out.memory(
                word,
                access,
                Address::Offset((bits(word, 10, 12) << shift) as i32),
                1 << shift,
            ))
        }
        (0b111, 0b00) if !bit(word, 21) => {
            let shift = scale(word)?;
            let (out, access) = transfer(word)?;
            let offset = signed(word, 12, 9) as i32;
            let mode = bits(word, 10, 2);
            let prefetch = access == 0;
            if (vector && mode == 2) || (prefetch && mode != 0) {
                return None;
            }
            let address = match mode {
                1 => Address::Post(offset),
                3 => Address::Pre(offset),
                _ => Address::Offset(offset),
            };
            Some(out.memory(word, access, address, 1 << shift))
        }
        (0b111, 0b00) => match bits(word, 10, 2) {
            0b00 if !vector => atomic(word),
            0b10 => {
                let shift = scale(word)?;
                let option = bits(word, 13, 3);
                if option & 2 == 0 {
                    return None;
                }
                if !vector && size == 3 && bits(word, 22, 2) == 2 && bits(word, 3, 2) == 3 {
                    return None; // RPRFM
                }
                let (out, access) = transfer(word)?;
                let address = Address::Register {
                    option: option as u8,
                    shift: if bit(word, 12) { shift as u8 } else { 0 },
                };
                Some(
                    out.memory(word, access, address, 1 << shift)
                        .zr(word, RM, option & 1 != 0, R),
                )
            }
            0b01 | 0b11 if !vector && size == 3 => {
                // LDRAA and LDRAB, S:imm9 scaled by 8
                let offset = ((signed(word, 22, 1) << 9 | i64::from(bits(word, 12, 9))) * 8) as i32;
                let address = if bit(word, 11) {
                    Address::Pre(offset)
                } else {
                    Address::Offset(offset)
                };
                Some(new.zr(word, RD, true, W).memory(word, R, address, 8))
            }
            _ => None,
        },
        _ => None,
    }
}

/// log2 of the bytes of a single-register access.
fn scale(word: u32) -> Option<u32> {
    let size = bits(word, 30, 2);
    if bit(word, 26) && bit(word, 23) {
        return if size == 0 { Some(4) } else { None };
    }
    Some(size)
}

/// The register moved by the single-register loads and stores of bits 29:27 = 111.
/// An access of 0 is a prefetch, whose Rt field is not a register.
fn transfer(word: u32) -> Option<(Instruction, u8)> {
    let new = Instruction::new();
    let (size, opc) = (bits(word, 30, 2), bits(word, 22, 2));
    if bit(word, 26) {
        return Some((new, if opc & 1 != 0 { R } else { W }));
    }
    Some(match opc {
        0 => (new.zr(word, RD, size == 3, R), W),
        1 => (new.zr(word, RD, size == 3, W), R),
        2 if size == 3 => (new, 0),
        2 => (new.zr(word, RD, true, W), R),
        _ if size < 2 => (new.zr(word, RD, false, W), R),
        _ => return None,
    })
}

/// Exclusives, load-acquire, store-release and compare-and-swap.
fn ordered(word: u32) -> Option<Instruction> {
    let new = Instruction::new();
    let size = bits(word, 30, 2);
    let load = bit(word, 22);
    let bytes = 1 << size;
    let base = Address::Offset(0);
    match (bit(word, 23), bit(word, 21)) {
        (false, false) => Some(if load {
            new.zr(word, RD, size == 3, W)
                .memory(word, R, base, bytes)
                .exclusive()
        } else {
            new.zr(word, RM, false, W)
                .zr(word, RD, size == 3, R)
                .memory(word, W, base, bytes)
                .exclusive()
        }),
        (false, true) if size >= 2 => {
            let wide = size == 3;
            Some(if load {
                new.zr(word, RD, wide, W)
                    .zr(word, RA, wide, W)
                    .memory(word, R, base, 2 * bytes)
                    .exclusive()
            } else {
                new.zr(word, RM, false, W)
                    .zr(word, RD, wide, R)
                    .zr(word, RA, wide, R)
                    .memory(word, W, base, 2 * bytes)
                    .exclusive()
            })
        }
        (false, true) => {
            // CASP: two even pairs
            let (compare, value) = (bits(word, 16, 5), bits(word, 0, 5));
            if bits(word, 10, 5) != 31 || compare & 1 != 0 || value & 1 != 0 {
                return None;
            }
            Some(
                new.grouped(compare, 2, RW)
                    .grouped(value, 2, R)
                    .memory(word, RW, base, 8 << size),
            )
        }
        (true, false) => Some(if load {
            new.zr(word, RD, size == 3, W).memory(word, R, base, bytes)
        } else {
            new.zr(word, RD, size == 3, R).memory(word, W, base, bytes)
        }),
        (true, true) => {
            if bits(word, 10, 5) != 31 {
                return None;
            }
            Some(
                new.zr(word, RM, size == 3, RW)
                    .zr(word, RD, size == 3, R)
                    .memory(word, RW, base, bytes),
            )
        }
    }
}

/// Bits 29:27 = 011 and 25:24 = 01: LDAPUR and STLUR, memory tags, LDIAPP, memory copies.
fn unscaled_ordered(word: u32) -> Option<Instruction> {
    let new = Instruction::new();
    let (size, opc, mode) = (bits(word, 30, 2), bits(word, 22, 2), bits(word, 10, 2));
    let offset = signed(word, 12, 9) as i32;
    if bit(word, 26) {
        if bit(word, 21) {
            return None;
        }
        return match mode {
            0b10 => {
                let shift = scale(word)?;
                Some(new.memory(
                    word,
                    if opc & 1 != 0 { R } else { W },
                    Address::Offset(offset),
                    1 << shift,
                ))
            }
            0b01 => copies(word),
            _ => None,
        };
    }
    if bit(word, 21) {
        if size != 3 {
            return if size == 0 && mode == 0 {
                wide_atomic(word)
            } else {
                None
            };
        }
        let offset = offset * 16;
        let zero = bits(word, 12, 9) == 0;
        return match (opc, mode) {
            (_, 1) => Some(
                new.sp(word, RD, true, R)
                    .memory(word, W, Address::Post(offset), 16),
            ),
            (_, 2) => Some(
                new.sp(word, RD, true, R)
                    .memory(word, W, Address::Offset(offset), 16),
            ),
            (_, 3) => Some(
                new.sp(word, RD, true, R)
                    .memory(word, W, Address::Pre(offset), 16),
            ),
            (1, _) => Some(
                new.zr(word, RD, true, RW)
                    .memory(word, R, Address::Offset(offset), 0),
            ),
            (3, _) if zero => Some(new.zr(word, RD, true, W).memory(word, R, Address::Other, 0)),
            (0 | 2, _) if zero => {
                Some(new.zr(word, RD, true, R).memory(word, W, Address::Other, 0))
            }
            _ => None,
        };
    }
    match mode {
        0b00 => {
            let (out, access) = match opc {
                0 => (new.zr(word, RD, size == 3, R), W),
                1 => (new.zr(word, RD, size == 3, W), R),
                2 if size < 3 => (new.zr(word, RD, true, W), R),
                3 if size < 2 => (new.zr(word, RD, false, W), R),
                _ => return None,
            };
            Some(out.memory(word, access, Address::Offset(offset), 1 << size))
        }
        0b10 if size >= 2 && opc < 2 && bits(word, 13, 3) == 0 => {
            // STILP and LDIAPP, with or without writeback
            let wide = size == 3;
            let bytes = 2 << size;
            let load = opc == 1;
            let access = if load { W } else { R };
            let address = match (bit(word, 12), load) {
                (true, _) => Address::Offset(0),
                (false, true) => Address::Post(bytes),
                (false, false) => Address::Pre(-bytes),
            };
            Some(
                new.zr(word, RD, wide, access)
                    .zr(word, RM, wide, access)
                    .memory(word, if load { R } else { W }, address, bytes as u32),
            )
        }
        0b10 if size >= 2 && opc >= 2 && bits(word, 12, 9) == 0 => {
            // STLR and LDAPR with writeback
            let bytes = 1 << size;
            Some(if opc == 2 {
                new.zr(word, RD, size == 3, R)
                    .memory(word, W, Address::Pre(-bytes), bytes as u32)
            } else {
                new.zr(word, RD, size == 3, W)
                    .memory(word, R, Address::Post(bytes), bytes as u32)
            })
        }
        0b01 if size == 0 => copies(word),
        _ => None,
    }
}

/// CPYF*, CPY* and SET*: destination, source and size are all updated.
fn copies(word: u32) -> Option<Instruction> {
    let new = Instruction::new();
    if bits(word, 30, 2) != 0 {
        return None;
    }
    let (stage, option) = (bits(word, 22, 2), bits(word, 12, 4));
    let (rd, rn, rs) = (bits(word, 0, 5), bits(word, 5, 5), bits(word, 16, 5));
    if rd == 31 || rn == 31 || rd == rn || rs == rd || rs == rn {
        return None;
    }
    let mut out = if stage == 3 {
        if option > 11 {
            return None;
        }
        // SET*: the value is only read.
        new.zr(word, RD, true, RW)
            .zr(word, RN, true, RW)
            .zr(word, RM, true, R)
    } else {
        if rs == 31 {
            return None;
        }
        new.zr(word, RD, true, RW)
            .zr(word, RN, true, RW)
            .zr(word, RM, true, RW)
    };
    let first = if stage == 3 {
        option >> 2 == 0
    } else {
        stage == 0
    };
    out = out.flags(if first { W } else { R });
    out.memory = Some(Memory {
        load: stage != 3,
        store: true,
        base: RD,
        address: Address::Other,
        size: 0,
    });
    Some(out)
}

/// LDCLRP, LDSETP and SWPP.
fn wide_atomic(word: u32) -> Option<Instruction> {
    if !matches!(bits(word, 12, 4), 0b0001 | 0b0011 | 0b1000)
        || bits(word, 0, 5) == 31
        || bits(word, 16, 5) == 31
    {
        return None;
    }
    Some(
        Instruction::new()
            .zr(word, RD, true, RW)
            .zr(word, RM, true, RW)
            .memory(word, RW, Address::Offset(0), 16),
    )
}

fn pair(word: u32) -> Option<Instruction> {
    let new = Instruction::new();
    let (opc, mode, load) = (bits(word, 30, 2), bits(word, 23, 2), bit(word, 22));
    let vector = bit(word, 26);
    let (out, shift) = if vector {
        if opc == 3 {
            return None;
        }
        (new, 2 + opc)
    } else {
        let access = if load { W } else { R };
        match opc {
            0 => (
                new.zr(word, RD, false, access).zr(word, RA, false, access),
                2,
            ),
            1 if mode == 0 => return None,
            1 if load => (new.zr(word, RD, true, W).zr(word, RA, true, W), 2),
            1 => (new.zr(word, RD, true, R).zr(word, RA, true, R), 4),
            2 => (new.zr(word, RD, true, access).zr(word, RA, true, access), 3),
            _ => return None,
        }
    };
    let offset = (signed(word, 15, 7) << shift) as i32;
    let bytes = if !vector && opc == 1 {
        if load {
            8
        } else {
            16
        }
    } else {
        2 << shift
    };
    let address = match mode {
        1 => Address::Post(offset),
        3 => Address::Pre(offset),
        _ => Address::Offset(offset),
    };
    Some(out.memory(word, if load { R } else { W }, address, bytes))
}

/// LSE atomics with a general-purpose operand.
fn atomic(word: u32) -> Option<Instruction> {
    let new = Instruction::new();
    let size = bits(word, 30, 2);
    let wide = size == 3;
    let bytes = 1 << size;
    let base = Address::Offset(0);
    let order = bits(word, 22, 2);
    if !bit(word, 15) || bits(word, 12, 3) == 0 {
        return Some(
            new.zr(word, RM, wide, R)
                .zr(word, RD, wide, W)
                .memory(word, RW, base, bytes),
        );
    }
    let first = bits(word, 0, 5);
    match (bits(word, 12, 3), order) {
        (0b100, 0b10) if bits(word, 16, 5) == 31 => {
            Some(new.zr(word, RD, wide, W).memory(word, R, base, bytes))
        }
        (0b101, 0) if wide && bits(word, 16, 5) == 31 && first & 1 == 0 && first < 24 => {
            Some(new.grouped(first, 8, W).memory(word, R, base, 64))
        }
        (0b001, 0) if wide && bits(word, 16, 5) == 31 && first & 1 == 0 && first < 24 => {
            Some(new.grouped(first, 8, R).memory(word, W, base, 64))
        }
        (0b010 | 0b011, 0) if wide && first & 1 == 0 && first < 24 => Some(
            new.zr(word, RM, true, W)
                .grouped(first, 8, R)
                .memory(word, RW, base, 64),
        ),
        _ => None,
    }
}

/// LD1 to LD4 and ST1 to ST4, multiple and single structures, with LDAP1 and STL1.
fn structures(word: u32) -> Option<Instruction> {
    let new = Instruction::new();
    if bit(word, 31) {
        return None;
    }
    let (quad, single, post, load) = (bit(word, 30), bit(word, 24), bit(word, 23), bit(word, 22));
    let (rm, opcode, size) = (bits(word, 16, 5), bits(word, 12, 4), bits(word, 10, 2));
    let bytes = if single {
        let count = 1 + u32::from(bit(word, 21)) + 2 * (opcode >> 1 & 1);
        let ordered = !post && rm == 1;
        if ordered {
            if bit(word, 21) || opcode != 0b1000 || size != 1 {
                return None;
            }
        } else if !post && rm != 0 {
            return None;
        }
        // Element size from opcode<2:1>, S and size.
        let element = match opcode >> 2 {
            0 => 0,
            1 if size & 1 == 0 => 1,
            2 if size == 0 => 2,
            2 if size == 1 && !bit(word, 12) => 3,
            3 if load && !bit(word, 12) => size,
            _ => return None,
        };
        count << element
    } else {
        if bit(word, 21) || (!post && rm != 0) {
            return None;
        }
        let registers = match opcode {
            0b0000 | 0b0010 => 4,
            0b0100 | 0b0110 => 3,
            0b1000 | 0b1010 => 2,
            0b0111 => 1,
            _ => return None,
        };
        // Interleaved forms have no arrangement of one doubleword.
        if opcode & 2 == 0 && size == 3 && !quad {
            return None;
        }
        registers << (3 + u32::from(quad))
    };
    let address = match (post, rm) {
        (false, _) => Address::Offset(0),
        (true, 31) => Address::Post(bytes as i32),
        (true, _) => Address::PostRegister,
    };
    let out = new.memory(word, if load { R } else { W }, address, bytes);
    Some(if address == Address::PostRegister {
        out.zr(word, RM, true, R)
    } else {
        out
    })
}

fn register(word: u32) -> Option<Instruction> {
    let new = Instruction::new();
    let wide = bit(word, 31);
    let (op, flags) = (bit(word, 30), bit(word, 29));
    let high = bits(word, 10, 6);
    let narrow_shift = wide || high < 32;
    match (bits(word, 24, 5), bits(word, 21, 3)) {
        (0b01010, _) => {
            if !narrow_shift {
                return None;
            }
            let out = new
                .zr(word, RD, wide, W)
                .zr(word, RN, wide, R)
                .zr(word, RM, wide, R);
            Some(if op && flags { out.flags(W) } else { out })
        }
        (0b01011, 0 | 2 | 4) => {
            if !narrow_shift {
                return None;
            }
            let out = new
                .zr(word, RD, wide, W)
                .zr(word, RN, wide, R)
                .zr(word, RM, wide, R);
            Some(if flags { out.flags(W) } else { out })
        }
        (0b01011, 1) => {
            if bits(word, 10, 3) > 4 {
                return None;
            }
            let index = wide && bits(word, 13, 2) == 3;
            Some(
                add_subtract(word, wide)
                    .sp(word, RN, wide, R)
                    .zr(word, RM, index, R),
            )
        }
        (0b11010, 0) => {
            if high == 0 {
                let out = new
                    .zr(word, RD, wide, W)
                    .zr(word, RN, wide, R)
                    .zr(word, RM, wide, R);
                return Some(out.flags(if flags { RW } else { R }));
            }
            if wide && !flags && high >> 3 == 1 {
                // ADDPT and SUBPT
                return Some(
                    new.sp(word, RD, true, W)
                        .sp(word, RN, true, R)
                        .zr(word, RM, true, R),
                );
            }
            if wide && !op && flags && high & 31 == 1 && !bit(word, 4) {
                return Some(new.zr(word, RN, true, R).flags(RW)); // RMIF
            }
            if !wide
                && !op
                && flags
                && bits(word, 15, 6) == 0
                && high & 15 == 2
                && bits(word, 0, 5) == 13
            {
                return Some(new.zr(word, RN, false, R).flags(RW)); // SETF8 and SETF16
            }
            None
        }
        (0b11010, 2) => {
            if !flags || bit(word, 10) || bit(word, 4) {
                return None;
            }
            let out = new.zr(word, RN, wide, R).flags(RW);
            Some(if bit(word, 11) {
                out
            } else {
                out.zr(word, RM, wide, R)
            })
        }
        (0b11010, 4) => {
            if flags || bit(word, 11) {
                return None;
            }
            Some(
                new.zr(word, RD, wide, W)
                    .zr(word, RN, wide, R)
                    .zr(word, RM, wide, R)
                    .flags(R),
            )
        }
        (0b11010, 6) if op => one_source(word, wide),
        (0b11010, 6) => two_sources(word, wide),
        (0b11011, operation) => {
            if op || flags {
                return None;
            }
            let subtract = bit(word, 15);
            // The widening forms read 32-bit factors.
            let (narrow, accumulates) = match (operation, wide) {
                (0, _) => (!wide, true),
                (3, true) => (false, true), // MADDPT and MSUBPT
                (1 | 5, true) => (true, true),
                (2 | 6, true) if !subtract => (false, false),
                _ => return None,
            };
            let out = new
                .zr(word, RD, wide, W)
                .zr(word, RN, !narrow, R)
                .zr(word, RM, !narrow, R);
            Some(if accumulates {
                out.zr(word, RA, wide, R)
            } else {
                out
            })
        }
        _ => None,
    }
}

fn one_source(word: u32, wide: bool) -> Option<Instruction> {
    let new = Instruction::new();
    let opcode = bits(word, 10, 6);
    if bit(word, 29) {
        return None;
    }
    match bits(word, 16, 5) {
        0 if opcode <= 8 && (wide || opcode != 3) => {
            Some(new.zr(word, RD, wide, W).zr(word, RN, wide, R))
        }
        1 if wide && opcode < 8 => Some(new.zr(word, RD, true, RW).sp(word, RN, true, R)),
        1 if wide && opcode < 18 && bits(word, 5, 5) == 31 => Some(new.zr(word, RD, true, RW)),
        _ => None,
    }
}

fn two_sources(word: u32, wide: bool) -> Option<Instruction> {
    let new = Instruction::new();
    let opcode = bits(word, 10, 6);
    if bit(word, 29) {
        // SUBPS
        return if wide && opcode == 0 {
            Some(
                new.zr(word, RD, true, W)
                    .sp(word, RN, true, R)
                    .sp(word, RM, true, R)
                    .flags(W),
            )
        } else {
            None
        };
    }
    match opcode {
        0b000010 | 0b000011 | 0b001000..=0b001011 | 0b011000..=0b011011 => Some(
            new.zr(word, RD, wide, W)
                .zr(word, RN, wide, R)
                .zr(word, RM, wide, R),
        ),
        0b010000..=0b010111 if wide == (opcode & 3 == 3) => Some(
            new.zr(word, RD, false, W)
                .zr(word, RN, false, R)
                .zr(word, RM, wide, R),
        ),
        0b000000 if wide => Some(
            new.zr(word, RD, true, W)
                .sp(word, RN, true, R)
                .sp(word, RM, true, R),
        ),
        0b000100 if wide => Some(
            new.sp(word, RD, true, W)
                .sp(word, RN, true, R)
                .zr(word, RM, true, R),
        ),
        0b000101 if wide => Some(
            new.zr(word, RD, true, W)
                .sp(word, RN, true, R)
                .zr(word, RM, true, R),
        ),
        0b001100 if wide => Some(
            new.zr(word, RD, true, W)
                .zr(word, RN, true, R)
                .sp(word, RM, true, R),
        ),
        _ => None,
    }
}

/// Floating point and Advanced SIMD.
fn vector(word: u32) -> Option<Instruction> {
    if bit(word, 28) {
        if bit(word, 30) {
            return if bit(word, 31) {
                None
            } else {
                simd_scalar(word)
            };
        }
        return if bit(word, 29) { None } else { floating(word) };
    }
    if bit(word, 31) {
        return crypto(word);
    }
    simd(word)
}

/// `Some` of an instruction without a general-purpose register when `known`.
fn plain(known: bool) -> Option<Instruction> {
    known.then(Instruction::new)
}

/// Half, single or double precision in bits 23:22; 10 is reserved.
fn precision(word: u32) -> bool {
    bits(word, 22, 2) != 2
}

fn floating(word: u32) -> Option<Instruction> {
    let new = Instruction::new();
    let wide = bit(word, 31);
    if bit(word, 24) {
        return plain(!wide && precision(word));
    }
    let (kind, rmode, opcode) = (bits(word, 22, 2), bits(word, 19, 2), bits(word, 16, 3));
    if !bit(word, 21) {
        // Fixed point; the 32-bit forms have at most 32 fraction bits.
        if !precision(word) || (!wide && !bit(word, 15)) {
            return None;
        }
        return match (rmode, opcode) {
            (0, 2 | 3) => Some(new.zr(word, RN, wide, R)),
            (3, 0 | 1) => Some(new.zr(word, RD, wide, W)),
            _ => None,
        };
    }
    let low = bits(word, 10, 6);
    if low == 0 {
        return match (rmode, opcode) {
            (_, 0 | 1) | (0, 4 | 5) if precision(word) => Some(new.zr(word, RD, wide, W)),
            (0, 2 | 3) if precision(word) => Some(new.zr(word, RN, wide, R)),
            (0, 6 | 7) if kind == 3 || (precision(word) && (kind == 1) == wide) => {
                Some(if opcode == 6 {
                    new.zr(word, RD, wide, W)
                } else {
                    new.zr(word, RN, wide, R)
                })
            }
            // The upper doubleword of a vector
            (1, 6) if wide && kind == 2 => Some(new.zr(word, RD, true, W)),
            (1, 7) if wide && kind == 2 => Some(new.zr(word, RN, true, R)),
            (3, 6) if !wide && kind == 1 => Some(new.zr(word, RD, false, W).flags(W)), // FJCVTZS
            _ => None,
        };
    }
    if wide {
        return None;
    }
    if low & 31 == 16 {
        // One source
        let opcode = bits(word, 15, 6);
        return plain(match (kind, opcode) {
            (0 | 1 | 3, 0..=3 | 8..=12 | 14 | 15) => true,
            // Between precisions
            (0, 5 | 7) | (1, 4 | 6 | 7) | (3, 4 | 5) => true,
            (0 | 1, 16..=19) => true,
            _ => false,
        });
    }
    if low & 15 == 8 {
        return if precision(word) && low >> 4 == 0 && bits(word, 0, 3) == 0 {
            Some(new.flags(W))
        } else {
            None
        };
    }
    if low & 7 == 4 {
        return plain(precision(word) && bits(word, 5, 5) == 0);
    }
    match low & 3 {
        1 if precision(word) => Some(new.flags(RW)),
        2 => plain(precision(word) && bits(word, 12, 4) <= 8),
        3 if precision(word) => Some(new.flags(R)),
        _ => None,
    }
}

/// SHA-512, SHA-3, SM3 and SM4
fn crypto(word: u32) -> Option<Instruction> {
    let low = bits(word, 10, 6);
    plain(
        word >> 24 == 0xce
            && match bits(word, 21, 3) {
                0 | 1 => low & 32 == 0,
                2 => !bit(word, 15) || !bit(word, 14),
                3 => matches!(low, 0b100000..=0b100011 | 0b110000..=0b110010),
                4 => true,
                6 => bits(word, 16, 5) == 0 && matches!(low, 0b100000 | 0b100001),
                _ => false,
            },
    )
}

fn simd(word: u32) -> Option<Instruction> {
    let new = Instruction::new();
    let (quad, upper, size) = (bit(word, 30), bit(word, 29), bits(word, 22, 2));
    if bit(word, 24) {
        return if !bit(word, 10) {
            plain(indexed(word, false))
        } else if bits(word, 19, 5) == 0 {
            // Modified immediate; bit 11 is FMOV (half) with cmode 1111 only.
            let cmode = bits(word, 12, 4);
            plain(if bit(word, 11) {
                cmode == 15 && !upper
            } else {
                !(cmode == 15 && upper && !quad)
            })
        } else {
            plain(!bit(word, 23) && shift_immediate(word, false))
        };
    }
    if bit(word, 21) {
        return if bit(word, 10) {
            plain(three_same(word, false))
        } else if !bit(word, 11) {
            plain(three_different(word, false))
        } else {
            plain(two_misc(word, false))
        };
    }
    let (imm5, imm4) = (bits(word, 16, 5), bits(word, 11, 4));
    match (bit(word, 15), bit(word, 10)) {
        (false, true) if size == 0 => {
            // Copies. The lowest set bit of imm5 is the element size.
            let element = imm5.trailing_zeros();
            if element > 3 {
                return None;
            }
            if upper {
                return plain(quad);
            }
            match imm4 {
                0b0000 => plain(element < 3 || quad),
                0b0001 if element < 3 || quad => Some(new.zr(word, RN, element == 3, R)),
                0b0011 if quad => Some(new.zr(word, RN, element == 3, R)),
                0b0101 if element < 2 || (element == 2 && quad) => Some(new.zr(word, RD, quad, W)),
                0b0111 if (element == 3) == quad => Some(new.zr(word, RD, quad, W)),
                _ => None,
            }
        }
        // Three same, half precision
        (false, true) if size & 1 == 1 && !bit(word, 14) => {
            let known: u32 = [0b11011111, 0b11001111, 0b11111101, 0b11111101]
                [usize::from(upper) << 1 | (size >> 1) as usize];
            plain(known >> bits(word, 11, 3) & 1 != 0)
        }
        (true, true) => plain(three_extra(word, false)),
        (false, false) if !upper && bit(word, 11) => {
            // UZP, TRN and ZIP
            plain(bits(word, 12, 3) & 3 != 0 && (size != 3 || quad))
        }
        (false, false) if upper && size == 0 => plain(quad || !bit(word, 14)), // EXT
        (false, false) if size == 0 => plain(true),                            // TBL and TBX
        _ => None,
    }
}

fn simd_scalar(word: u32) -> Option<Instruction> {
    let (upper, size) = (bit(word, 29), bits(word, 22, 2));
    if bit(word, 24) {
        return plain(if bit(word, 10) {
            !bit(word, 23) && bits(word, 19, 4) != 0 && shift_immediate(word, true)
        } else {
            indexed(word, true)
        });
    }
    if bit(word, 21) {
        return plain(if bit(word, 10) {
            three_same(word, true)
        } else if !bit(word, 11) {
            three_different(word, true)
        } else {
            two_misc(word, true)
        });
    }
    match (bit(word, 15), bit(word, 10)) {
        // DUP (element)
        (false, true) if size == 0 => {
            plain(!upper && bits(word, 11, 4) == 0 && bits(word, 16, 5).trailing_zeros() < 4)
        }
        (false, true) if size & 1 == 1 && !bit(word, 14) => {
            // Half precision FMULX, FCMEQ, FRECPS, FRSQRTS, FCMGE, FACGE, FABD, FCMGT, FACGT
            plain(matches!(
                (upper, size >> 1, bits(word, 11, 3)),
                (false, 0, 3 | 4 | 7) | (false, 1, 7) | (true, 0, 4 | 5) | (true, 1, 2 | 4 | 5)
            ))
        }
        (true, true) => plain(three_extra(word, true)),
        // SHA-1 and SHA-256
        (false, false) if !upper && size == 0 && !bit(word, 11) => plain(bits(word, 12, 3) < 7),
        _ => None,
    }
}

/// Whether bit `opcode` of `set` is one.
fn within(set: u32, opcode: u32) -> bool {
    set >> opcode & 1 != 0
}

/// The set of the listed opcodes.
const fn set(opcodes: &[u32]) -> u32 {
    let (mut out, mut at) = (0, 0);
    while at < opcodes.len() {
        out |= 1 << opcodes[at];
        at += 1;
    }
    out
}

/// Bits 21 and 10 are one. Doublewords need a 128-bit vector.
fn three_same(word: u32, scalar: bool) -> bool {
    let (upper, size, opcode) = (bit(word, 29), bits(word, 22, 2), bits(word, 11, 5));
    let (minimum, double) = (size >> 1 != 0, size & 1 != 0);
    if scalar {
        return match opcode {
            0x01 | 0x05 | 0x09 | 0x0b => true,
            0x06..=0x08 | 0x0a | 0x10 | 0x11 => size == 3,
            0x16 => size == 1 || size == 2,
            0x1a => upper && minimum,
            0x1b => !upper && !minimum,
            0x1c => upper || !minimum,
            0x1d => upper,
            0x1f => !upper,
            _ => false,
        };
    }
    let shape = bit(word, 30) || size != 3;
    match opcode {
        0x03 => true,
        0x01 | 0x05..=0x0b | 0x10 | 0x11 => shape,
        0x00 | 0x02 | 0x04 | 0x0c..=0x0f | 0x12 | 0x14 | 0x15 => size != 3,
        0x13 => {
            if upper {
                size == 0
            } else {
                size != 3
            }
        }
        0x16 => size == 1 || size == 2,
        0x17 => !upper && shape,
        0x19 if upper => !double,
        0x1d if !upper => !double,
        0x1c if !upper => !minimum && (bit(word, 30) || !double),
        _ => bit(word, 30) || !double,
    }
}

/// Bit 21 is one, bits 11:10 are zero.
fn three_different(word: u32, scalar: bool) -> bool {
    let (upper, size, opcode) = (bit(word, 29), bits(word, 22, 2), bits(word, 12, 4));
    let doubling = matches!(opcode, 9 | 11 | 13);
    if scalar || doubling {
        return !upper && doubling && (size == 1 || size == 2);
    }
    match opcode {
        14 => !upper && (size == 0 || size == 3),
        15 => false,
        _ => size != 3,
    }
}

/// Bit 21 is one, bits 11:10 are 10: two registers, across lanes, pairwise, AES and SHA.
fn two_misc(word: u32, scalar: bool) -> bool {
    let (quad, upper, size) = (bit(word, 30), bit(word, 29), bits(word, 22, 2));
    let (group, opcode) = (bits(word, 17, 5), bits(word, 12, 5));
    let wide_shape = quad || size != 3;
    match group {
        0b10000 if scalar => match opcode {
            0x03 | 0x07 | 0x1a | 0x1b | 0x1d => true,
            0x08 | 0x09 | 0x0b => size == 3,
            0x0a => !upper && size == 3,
            0x0c | 0x0d => size >= 2,
            0x0e => !upper && size >= 2,
            0x12 => upper && size != 3,
            0x14 => size != 3,
            0x16 => upper && size == 1,
            0x1c => size < 2,
            0x1f => !upper && size >= 2,
            _ => false,
        },
        0b10000 => match opcode {
            0x00 => size < if upper { 2 } else { 3 },
            0x01 => !upper && size == 0,
            0x02 | 0x04 | 0x06 | 0x12 | 0x14 => size != 3,
            0x03 | 0x07 | 0x08 | 0x09 | 0x0b => wide_shape,
            0x05 => size < 1 + u32::from(upper),
            0x0a => !upper && wide_shape,
            0x0c | 0x0d | 0x0f => size >= 2 && wide_shape,
            0x0e => !upper && size >= 2 && wide_shape,
            0x13 => upper && size != 3,
            0x16 => {
                if upper {
                    size == 1
                } else {
                    size < 3
                }
            }
            0x17 => !upper && size < 2,
            0x18 => (!upper || size < 2) && (quad || size & 1 == 0),
            0x19..=0x1b | 0x1d => quad || size & 1 == 0,
            0x1c => size == 2 || size == 0 || (size == 1 && quad),
            0x1e => size < 2 && (quad || size == 0),
            0x1f => (upper || size < 2) && (quad || size & 1 == 0),
            _ => false,
        },
        0b11000 if scalar => match opcode {
            0x1b => !upper && size == 3,
            0x0c | 0x0f => upper || size & 1 == 0,
            0x0d => size < if upper { 2 } else { 1 },
            _ => false,
        },
        0b11000 => match opcode {
            0x03 | 0x0a | 0x1a => size < 2 || (size == 2 && quad),
            0x1b => !upper && (size < 2 || (size == 2 && quad)),
            0x0c | 0x0f => size & 1 == 0 && (quad || !upper),
            _ => false,
        },
        // Half precision
        0b11100 if size & 1 == 1 => {
            const FIRST: u32 = set(&[0x1a, 0x1b, 0x1c, 0x1d]);
            const SECOND: u32 = set(&[0x0c, 0x0d, 0x1a, 0x1b, 0x1d]);
            let minimum = size == 3;
            let more = match (scalar, upper, minimum) {
                (true, false, true) => set(&[0x0e, 0x1f]),
                (true, _, _) => 0,
                (false, _, false) => set(&[0x18, 0x19]),
                (false, false, true) => set(&[0x0e, 0x0f, 0x18, 0x19]),
                (false, true, true) => set(&[0x0f, 0x19, 0x1f]),
            };
            within(more | if minimum { SECOND } else { FIRST }, opcode)
        }
        0b10100 if size == 0 && !upper && quad => {
            if scalar {
                opcode < 3
            } else {
                (4..8).contains(&opcode)
            }
        }
        _ => false,
    }
}

/// Bits 15 and 10 are one, bit 21 is zero: dot products, complex numbers, matrix products.
fn three_extra(word: u32, scalar: bool) -> bool {
    let (quad, upper, size, opcode) = (
        bit(word, 30),
        bit(word, 29),
        bits(word, 22, 2),
        bits(word, 11, 4),
    );
    let middle = size == 1 || size == 2;
    if scalar {
        return upper && opcode < 2 && middle;
    }
    match (upper, opcode) {
        (true, 0 | 1) => middle,
        (_, 2) | (false, 3) => size == 2,
        (_, 4) | (false, 5) => size == 2 && quad,
        (true, 8..=12 | 14) => size != 0 && (size != 3 || quad),
        (true, 13) => size == 1 && quad,
        (true, 15) => size == 1 || size == 3,
        _ => false,
    }
}

/// Bit 24 is one, bit 10 is zero.
fn indexed(word: u32, scalar: bool) -> bool {
    let (quad, upper, size, opcode) = (
        bit(word, 30),
        bit(word, 29),
        bits(word, 22, 2),
        bits(word, 12, 4),
    );
    let middle = size == 1 || size == 2;
    let floating = size == 0 || size == 2 || (size == 3 && quad && !bit(word, 21));
    if scalar {
        return match (upper, opcode) {
            (false, 1 | 5) | (_, 9) => floating,
            (false, 3 | 7 | 11 | 12) | (_, 13) | (true, 15) => middle,
            _ => false,
        };
    }
    match (upper, opcode) {
        (false, 1 | 5) | (_, 9) => floating,
        (false, 0 | 4) | (true, 8 | 12) | (_, 14) => size == 2,
        (false, 15) => true,
        (true, 1 | 3 | 5 | 7) => {
            (size == 1 && (quad || !bit(word, 11))) || (size == 2 && quad && !bit(word, 21))
        }
        (false, 2 | 3 | 6 | 7 | 8 | 10..=13) | (true, 0 | 2 | 4 | 6 | 10 | 13 | 15) => middle,
        _ => false,
    }
}

/// Bit 10 is one and immh (bits 22:19) is not zero.
fn shift_immediate(word: u32, scalar: bool) -> bool {
    let (quad, upper, high, opcode) = (
        bit(word, 30),
        bit(word, 29),
        bits(word, 19, 4),
        bits(word, 11, 5),
    );
    let double = high >= 8;
    let shape = if scalar { double } else { quad || !double };
    match opcode {
        0x00 | 0x02 | 0x04 | 0x06 | 0x0a => shape,
        0x08 => upper && shape,
        0x0c => upper && (scalar || shape),
        0x0e => scalar || shape,
        0x10 | 0x11 => !double && (upper || !scalar),
        0x12 | 0x13 => !double,
        0x14 => !double && !scalar,
        0x1c | 0x1f => high >= 2 && (scalar || quad || !double),
        _ => false,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Registers read and written; bit 31 is the stack pointer.
    fn uses(word: u32) -> (u32, u32) {
        let instruction = decode(word).unwrap_or_else(|| panic!("{word:08x}"));
        (instruction.reads(), instruction.writes())
    }

    fn set(registers: &[u8]) -> u32 {
        registers
            .iter()
            .fold(0, |mask, register| mask | 1 << register)
    }

    #[test]
    fn operands_and_the_meaning_of_31() {
        for (word, reads, writes) in [
            (0x9100_43ff, &[31][..], &[31][..]),          // add sp, sp, #16
            (0xb100_43ff, &[31], &[]),                    // adds xzr, sp, #16
            (0xaa12_03e0, &[18], &[0]),                   // mov x0, x18
            (0xf2a0_0012, &[18], &[18]),                  // movk x18, #0, lsl #16
            (0x3300_0252, &[18], &[18]),                  // bfxil w18, w18, #0, #1
            (0x9b12_7c41, &[2, 18], &[1]),                // mul x1, x2, x18
            (0xa9bf_7bfd, &[29, 30, 31], &[31]),          // stp x29, x30, [sp, #-16]!
            (0xa8c1_7bfd, &[31], &[29, 30, 31]),          // ldp x29, x30, [sp], #16
            (0xf840_8652, &[18], &[18]),                  // ldr x18, [x18], #8
            (0x4cdf_7240, &[18], &[18]),                  // ld1 {v0.16b}, [x18], #16
            (0x4cd2_7240, &[18], &[18]),                  // ld1 {v0.16b}, [x18], x18
            (0x9400_0000, &[], &[30]),                    // bl
            (0xd63f_0240, &[18], &[30]),                  // blr x18
            (0xd65f_03c0, &[30], &[]),                    // ret
            (0xd503_233f, &[30, 31], &[30]),              // paciasp
            (0xd503_211f, &[16, 17], &[17]),              // pacia1716
            (0xc812_7c41, &[1, 2], &[18]),                // stxr w18, x1, [x2]
            (0xf832_0041, &[2, 18], &[1]),                // ldadd x18, x1, [x2]
            (0x4872_7c40, &[0, 1, 2, 18, 19], &[18, 19]), // casp x18, x19, x0, x1, [x2]
            (0x4e08_1e40, &[18], &[]),                    // mov v0.d[0], x18
            (0x9e66_0012, &[], &[18]),                    // fmov x18, d0
            (0xd53b_d052, &[], &[18]),                    // mrs x18, tpidr_el0
            (0xd51b_d052, &[18], &[]),                    // msr tpidr_el0, x18
            (0xf8a0_6840, &[0, 2], &[]),                  // prfm pldl1keep, [x2, x0]
        ] {
            assert_eq!(uses(word), (set(reads), set(writes)), "{word:08x}");
        }
        assert!(decode(0x4872_7c40).unwrap().group);
        assert_eq!(
            decode(0xaa12_03e0).unwrap().rename(0xaa12_03e0, 18, 9),
            0xaa09_03e0
        );
    }

    #[test]
    fn what_is_not_known_is_not_called_harmless() {
        for word in [
            0x2533_07e0, // sve: ptrue-like space
            0x0420_0000, // sve: add
            0xc080_0000, // sme
            0xffff_ffff,
            0x0000_0001 << 16, // not udf
            0x5ac0_2400,       // rbit space without a meaning
            0xb8bf_e000,       // atomic space without a meaning
        ] {
            assert_eq!(decode(word), None, "{word:08x}");
        }
    }

    #[test]
    fn flow_and_addresses() {
        let flow = |word| decode(word).unwrap().flow;
        assert_eq!(flow(0x17ff_ffff), Flow::Jump(-4));
        assert_eq!(flow(0x9600_0000), Flow::Call(-(1 << 27)));
        assert_eq!(flow(0x3600_0052), Flow::Conditional(8));
        assert_eq!(flow(0xd61f_0240), Flow::IndirectJump);
        assert_eq!(flow(0), Flow::Trap);
        assert_eq!(
            decode(0xb000_0012).unwrap().relative,
            Some(Relative::Adrp(4096))
        );
        assert_eq!(
            decode(0x10ff_fff2).unwrap().relative,
            Some(Relative::Adr(-4))
        );
        let memory = decode(0xa9bf_7bfd).unwrap().memory.unwrap();
        assert_eq!(
            (memory.store, memory.address, memory.size),
            (true, Address::Pre(-16), 16)
        );
    }
}
