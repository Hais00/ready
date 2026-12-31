// SPDX-License-Identifier: GPL-3.0-only
//! One module: the ELF, its translation and the dylib that carries both.
//!
//! ```text
//!     0            Mach header, load commands, ready_aot_image, out-of-line sequences   (__TEXT)
//!     RESERVE * n  the ELF from its first page, every PT_LOAD at its own distance       (__ELF0, __ELF1, ...)
//! ```
use crate::elf::{self, Elf, Error, Segment};
use crate::isa;
use crate::macho::{Body, Dylib, Reader, EXECUTE, READ, WRITE};
use crate::sha256::{self, Digest};
use crate::virtualize::{self, Function, Output, Text};
use crate::{TRANSLATION_VERSION, X18_KEY};

/// Raised when this file or `macho` lays the same translation out in another way.
pub const VERSION: u32 = 1;
pub const SYMBOL: &str = "_ready_aot_image";
const MAGIC: u32 = 0x544f_4152; // 'RAOT'
const STRUCT_VERSION: u32 = 1;
const STRUCT_SIZE: usize = 96;
/// Room for __TEXT in the address space. The image's place, and with it the address of the sequences as the
/// translation sees it, must not depend on how many sequences there are.
const RESERVE: u64 = 2 << 20;
/// Reach of B and ADRP is more; a conditional branch never leaves its function.
const REACH: u64 = 128 << 20;

macro_rules! fail { ($($arg:tt)*) => { return Err(Error(format!($($arg)*))) } }

/// `struct ready_aot_image`.
#[derive(Clone, Debug, PartialEq)]
pub struct Metadata {
    pub magic: u32,
    pub version: u32,
    pub x18_key: u32,
    pub flags: u32,
    pub elf_sha256: Digest,
    pub image_base: i64,
    pub image_span: u64,
    pub ehdr_vaddr: u64,
    pub sequences: i64,
    pub sequences_size: u64,
    pub patched: u32,
    pub tpidr: u32,
}
impl Metadata {
    fn bytes(&self) -> Vec<u8> {
        let mut out = Vec::with_capacity(STRUCT_SIZE);
        for value in [self.magic, self.version, self.x18_key, self.flags] {
            out.extend_from_slice(&value.to_le_bytes());
        }
        out.extend_from_slice(&self.elf_sha256);
        for value in [self.image_base as u64, self.image_span, self.ehdr_vaddr, self.sequences as u64, self.sequences_size] {
            out.extend_from_slice(&value.to_le_bytes());
        }
        out.extend_from_slice(&self.patched.to_le_bytes());
        out.extend_from_slice(&self.tpidr.to_le_bytes());
        debug_assert_eq!(out.len(), STRUCT_SIZE);
        out
    }
    fn read(bytes: &[u8]) -> Self {
        let word = |at: usize| u32::from_le_bytes(bytes[at..at + 4].try_into().unwrap());
        let long = |at: usize| u64::from_le_bytes(bytes[at..at + 8].try_into().unwrap());
        Metadata {
            magic: word(0),
            version: word(4),
            x18_key: word(8),
            flags: word(12),
            elf_sha256: bytes[16..48].try_into().unwrap(),
            image_base: long(48) as i64,
            image_span: long(56),
            ehdr_vaddr: long(64),
            sequences: long(72) as i64,
            sequences_size: long(80),
            patched: word(88),
            tpidr: word(92),
        }
    }
    pub fn json(&self, extra: &str) -> String {
        format!(
            "{{\n  \"magic\": {},\n  \"version\": {},\n  \"x18_key\": {},\n  \"flags\": {},\n  \"elf_sha256\": \"{}\",\n  \
             \"image_base\": {},\n  \"image_span\": {},\n  \"ehdr_vaddr\": {},\n  \"sequences\": {},\n  \
             \"sequences_size\": {},\n  \"patched\": {},\n  \"tpidr\": {}{extra}\n}}",
            self.magic, self.version, self.x18_key, self.flags, sha256::hex(&self.elf_sha256), self.image_base,
            self.image_span, self.ehdr_vaddr, self.sequences, self.sequences_size, self.patched, self.tpidr
        )
    }
}

pub struct Built {
    pub dylib: Vec<u8>,
    pub metadata: Metadata,
    pub functions: usize,
}

/// `<sha256 of ELF>-<TRANSLATION_VERSION>`, the dylib's name without its extension.
pub fn stem(digest: &Digest) -> String {
    format!("{}-{TRANSLATION_VERSION}", sha256::hex(digest))
}

fn protection(s: &Segment) -> u32 {
    READ | if s.flags & elf::WRITE != 0 { WRITE } else { 0 } | if s.flags & elf::EXECUTE != 0 { EXECUTE } else { 0 }
}

