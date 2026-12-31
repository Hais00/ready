// SPDX-License-Identifier: GPL-3.0-only
//! A Mach-O dylib with one exported symbol and segments of our own: writer and reader.
use crate::elf::{Error, PAGE};
use crate::{sha256, sign};

pub const READ: u32 = 1;
pub const WRITE: u32 = 2;
pub const EXECUTE: u32 = 4;
/// The first system this may run on, which is also Ready's.
const MACOS: u32 = 14 << 16;
const SYSTEM: &str = "/usr/lib/libSystem.B.dylib";
const SEGMENT: u32 = 0x19;
const SECTION: usize = 80;

macro_rules! fail { ($($arg:tt)*) => { return Err(Error(format!($($arg)*))) } }

/// One segment after __TEXT. `lead` zero bytes come before `data`, zeroes after it.
pub struct Body<'a> {
    pub name: String,
    pub vmaddr: u64,
    pub vmsize: u64,
    pub protection: u32,
    pub lead: usize,
    pub data: &'a [u8],
}

pub struct Dylib<'a> {
    pub name: String,
    pub uuid: [u8; 16],
    pub symbol: &'static str,
    /// The exported constant and the code, together the contents of __TEXT.
    pub constant: Vec<u8>,
    pub code: Vec<u8>,
    pub bodies: Vec<Body<'a>>,
    /// Words that replace those of the bodies, by address.
    pub changes: Vec<(u64, u32)>,
}

fn string_command(kind: u32, name: &str, version: u32) -> Vec<u8> {
    let size = (24 + name.len() + 1).next_multiple_of(8);
    let mut out = Vec::with_capacity(size);
    for word in [kind, size as u32, 24, 2, version, 0x10000] {
        out.extend_from_slice(&word.to_le_bytes());
    }
    out.extend_from_slice(name.as_bytes());
    out.resize(size, 0);
    out
}
fn words(values: &[u32]) -> Vec<u8> {
    values.iter().flat_map(|value| value.to_le_bytes()).collect()
}
fn name16(name: &str) -> [u8; 16] {
    let mut out = [0; 16];
    out[..name.len()].copy_from_slice(name.as_bytes());
    out
}
fn uleb(mut value: u64) -> Vec<u8> {
    let mut out = Vec::new();
    loop {
        let byte = (value & 0x7f) as u8;
        value >>= 7;
        out.push(if value == 0 { byte } else { byte | 0x80 });
        if value == 0 {
            return out;
        }
    }
}
/// The export trie with one symbol.
fn trie(symbol: &str, address: u64) -> Vec<u8> {
    let mut leaf = vec![0u8]; // an ordinary export
    leaf.extend(uleb(address));
    let mut out = vec![0, 1];
    out.extend_from_slice(symbol.as_bytes());
    out.push(0);
    out.push(out.len() as u8 + 1);
    out.push(leaf.len() as u8);
    out.extend(leaf);
    out.push(0);
    out.resize(out.len().next_multiple_of(8), 0);
    out
}
fn segment(name: &str, vm: (u64, u64), file: (u64, u64), protection: u32, sections: u32) -> Vec<u8> {
    let mut out = words(&[SEGMENT, 72 + sections * SECTION as u32]);
    out.extend_from_slice(&name16(name));
    for value in [vm.0, vm.1, file.0, file.1] {
        out.extend_from_slice(&value.to_le_bytes());
    }
    out.extend(words(&[protection, protection, sections, 0]));
    out
}

