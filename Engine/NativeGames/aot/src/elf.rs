// SPDX-License-Identifier: GPL-3.0-only
//! What the translation needs of a Linux AArch64 shared object: segments, function ranges and the promise that the
//! loader's relocations never touch code. Section headers are not used: a stripped library may have none.
use crate::virtualize::Function;
use std::fmt;

pub const PAGE: u64 = 0x4000;
pub const EXECUTE: u32 = 1;
pub const WRITE: u32 = 2;
const LOAD: u32 = 1;
const DYNAMIC: u32 = 2;
const EH_FRAME: u32 = 0x6474_e550;
/// The loader takes no larger image.
const LARGEST: u64 = 256 << 20;

#[derive(Debug)]
pub struct Error(pub String);
impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        f.write_str(&self.0)
    }
}
impl std::error::Error for Error {}
macro_rules! fail { ($($arg:tt)*) => { return Err(Error(format!($($arg)*))) } }

/// A PT_LOAD.
#[derive(Clone, Debug, PartialEq)]
pub struct Segment {
    pub offset: u64,
    pub vaddr: u64,
    pub filesz: u64,
    pub memsz: u64,
    pub flags: u32,
}
impl Segment {
    pub fn first_page(&self) -> u64 {
        self.vaddr & !(PAGE - 1)
    }
    pub fn end_page(&self) -> u64 {
        (self.vaddr + self.memsz).next_multiple_of(PAGE)
    }
    fn holds(&self, vaddr: u64, bytes: u64, size: u64) -> bool {
        vaddr >= self.vaddr && bytes <= size && vaddr - self.vaddr <= size - bytes
    }
}

pub struct Elf<'a> {
    bytes: &'a [u8],
    pub segments: Vec<Segment>,
    pub header_vaddr: u64,
    /// Every address in the image that a relocation stores.
    pub pointers: Vec<u64>,
    /// The places of TLS descriptors.
    pub descriptors: Vec<u64>,
    dynamic: (u64, u64),
    eh_frame: u64,
}

fn u16_at(b: &[u8], at: usize) -> u16 {
    u16::from_le_bytes(b[at..at + 2].try_into().unwrap())
}
fn u32_at(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(b[at..at + 4].try_into().unwrap())
}
fn u64_at(b: &[u8], at: usize) -> u64 {
    u64::from_le_bytes(b[at..at + 8].try_into().unwrap())
}

impl<'a> Elf<'a> {
    pub fn parse(bytes: &'a [u8]) -> Result<Self, Error> {
        if bytes.len() < 64 || &bytes[..4] != b"\x7fELF" {
            fail!("not an ELF file");
        }
        // 64-bit, little endian, shared object, AArch64.
        if bytes[4] != 2 || bytes[5] != 1 || u16_at(bytes, 16) != 3 || u16_at(bytes, 18) != 183 {
            fail!("not a 64-bit little-endian AArch64 shared object");
        }
        let (table, size, count) = (u64_at(bytes, 32), u16_at(bytes, 54), u16_at(bytes, 56) as u64);
        let end = table.checked_add(count * 56).filter(|&end| end <= bytes.len() as u64);
        let (true, Some(headers_end)) = (size == 56, end) else { fail!("the program headers are not in the file") };
        let (mut segments, mut dynamic, mut eh_frame) = (Vec::<Segment>::new(), None, None);
        for header in bytes[table as usize..headers_end as usize].chunks_exact(56) {
            let segment = Segment {
                flags: u32_at(header, 4),
                offset: u64_at(header, 8),
                vaddr: u64_at(header, 16),
                filesz: u64_at(header, 32),
                memsz: u64_at(header, 40),
            };
            match u32_at(header, 0) {
                LOAD if segment.memsz != 0 => segments.push(segment),
                DYNAMIC => dynamic = Some((segment.vaddr, segment.filesz)),
                EH_FRAME => eh_frame = Some(segment.vaddr),
                _ => {}
            }
        }
        let mut above = 0;
        for s in &segments {
            let inside = s.offset.checked_add(s.filesz).is_some_and(|end| end <= bytes.len() as u64);
            if !inside || s.filesz > s.memsz || s.vaddr.checked_add(s.memsz).is_none_or(|end| end > LARGEST) {
                fail!("PT_LOAD at {:#x} is not usable", s.vaddr);
            }
            if s.flags & (WRITE | EXECUTE) == WRITE | EXECUTE {
                fail!("PT_LOAD at {:#x} is writable and executable", s.vaddr);
            }
            if s.flags & EXECUTE != 0 && s.vaddr % 4 != 0 {
                fail!("PT_LOAD at {:#x} is executable and not aligned", s.vaddr);
            }
            if s.first_page() < above {
                fail!("PT_LOAD at {:#x} shares a 16 KiB page with the one before it", s.vaddr);
            }
            above = s.end_page();
        }
        let mapped = segments.iter().find(|s| s.offset == 0 && s.filesz >= headers_end);
        let Some(header_vaddr) = mapped.map(|s| s.vaddr) else { fail!("no PT_LOAD maps the program headers") };
        let Some(dynamic) = dynamic else { fail!("no PT_DYNAMIC") };
        let Some(eh_frame) = eh_frame else { fail!("no PT_GNU_EH_FRAME: the function ranges are not known") };
        let mut elf = Elf { bytes, segments, header_vaddr, pointers: Vec::new(), descriptors: Vec::new(), dynamic, eh_frame };
        (elf.pointers, elf.descriptors) = elf.relocations()?;
        Ok(elf)
    }