fn branch(from: i64, to: i64) -> u32 {
    0x1400_0000 | ((to - from) >> 2) as u32 & 0x03ff_ffff
}

/// MRS Xt, CTR_EL0. macOS does not let a program read it: elsewhere the loader answers the SIGILL, here the register's
/// value is part of the code, so that the program's own signal handlers are left alone. 64-byte lines: no larger than the
/// real ones, so that a loop over them misses none.
const CTR_EL0: u32 = 0xd53b_0020;
const TPIDR_EL0: u32 = 0xd53b_d040; // MRS Xt too
const CTR_VALUE: u32 = 0x8444_c004;
fn cache_type(text: &Text, functions: &[Function], sequences: i64, out: &mut Output) -> Result<(), Error> {
    let translated = out.words.len();
    if let Some(i) = out.sequences.iter().position(|word| word & !0x1f == CTR_EL0) {
        fail!("CTR_EL0 is read among instructions that moved, in word {i} of the sequences");
    }
    for at in functions.iter().flat_map(|f| (f.start..f.end).step_by(4)) {
        let Some(word) = text.word(at).filter(|word| word & !0x1f == CTR_EL0) else { continue };
        let register = word & 0x1f;
        if register == 18 || out.words[..translated].binary_search_by_key(&at, |&(place, _)| place).is_ok() {
            fail!("{at:#x}: CTR_EL0 is read into x18 or where x18 is translated");
        }
        let start = sequences + out.sequences.len() as i64 * 4;
        out.words.push((at, branch(at as i64, start)));
        out.report.runs += 1;
        out.sequences.push(0xd280_0000 | (CTR_VALUE & 0xffff) << 5 | register); // movz
        out.sequences.push(0xf2a0_0000 | (CTR_VALUE >> 16) << 5 | register); // movk, lsl #16
        out.sequences.push(branch(start + 8, at as i64 + 4));
    }
    Ok(())
}

/// Deterministic: the same bytes for the same ELF and TRANSLATION_VERSION.
pub fn build(bytes: &[u8], digest: &Digest, threads: usize) -> Result<Built, Error> {
    let elf = Elf::parse(bytes)?;
    let (functions, landings) = elf.functions()?;
    let code: Vec<_> = elf.segments.iter().filter(|s| s.flags & elf::EXECUTE != 0).collect();
    let mut text = Text::new().pointers(elf.pointers.iter().copied()).descriptors(elf.descriptors.iter().copied()).landings(landings);
    for s in elf.segments.iter().filter(|s| s.flags & elf::WRITE == 0) {
        let add = if s.flags & elf::EXECUTE != 0 { Text::code } else { Text::data };
        text = add(text, s.vaddr, elf.contents(s));
    }
    let name = format!("ready-elf-aot.{}", &stem(digest)[..16]);
    let (constant_at, code_at) = Dylib::places(&name, elf.segments.len(), STRUCT_SIZE);
    let (first, end) = elf.span();
    let mut reserve = RESERVE;
    let (base, out) = loop {
        let base = reserve as i64 - (first & !0xffff) as i64; // of ELF address 0
        let sequences = code_at as i64 - base;
        let mut out = virtualize::translate(&text, &functions, sequences).map_err(|e| Error(e.to_string()))?;
        cache_type(&text, &functions, sequences, &mut out)?;
        let used = code_at + out.sequences.len() as u64 * 4;
        if used <= reserve {
            break (base, out);
        }
        reserve = used.next_multiple_of(RESERVE);
    };
    if let Some(far) = code.iter().map(|s| (base + (s.vaddr + s.filesz) as i64) as u64 - code_at).find(|&far| far >= REACH) {
        fail!("code {far} bytes from the sequences: a branch does not reach");
    }
    let metadata = Metadata {
        magic: MAGIC,
        version: STRUCT_VERSION,
        x18_key: X18_KEY,
        flags: 0,
        elf_sha256: *digest,
        image_base: base - constant_at as i64,
        image_span: end,
        ehdr_vaddr: elf.header_vaddr,
        sequences: (code_at - constant_at) as i64,
        sequences_size: out.sequences.len() as u64 * 4,
        patched: out.words.len() as u32 - out.report.thread_reads,
        tpidr: out.report.thread_reads,
    };
    let bodies = elf.segments.iter().enumerate().map(|(i, s)| Body {
        name: format!("__ELF{i}"),
        vmaddr: (base + s.first_page() as i64) as u64,
        vmsize: s.end_page() - s.first_page(),
        protection: protection(s),
        lead: (s.vaddr - s.first_page()) as usize,
        data: elf.contents(s),
    });
    let mut uuid: [u8; 16] = sha256::digest(stem(digest).as_bytes())[..16].try_into().unwrap();
    uuid[6] = uuid[6] & 0x0f | 0x80; // version 8, RFC 9562
    uuid[8] = uuid[8] & 0x3f | 0x80;
    let dylib = Dylib {
        uuid,
        symbol: SYMBOL,
        constant: metadata.bytes(),
        code: out.sequences.iter().flat_map(|word| word.to_le_bytes()).collect(),
        bodies: bodies.collect(),
        changes: out.words.iter().map(|&(vaddr, word)| ((base + vaddr as i64) as u64, word)).collect(),
        name,
    };
    Ok(Built { dylib: dylib.write(threads)?, metadata, functions: functions.len() })
}