impl Dylib<'_> {
    /// Where the constant and the code are, from the number of segments and the name alone.
    pub fn places(name: &str, bodies: usize, constant: usize) -> (u64, u64) {
        let commands = 72 * (bodies + 2) + 2 * SECTION + string_command(0, name, 0).len() + 16 * 3 + 24 + 80 + 24 + 24
            + string_command(0, SYSTEM, 0).len();
        let constant_at = (32 + commands).next_multiple_of(16);
        (constant_at as u64, (constant_at + constant).next_multiple_of(16) as u64)
    }

    pub fn write(&self, threads: usize) -> Result<Vec<u8>, Error> {
        let (constant_at, code_at) = Self::places(&self.name, self.bodies.len(), self.constant.len());
        let text = (code_at + self.code.len() as u64).next_multiple_of(PAGE);
        let mut end = text;
        let (mut commands, mut count) = (Vec::new(), 0u32);
        let mut add = |bytes: Vec<u8>| {
            commands.extend(bytes);
            count += 1;
        };
        let mut head = segment("__TEXT", (0, text), (0, text), READ | EXECUTE, 2);
        for (name, at, size, flags) in [
            ("__const", constant_at, self.constant.len(), 0u32),
            ("__text", code_at, self.code.len(), 0x8000_0400),
        ] {
            head.extend_from_slice(&name16(name));
            head.extend_from_slice(&name16("__TEXT"));
            head.extend_from_slice(&at.to_le_bytes());
            head.extend_from_slice(&(size as u64).to_le_bytes());
            head.extend(words(&[at as u32, 4, 0, 0, flags, 0, 0, 0]));
        }
        add(head);
        let (mut file, mut offsets) = (text, Vec::new());
        for body in &self.bodies {
            let size = ((body.lead + body.data.len()) as u64).next_multiple_of(PAGE);
            if body.vmaddr < end || body.vmaddr % PAGE != 0 || body.vmsize % PAGE != 0 || size > body.vmsize {
                fail!("segment {} does not fit", body.name);
            }
            end = body.vmaddr + body.vmsize;
            add(segment(&body.name, (body.vmaddr, body.vmsize), (file, size), body.protection, 0));
            offsets.push(file);
            file += size;
        }
        let linkedit = file;
        let mut link = Vec::new();
        // No fixups: the loader relocates the image itself. One entry for each segment, all empty.
        let segments = self.bodies.len() as u32 + 2;
        let starts = 36 + 4 * segments;
        let mut fixups = words(&[0, 32, starts, starts, 0, 1, 0, 0, segments]);
        fixups.resize((starts as usize).next_multiple_of(8), 0);
        let exports = trie(self.symbol, constant_at);
        let mut symbol = words(&[2]);
        symbol.extend_from_slice(&[0x0f, 1, 0, 0]); // external, in the first section
        symbol.extend_from_slice(&constant_at.to_le_bytes());
        let mut strings = format!(" \0{}\0", self.symbol).into_bytes();
        strings.resize(strings.len().next_multiple_of(8), 0);
        let mut place = |bytes: &[u8]| {
            let at = linkedit as u32 + link.len() as u32;
            link.extend_from_slice(bytes);
            (at, bytes.len() as u32)
        };
        let (fixups, exports, symbols, strings) = (place(&fixups), place(&exports), place(&symbol), place(&strings));
        link.resize(link.len().next_multiple_of(16), 0);
        let code = linkedit as usize + link.len();
        let signed = sign::size(code, &self.name);
        let linkedit_bytes = (link.len() + signed) as u64;
        let linkedit_size = linkedit_bytes.next_multiple_of(PAGE);
        add(segment("__LINKEDIT", (end, linkedit_size), (linkedit, linkedit_bytes), READ, 0));
        add(string_command(0xd, &self.name, 0x10000)); // LC_ID_DYLIB
        add(words(&[0x8000_0034, 16, fixups.0, fixups.1])); // LC_DYLD_CHAINED_FIXUPS
        add(words(&[0x8000_0033, 16, exports.0, exports.1])); // LC_DYLD_EXPORTS_TRIE
        add(words(&[2, 24, symbols.0, 1, strings.0, strings.1])); // LC_SYMTAB
        let mut dynamic = [0u32; 20];
        (dynamic[0], dynamic[1], dynamic[5], dynamic[6]) = (0xb, 80, 1, 1); // LC_DYSYMTAB, one external symbol
        add(words(&dynamic));
        let mut uuid = words(&[0x1b, 24]);
        uuid.extend_from_slice(&self.uuid);
        add(uuid);
        add(words(&[0x32, 24, 1, MACOS, MACOS, 0])); // LC_BUILD_VERSION
        add(string_command(0xc, SYSTEM, 0x10000)); // LC_LOAD_DYLIB
        add(words(&[0x1d, 16, code as u32, signed as u32])); // LC_CODE_SIGNATURE

        let mut out = Vec::with_capacity(code + signed);
        // MH_DYLIB for arm64, NOUNDEFS | DYLDLINK | TWOLEVEL
        out.extend(words(&[0xfeed_facf, 0x0100_000c, 0, 6, count, commands.len() as u32, 0x85, 0]));
        out.extend(commands);
        if out.len() as u64 > constant_at {
            fail!("the load commands are longer than expected");
        }
        out.resize(constant_at as usize, 0);
        out.extend_from_slice(&self.constant);
        out.resize(code_at as usize, 0);
        out.extend_from_slice(&self.code);
        out.resize(text as usize, 0);
        for body in &self.bodies {
            out.resize(out.len() + body.lead, 0);
            out.extend_from_slice(body.data);
            out.resize(out.len().next_multiple_of(PAGE as usize), 0);
        }
        for &(vmaddr, word) in &self.changes {
            let body = self.bodies.iter().position(|b| vmaddr >= b.vmaddr && vmaddr - b.vmaddr < b.vmsize);
            let at = body.map(|i| (vmaddr - self.bodies[i].vmaddr) as usize).zip(body);
            let Some((from, i)) = at.filter(|&(from, i)| {
                let body = &self.bodies[i];
                body.protection & EXECUTE != 0 && from >= body.lead && from + 4 <= body.lead + body.data.len()
            }) else {
                fail!("a change at {vmaddr:#x} is not in code")
            };
            let from = offsets[i] as usize + from;
            out[from..from + 4].copy_from_slice(&word.to_le_bytes());
        }
        out.extend(link);
        debug_assert_eq!(out.len(), code);
        let signature = sign::signature(&out, &self.name, text, threads);
        out.extend(signature);
        Ok(out)
    }
}