    /// The file's bytes of a segment.
    pub fn contents(&self, s: &Segment) -> &'a [u8] {
        &self.bytes[s.offset as usize..(s.offset + s.filesz) as usize]
    }

    /// The first page and the end of the last one.
    pub fn span(&self) -> (u64, u64) {
        (self.segments[0].first_page(), self.segments[self.segments.len() - 1].end_page())
    }

    fn at(&self, vaddr: u64, bytes: u64) -> Result<&'a [u8], Error> {
        let Some(s) = self.segments.iter().find(|s| s.holds(vaddr, bytes, s.filesz)) else {
            fail!("{bytes} bytes at {vaddr:#x} are not in the file")
        };
        let from = (vaddr - s.vaddr) as usize;
        Ok(&self.contents(s)[from..from + bytes as usize])
    }

    /// Checks that the loader can do every relocation and that all are in writable segments. Returns the addresses of
    /// the image they store, and the places of TLS descriptors.
    fn relocations(&self) -> Result<(Vec<u64>, Vec<u64>), Error> {
        let (mut rela, mut jump, mut symbols, mut entry, mut hash) = ((0, 0), (0, 0), 0, 24, false);
        let table = self.at(self.dynamic.0, self.dynamic.1)?;
        for item in table.chunks_exact(16) {
            let value = u64_at(item, 8);
            match u64_at(item, 0) {
                0 => break,
                7 => rela.0 = value,
                8 => rela.1 = value,
                9 => entry = value,
                6 => symbols = value,
                23 => jump.0 = value,
                2 => jump.1 = value,
                4 | 0x6fff_fef5 => hash = true,
                20 if value != 7 => fail!("PLT relocations are not RELA"),
                22 => fail!("text relocations"),
                30 if value & 4 != 0 => fail!("text relocations"),
                17 | 36 => fail!("REL or RELR relocations"),
                _ => {}
            }
        }
        if entry != 24 {
            fail!("RELA entries of {entry} bytes");
        }
        if !hash {
            fail!("no symbol hash table: the number of dynamic symbols is not known");
        }
        let (mut pointers, mut descriptors) = (Vec::new(), Vec::new());
        for (vaddr, bytes) in [rela, jump] {
            if bytes % 24 != 0 {
                fail!("a relocation table of {bytes} bytes");
            }
            if bytes == 0 {
                continue;
            }
            for item in self.at(vaddr, bytes)?.chunks_exact(24) {
                let (place, kind, symbol) = (u64_at(item, 0), u64_at(item, 8) as u32, u64_at(item, 8) >> 32);
                let addend = u64_at(item, 16);
                let size = match kind {
                    257 | 1025 | 1026 | 1027 => 8, // ABS64, GLOB_DAT, JUMP_SLOT, RELATIVE
                    1031 => 16,                    // TLSDESC
                    _ => fail!("relocation type {kind} at {place:#x}"),
                };
                if !self.segments.iter().any(|s| s.flags & WRITE != 0 && s.holds(place, size, s.memsz)) {
                    fail!("a relocation at {place:#x} is not in a writable segment");
                }
                if kind == 1027 {
                    pointers.push(addend);
                } else if kind == 1031 {
                    descriptors.push(place);
                } else {
                    let entry = self.at(symbols.checked_add(symbol * 24).unwrap_or(u64::MAX), 24)?;
                    if u16_at(entry, 6) != 0 {
                        pointers.push(u64_at(entry, 8).wrapping_add(addend)); // defined here
                    }
                }
            }
        }
        Ok((pointers, descriptors))
    }

    /// The function ranges .eh_frame describes, in order and disjoint. The section is read from its start: the search
    /// table of .eh_frame_hdr leaves out a function when a description of no bytes has the same address. The table
    /// says how far to read, and nothing it names may be missing. With them the landing pads, where an exception
    /// enters a function.
    pub fn functions(&self) -> Result<(Vec<Function>, Vec<u64>), Error> {
        let header = self.at(self.eh_frame, 4)?;
        if header[0] != 1 {
            fail!(".eh_frame_hdr version {}", header[0]);
        }
        let mut cursor = Cursor { elf: self, at: self.eh_frame + 4 };
        let mut at = cursor.pointer(header[1], self.eh_frame)?;
        let count = cursor.pointer(header[2], self.eh_frame)?;
        if count > self.eh_frame.max(1 << 32) {
            fail!(".eh_frame_hdr names {count} functions");
        }
        let mut named = Vec::new();
        for _ in 0..count {
            let start = cursor.pointer(header[3], self.eh_frame)?;
            named.push((cursor.pointer(header[3], self.eh_frame)?, start));
        }
        named.sort_unstable();
        let last = named.last().map_or(0, |&(entry, _)| entry);
        let (mut functions, mut landings, mut found, mut cie) = (Vec::new(), Vec::new(), 0, (0, None));
        loop {
            let length = match self.at(at, 8) {
                Ok(head) if u32_at(head, 0) != 0 => {
                    if u32_at(head, 4) == 0 {
                        at += 4 + u64::from(u32_at(head, 0)); // a CIE
                        continue;
                    }
                    u64::from(u32_at(head, 0))
                }
                _ if at > last => break,
                _ => fail!(".eh_frame ends at {at:#x}, before the function at {last:#x}"),
            };
            let (now, start, size, area) = match self.frame(at, cie) {
                Ok(frame) => frame,
                Err(_) if at > last => break, // past the end of a section without an end mark
                Err(error) => return Err(error),
            };
            cie = now;
            if let Ok(i) = named.binary_search_by_key(&at, |&(entry, _)| entry) {
                if named[i].1 != start {
                    fail!("the frame at {at:#x} is for {start:#x}, the table says {:#x}", named[i].1);
                }
                found += 1;
            }
            at += 4 + length;
            if size == 0 {
                continue;
            }
            let code = self.segments.iter().any(|s| s.flags & EXECUTE != 0 && s.holds(start, size, s.filesz));
            if !code || start % 4 != 0 || size % 4 != 0 {
                fail!("the function at {start:#x} ({size} bytes) is not code");
            }
            functions.push(Function { start, end: start + size });
            if let Some(area) = area {
                self.landing_pads(area, start, &mut landings)?;
            }
        }
        if found != named.len() {
            fail!("{} functions of .eh_frame_hdr are not in .eh_frame", named.len() - found);
        }
        functions.sort_unstable_by_key(|f| (f.start, f.end));
        functions.dedup_by_key(|f| (f.start, f.end)); // folded functions are described more than once
        if let Some(pair) = functions.windows(2).find(|pair| pair[1].start < pair[0].end) {
            fail!("the function at {:#x} begins inside the one before it", pair[1].start);
        }
        landings.sort_unstable();
        landings.dedup();
        for pad in &landings {
            // Behind the last instruction of a function is the compiler's place for what cannot happen.
            let next = functions.partition_point(|f| f.start <= *pad);
            if next == 0 || *pad > functions[next - 1].end || pad % 4 != 0 {
                fail!("the landing pad at {pad:#x} is in no function");
            }
        }
        Ok((functions, landings))
    }

    /// The landing pads of a language-specific data area (Itanium C++ ABI, .gcc_except_table). C has the same form.
    fn landing_pads(&self, area: u64, function: u64, out: &mut Vec<u64>) -> Result<(), Error> {
        let mut cursor = Cursor { elf: self, at: area };
        let base = match cursor.byte()? {
            OMITTED => function,
            encoding => cursor.pointer(encoding, 0)?,
        };
        if cursor.byte()? != OMITTED {
            cursor.uleb()?; // to the types
        }
        let encoding = cursor.byte()?;
        let number = |cursor: &mut Cursor| if encoding == 1 { cursor.uleb() } else { cursor.pointer(encoding & 0xf, 0) };
        let length = cursor.uleb()?;
        let end = cursor.at.checked_add(length).filter(|end| end - area <= LARGEST);
        let Some(end) = end else { fail!("a data area of {length} bytes at {area:#x}") };
        while cursor.at < end {
            number(&mut cursor)?;
            number(&mut cursor)?;
            let pad = number(&mut cursor)?;
            cursor.uleb()?; // what the handler is for
            if pad != 0 {
                out.push(base.wrapping_add(pad));
            }
        }
        Ok(())
    }

    /// An FDE: its CIE with the pointer encodings, the first address, the size and the language-specific data area.
    #[allow(clippy::type_complexity)]
    fn frame(&self, at: u64, known: (u64, Option<Encodings>)) -> Result<((u64, Option<Encodings>), u64, u64, Option<u64>), Error> {
        let head = self.at(at, 8)?;
        let (length, back) = (u32_at(head, 0), u32_at(head, 4) as u64);
        if length == 0 || length == u32::MAX || back == 0 || back > at + 4 {
            fail!("no frame description at {at:#x}");
        }
        let cie = at + 4 - back;
        let encodings = match known {
            (address, Some(encodings)) if address == cie => encodings,
            _ => self.encoding(cie)?,
        };
        let mut cursor = Cursor { elf: self, at: at + 8 };
        let begin = cursor.pointer(encodings.addresses, 0)?;
        let size = cursor.pointer(encodings.addresses & 0xf, 0)?;
        let mut area = None;
        if let Some(encoding) = encodings.area.filter(|encoding| *encoding != OMITTED) {
            cursor.uleb()?; // the length of the augmentation
            let place = cursor.at;
            // Zero means that there is none, before the base is added.
            if cursor.pointer(encoding & 0xf, 0)? != 0 {
                cursor.at = place;
                area = Some(cursor.pointer(encoding, 0)?);
            }
        }
        Ok(((cie, Some(encodings)), begin, size, area))
    }

    /// How the FDEs of this CIE write addresses.
    fn encoding(&self, cie: u64) -> Result<Encodings, Error> {
        let head = self.at(cie, 9)?;
        if u32_at(head, 4) != 0 || !matches!(head[8], 1 | 3) {
            fail!("no common frame description at {cie:#x}");
        }
        let mut cursor = Cursor { elf: self, at: cie + 9 };
        let mut letters = Vec::new();
        loop {
            match cursor.byte()? {
                0 => break,
                letter => letters.push(letter),
            }
        }
        cursor.uleb()?; // code alignment
        cursor.uleb()?; // data alignment, signed: the length is the same
        cursor.uleb()?; // return register, one byte in version 1 and below 128 here
        let mut out = Encodings { addresses: 0, area: None };
        if letters.first() != Some(&b'z') {
            return Ok(out);
        }
        cursor.uleb()?;
        for letter in &letters[1..] {
            match letter {
                b'R' => out.addresses = cursor.byte()?,
                b'L' => out.area = Some(cursor.byte()?),
                b'P' => {
                    let encoding = cursor.byte()?;
                    cursor.pointer(encoding & 0x7f, 0)?;
                }
                b'S' | b'B' | b'G' => {}
                _ => fail!("frame augmentation {:?} at {cie:#x}", String::from_utf8_lossy(&letters)),
            }
        }
        Ok(out)
    }
}