pub fn metadata(reader: &Reader) -> Result<Metadata, Error> {
    let Some(bytes) = reader.symbol.and_then(|at| reader.at(at, STRUCT_SIZE as u64)) else { fail!("no {SYMBOL}") };
    let metadata = Metadata::read(bytes);
    if metadata.magic != MAGIC || metadata.version != STRUCT_VERSION {
        fail!("{SYMBOL} has another version");
    }
    Ok(metadata)
}

const BLR_X18: u32 = 0xd63f_0240;
/// What `virtualize` leaves in place of an instruction that moved with the one before it.
const TRAP: u32 = 0xd42a_4300;
/// B and BL.
fn branch_target(vaddr: u64, word: u32) -> Option<i64> {
    (word & 0x7c00_0000 == 0x1400_0000).then(|| vaddr as i64 + i64::from((word << 6) as i32 >> 4))
}

/// The same instruction with another register for x18: only places of an operand that held 18 are different, and none
/// still holds it.
fn renamed(was: u32, now: u32) -> bool {
    let mut left = was ^ now;
    for shift in OPERANDS.into_iter().filter(|shift| was >> shift & 0x1f == 18) {
        left &= !(0x1f << shift);
    }
    left == 0 && !forbidden(now)
}
const OPERANDS: [u32; 4] = [0, 5, 10, 16];
/// It names x18, or reads a register that Linux has for programs and macOS does not.
fn forbidden(word: u32) -> bool {
    word & !0x1f == TPIDR_EL0
        || word & !0x1f == CTR_EL0
        || OPERANDS.iter().any(|shift| word >> shift & 0x1f == 18) && isa::decode(word).is_none_or(|i| i.names(18))
}

#[derive(Debug, Default, PartialEq)]
pub struct Proof {
    pub words: u64,
    pub branches: u64,
    pub renamed: u64,
    pub dead: u64,
    pub thread_pointers: u64,
    pub elf_bytes: u64,
    pub signature: String,
}

/// Compares a dylib with its ELF twice: as a whole with a new translation, and with `differences`.
pub fn verify(bytes: &[u8], dylib: &[u8], threads: usize) -> Result<Proof, Error> {
    let built = build(bytes, &sha256::digest(bytes), threads)?;
    if built.dylib != dylib {
        let at = built.dylib.iter().zip(dylib).position(|(a, b)| a != b).unwrap_or(built.dylib.len().min(dylib.len()));
        fail!("the dylib differs from a new translation at file offset {at:#x}");
    }
    differences(bytes, dylib, threads)
}