/// What a reader finds in a dylib. It trusts nothing.
pub struct Reader<'a> {
    pub bytes: &'a [u8],
    pub segments: Vec<Mapped>,
    pub symbol: Option<u64>,
}
#[derive(Debug, Clone, PartialEq)]
pub struct Mapped {
    pub name: String,
    pub vmaddr: u64,
    pub vmsize: u64,
    pub offset: u64,
    pub filesize: u64,
    pub protection: (u32, u32),
}
impl<'a> Reader<'a> {
    pub fn parse(bytes: &'a [u8], symbol: &str) -> Result<Self, Error> {
        let word = |at: usize| -> Result<u32, Error> {
            let piece = bytes.get(at..at.saturating_add(4)).ok_or(Error("the dylib is cut".into()))?;
            Ok(u32::from_le_bytes(piece.try_into().unwrap()))
        };
        let long = |at: usize| -> Result<u64, Error> { Ok(u64::from(word(at)?) | u64::from(word(at + 4)?) << 32) };
        if word(0)? != 0xfeed_facf || word(4)? != 0x0100_000c || word(12)? != 6 {
            fail!("not an arm64 dylib");
        }
        let (mut at, mut segments, mut found) = (32, Vec::new(), None);
        for _ in 0..word(16)? {
            let (kind, size) = (word(at)?, word(at + 4)? as usize);
            if size < 8 {
                fail!("a load command of {size} bytes");
            }
            if kind == SEGMENT {
                let name = bytes.get(at + 8..at + 24).unwrap_or_default();
                let name = String::from_utf8_lossy(name.split(|&byte| byte == 0).next().unwrap()).into_owned();
                let (vmaddr, vmsize, offset, filesize) = (long(at + 24)?, long(at + 32)?, long(at + 40)?, long(at + 48)?);
                if offset.checked_add(filesize).is_none_or(|end| end > bytes.len() as u64) || filesize > vmsize {
                    if name != "__LINKEDIT" || filesize > vmsize {
                        fail!("segment {name} is not in the file");
                    }
                }
                segments.push(Mapped { name, vmaddr, vmsize, offset, filesize, protection: (word(at + 56)?, word(at + 60)?) });
            }
            if kind == 2 {
                let (symbols, count, strings) = (word(at + 8)? as usize, word(at + 12)?, word(at + 16)? as usize);
                for i in 0..count as usize {
                    let entry = symbols + i * 16;
                    let name = strings + word(entry)? as usize;
                    let end = name + symbol.len();
                    if bytes.get(name..end) == Some(symbol.as_bytes()) && bytes.get(end) == Some(&0) {
                        found = Some(long(entry + 8)?);
                    }
                }
            }
            at += size;
        }
        Ok(Reader { bytes, segments, symbol: found })
    }

    /// The file's bytes at an address, inside one segment.
    pub fn at(&self, vmaddr: u64, bytes: u64) -> Option<&'a [u8]> {
        let s = self.segments.iter().find(|s| vmaddr >= s.vmaddr && vmaddr - s.vmaddr < s.vmsize)?;
        let from = vmaddr - s.vmaddr;
        (bytes <= s.filesize && from <= s.filesize - bytes).then(|| &self.bytes[(s.offset + from) as usize..][..bytes as usize])
    }

    /// Every page of the code signature, recomputed. Returns the code directory's hash.
    pub fn check_signature(&self, threads: usize) -> Result<String, Error> {
        let mut at = 32;
        let word = |at: usize| u32::from_le_bytes(self.bytes[at..at + 4].try_into().unwrap());
        for _ in 0..word(16) {
            if word(at) == 0x1d {
                let (offset, size) = (word(at + 8) as usize, word(at + 12) as usize);
                if offset + size != self.bytes.len() {
                    fail!("the signature does not end the file");
                }
                let blob = &self.bytes[offset..];
                let big = |at: usize| blob.get(at..at + 4).map(|b| u32::from_be_bytes(b.try_into().unwrap()) as usize);
                let (Some(directory), Some(length)) = (big(16), big(16).and_then(|d| big(d + 4))) else { fail!("no code directory") };
                let (Some(hashes), Some(slots), Some(limit)) = (big(directory + 16), big(directory + 28), big(directory + 32)) else {
                    fail!("no code directory")
                };
                let expected = sha256::pages(&self.bytes[..offset], sign::PAGE, threads);
                if limit != offset || slots * 32 != expected.len() || blob.get(directory + hashes..).is_none_or(|b| !b.starts_with(&expected)) {
                    fail!("a page does not have the hash the signature gives");
                }
                let Some(whole) = blob.get(directory..directory + length) else { fail!("the code directory is cut") };
                return Ok(sha256::hex(&sha256::digest(whole)[..20]));
            }
            at += word(at + 4) as usize;
        }
        fail!("not signed")
    }
}