/// DW_EH_PE_omit
const OMITTED: u8 = 0xff;
/// DW_EH_PE encodings of a CIE: of the addresses of functions, of the pointer to the language-specific data area.
#[derive(Clone, Copy)]
struct Encodings {
    addresses: u8,
    area: Option<u8>,
}

struct Cursor<'e, 'a> {
    elf: &'e Elf<'a>,
    at: u64,
}
impl Cursor<'_, '_> {
    fn byte(&mut self) -> Result<u8, Error> {
        let byte = self.elf.at(self.at, 1)?[0];
        self.at += 1;
        Ok(byte)
    }
    fn uleb(&mut self) -> Result<u64, Error> {
        let (mut value, mut shift) = (0, 0);
        loop {
            let byte = self.byte()?;
            if shift < 64 {
                value |= u64::from(byte & 0x7f) << shift;
            }
            shift += 7;
            if byte & 0x80 == 0 {
                return Ok(value);
            }
        }
    }
    /// A DW_EH_PE pointer. `table` is the base of the relative ones of .eh_frame_hdr.
    fn pointer(&mut self, encoding: u8, table: u64) -> Result<u64, Error> {
        let place = self.at;
        let (bytes, signed) = match encoding & 0xf {
            0x0 | 0x4 | 0xc => (8, false),
            0x2 => (2, false),
            0x3 => (4, false),
            0xa => (2, true),
            0xb => (4, true),
            _ => fail!("pointer encoding {encoding:#x} at {place:#x}"),
        };
        let raw = self.elf.at(place, bytes)?;
        self.at += bytes;
        let mut value = raw.iter().rev().fold(0u64, |value, &byte| value << 8 | u64::from(byte));
        if signed {
            let unused = 64 - bytes as u32 * 8;
            value = ((value << unused) as i64 >> unused) as u64;
        }
        match encoding & 0xf0 {
            0x00 => Ok(value),
            0x10 => Ok(value.wrapping_add(place)),
            0x30 => Ok(value.wrapping_add(table)),
            _ => fail!("pointer encoding {encoding:#x} at {place:#x}"),
        }
    }
}