/// Compares word by word without asking the translation what it did. Three changes are allowed, all inside functions:
/// MRS TPIDR_EL0 to TPIDRRO_EL0, another register in the places that named x18, and a branch into the sequences (BL only
/// for BLR x18) with traps in what it jumps over. Then no instruction of a function or a sequence names x18 or reads a register macOS keeps for itself.
/// Protections and signature are checked too.
pub fn differences(bytes: &[u8], dylib: &[u8], threads: usize) -> Result<Proof, Error> {
    let reader = Reader::parse(dylib, SYMBOL)?;
    let metadata = metadata(&reader)?;
    if metadata.elf_sha256 != sha256::digest(bytes) {
        fail!("the dylib is of another library");
    }
    let base = (reader.symbol.unwrap() as i64).wrapping_add(metadata.image_base); // whatever it says, `at` looks it up
    let sequences = {
        let start = metadata.sequences.wrapping_sub(metadata.image_base);
        start..start.wrapping_add(metadata.sequences_size as i64)
    };
    let elf = Elf::parse(bytes)?;
    let (functions, _) = elf.functions()?;
    let mut proof = Proof { signature: reader.check_signature(threads)?, ..Proof::default() };
    // Where each run of the sequences begins: a branch of the text goes there.
    let mut runs = Vec::new();
    for s in elf.segments.iter().filter(|s| s.flags & elf::EXECUTE != 0) {
        let now = reader.at((base + s.vaddr as i64) as u64, s.filesz).unwrap_or_default();
        for (i, (was, now)) in elf.contents(s).chunks_exact(4).zip(now.chunks_exact(4)).enumerate() {
            if was == now {
                continue;
            }
            runs.extend(branch_target(s.vaddr + i as u64 * 4, u32::from_le_bytes(now.try_into().unwrap())));
        }
    }
    runs.sort_unstable();
    runs.dedup();
    let Some(moved) = reader.at((base + sequences.start) as u64, metadata.sequences_size) else { fail!("no sequences") };
    if let Some(i) = moved.chunks_exact(4).position(|word| forbidden(u32::from_le_bytes(word.try_into().unwrap()))) {
        fail!("the sequence at {:#x} names x18 or a register that is not there", sequences.start + i as i64 * 4);
    }
    for s in &elf.segments {
        let start = (base + s.first_page() as i64) as u64;
        let Some(mapped) = reader.segments.iter().find(|m| m.vmaddr == start) else { fail!("no segment for {:#x}", s.vaddr) };
        if mapped.vmsize != s.end_page() - s.first_page() || mapped.protection != (protection(s), protection(s)) {
            fail!("the segment for {:#x} has another size or protection", s.vaddr);
        }
        let lead = (s.vaddr - s.first_page()) as usize;
        let now = &dylib[mapped.offset as usize..][..mapped.filesize as usize];
        let (before, now, tail) = (&now[..lead], &now[lead..lead + s.filesz as usize], &now[lead + s.filesz as usize..]);
        if before.iter().chain(tail).any(|&byte| byte != 0) {
            fail!("bytes around the segment at {:#x} are not zero", s.vaddr);
        }
        proof.elf_bytes += s.filesz;
        let was = elf.contents(s);
        if s.flags & elf::EXECUTE == 0 {
            if was != now {
                fail!("data at {:#x} differ", s.vaddr);
            }
            continue;
        }
        let whole = was.len() & !3;
        if was[whole..] != now[whole..] {
            fail!("the end of the segment at {:#x} differs", s.vaddr);
        }
        // Where the instructions that can have moved to a run end: each has at least its own word there.
        let moved_to = |at: u64, target: i64| -> u64 {
            let next = runs.get(runs.partition_point(|&start| start <= target)).copied().unwrap_or(sequences.end);
            at + (next - target) as u64
        };
        let mut over = 0;
        // One of them must be the reason to move.
        let reason = |from: u64, to: u64| {
            let from = (from - s.vaddr) as usize;
            let to = ((to - s.vaddr) as usize).min(whole);
            was[from..to].chunks_exact(4).any(|word| {
                let word = u32::from_le_bytes(word.try_into().unwrap());
                forbidden(word) && word & !0x1f != TPIDR_EL0
            })
        };
        for (i, (was, now)) in was.chunks_exact(4).zip(now.chunks_exact(4)).enumerate() {
            let at = s.vaddr + i as u64 * 4;
            let (was, now) = (u32::from_le_bytes(was.try_into().unwrap()), u32::from_le_bytes(now.try_into().unwrap()));
            if was == now && !forbidden(now) {
                continue;
            }
            let owner = functions.partition_point(|f| f.start <= at);
            let inside = owner != 0 && at < functions[owner - 1].end;
            match (was == now, inside) {
                (true, true) => fail!("{at:#x} still names x18 or a register that is not there"),
                (true, false) => continue, // data between the functions
                (false, false) => fail!("{at:#x} changed and is in no function"),
                (false, true) => {}
            }
            proof.words += 1;
            if was & !0x1f == TPIDR_EL0 && now == was | 0x20 {
                proof.thread_pointers += 1;
            } else if renamed(was, now) {
                proof.renamed += 1;
            } else if now == TRAP && at < over {
                proof.dead += 1;
            } else if branch_target(at, now).is_some_and(|target| sequences.contains(&target) && (now >> 31 == 0 || was == BLR_X18)) {
                proof.branches += 1;
                over = moved_to(at, branch_target(at, now).unwrap());
                if !reason(at, over) {
                    fail!("{at:#x} is not allowed to move: nothing there names x18");
                }
            } else {
                fail!("{at:#x} changed to {now:#010x}, which is not allowed");
            }
        }
    }
    Ok(proof)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::virtualize::Report;

    #[test]
    fn a_read_of_the_cache_type_that_moved_is_refused() {
        let code = (CTR_EL0 | 3).to_le_bytes();
        let text = Text::new().code(0x1000, &code);
        let functions = [Function { start: 0x1000, end: 0x1004 }];
        let after = |words: Vec<(u64, u32)>, sequences: Vec<u32>| {
            let mut out = Output { words, sequences, report: Report::default() };
            cache_type(&text, &functions, -0x1000, &mut out).map(|()| out)
        };
        assert_eq!(after(vec![], vec![]).unwrap().sequences.len(), 3);
        assert!(after(vec![(0x1000, TRAP)], vec![]).is_err());
        assert!(after(vec![], vec![CTR_EL0 | 3]).is_err());
    }
}
