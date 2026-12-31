// SPDX-License-Identifier: GPL-3.0-only
//! The little of an ELF file the tests need: segments and function ranges. Tests only; the tool has its own
//! reader.
use std::fs;

pub struct Segment {
    pub vaddr: u64,
    pub offset: usize,
    pub size: usize,
    pub executable: bool,
    pub writable: bool,
}

pub struct Elf {
    pub name: String,
    pub bytes: Vec<u8>,
    pub segments: Vec<Segment>,
    pub functions: Vec<(u64, u64)>,
    /// Addends of R_AARCH64_RELATIVE
    pub pointers: Vec<u64>,
    /// Where exceptions land
    pub landings: Vec<u64>,
}

fn number(bytes: &[u8], at: usize, count: usize) -> u64 {
    bytes[at..at + count]
        .iter()
        .rev()
        .fold(0, |value, byte| value << 8 | u64::from(*byte))
}

fn leb(bytes: &[u8], at: &mut usize) -> u64 {
    let (mut value, mut shift) = (0, 0);
    loop {
        let byte = bytes[*at];
        *at += 1;
        value |= u64::from(byte & 127) << shift;
        shift += 7;
        if byte & 128 == 0 {
            return value;
        }
    }
}

impl Elf {
    pub fn read(path: &str) -> Elf {
        let bytes = fs::read(path).unwrap_or_else(|error| panic!("{path}: {error}"));
        assert_eq!(&bytes[..6], b"\x7fELF\x02\x01", "{path}");
        let table = number(&bytes, 32, 8) as usize;
        let mut segments = Vec::new();
        let (mut frames, mut dynamic) = (None, None);
        for index in 0..number(&bytes, 56, 2) as usize {
            let at = table + index * 56;
            let (kind, flags) = (number(&bytes, at, 4), number(&bytes, at + 4, 4));
            let (offset, vaddr) = (number(&bytes, at + 8, 8), number(&bytes, at + 16, 8));
            let size = number(&bytes, at + 32, 8) as usize;
            if kind == 1 {
                segments.push(Segment {
                    vaddr,
                    offset: offset as usize,
                    size,
                    executable: flags & 1 != 0,
                    writable: flags & 2 != 0,
                });
            } else if kind == 2 {
                dynamic = Some(offset);
            } else if kind == 0x6474_e550 {
                frames = Some(vaddr);
            }
        }
        let name = path.rsplit('/').next().unwrap().to_string();
        let mut elf = Elf {
            name,
            bytes,
            segments,
            functions: Vec::new(),
            pointers: Vec::new(),
            landings: Vec::new(),
        };
        (elf.functions, elf.landings) = elf.frames(frames.expect("no .eh_frame_hdr"));
        elf.pointers = elf.relocations(dynamic.expect("no dynamic segment") as usize);
        elf
    }

    pub fn offset(&self, vaddr: u64) -> usize {
        let segment = self
            .segments
            .iter()
            .find(|s| vaddr >= s.vaddr && vaddr < s.vaddr + s.size as u64)
            .unwrap_or_else(|| panic!("{vaddr:#x} is not in the file"));
        segment.offset + (vaddr - segment.vaddr) as usize
    }

    pub fn data(&self, segment: &Segment) -> &[u8] {
        &self.bytes[segment.offset..segment.offset + segment.size]
    }

    pub fn word(&self, vaddr: u64) -> u32 {
        number(&self.bytes, self.offset(vaddr), 4) as u32
    }

    fn relocations(&self, dynamic: usize) -> Vec<u64> {
        let (mut table, mut size) = (0, 0);
        for at in (dynamic..).step_by(16) {
            let value = number(&self.bytes, at + 8, 8);
            match number(&self.bytes, at, 8) {
                0 => break,
                7 => table = value,
                8 => size = value as usize,
                35..=37 => panic!("packed relocations"),
                _ => {}
            }
        }
        let table = self.offset(table);
        (table..table + size)
            .step_by(24)
            .filter(|at| number(&self.bytes, at + 8, 8) == 1027)
            .map(|at| number(&self.bytes, at + 16, 8))
            .collect()
    }

    /// Every function range of .eh_frame. The search table is not enough: of several descriptions with the same
    /// start it keeps the first, which can be an empty one.
    fn frames(&self, header: u64) -> (Vec<(u64, u64)>, Vec<u64>) {
        let bytes = &self.bytes;
        let at = self.offset(header);
        assert_eq!(bytes[at..at + 4], [1, 0x1b, 3, 0x3b]);
        let mut vaddr =
            (header + 4).wrapping_add_signed(i64::from(number(bytes, at + 4, 4) as i32));
        let (mut out, mut landings) = (Vec::new(), Vec::new());
        loop {
            let at = self.offset(vaddr);
            let length = number(bytes, at, 4);
            if length == 0 {
                break;
            }
            let id = number(bytes, at + 4, 4) as usize;
            if id != 0 {
                let (encoding, table) = self.encoding(at + 4 - id);
                assert_eq!(
                    encoding & 0x70,
                    0x10,
                    "only addresses relative to their place"
                );
                let (start, width) = match encoding & 15 {
                    0xb => (i64::from(number(bytes, at + 8, 4) as i32), 4),
                    0 | 0xc => (number(bytes, at + 8, 8) as i64, 8),
                    _ => panic!("pointer encoding {encoding:#x}"),
                };
                let start = (vaddr + 8).wrapping_add_signed(start);
                let size = number(bytes, at + 8 + width, width);
                if size != 0 {
                    out.push((start, start + size));
                    let mut cursor = at + 8 + 2 * width;
                    if leb(bytes, &mut cursor) != 0 && table != 0xff {
                        let place = vaddr + (cursor - at) as u64;
                        self.landings(place, cursor, table, start, &mut landings);
                    }
                }
            }
            vaddr += 4 + length;
        }
        out.sort_unstable();
        out.dedup();
        landings.sort_unstable();
        landings.dedup();
        (out, landings)
    }

    /// Reads the call sites of a function's exception table.
    fn landings(&self, place: u64, cursor: usize, encoding: u8, start: u64, out: &mut Vec<u64>) {
        let bytes = &self.bytes;
        let table = match encoding {
            0x1b => match number(bytes, cursor, 4) as i32 {
                0 => return,
                offset => place.wrapping_add_signed(offset.into()),
            },
            0x1c => match number(bytes, cursor, 8) as i64 {
                0 => return,
                offset => place.wrapping_add_signed(offset),
            },
            _ => panic!("exception table encoding {encoding:#x}"),
        };
        let mut at = self.offset(table);
        assert_eq!(bytes[at], 0xff, "landing pads relative to another place");
        at += 1;
        let types = bytes[at];
        at += 1;
        if types != 0xff {
            leb(bytes, &mut at);
        }
        let encoding = bytes[at];
        at += 1;
        let size = leb(bytes, &mut at) as usize;
        let end = at + size;
        while at < end {
            let value = |at: &mut usize| match encoding {
                1 => leb(bytes, at),
                3 => {
                    *at += 4;
                    number(bytes, *at - 4, 4)
                }
                _ => panic!("call site encoding {encoding:#x}"),
            };
            let (_, _, landing) = (value(&mut at), value(&mut at), value(&mut at));
            leb(bytes, &mut at);
            if landing != 0 {
                out.push(start + landing);
            }
        }
    }

    /// The encodings of the CIE at a file offset for addresses (R) and for the exception table (L).
    fn encoding(&self, cie: usize) -> (u8, u8) {
        let (mut addresses, mut table) = (0, 0xff);
        let end = self.bytes[cie + 9..].iter().position(|b| *b == 0).unwrap();
        let augmentation = &self.bytes[cie + 9..cie + 9 + end];
        let mut cursor = cie + 9 + end + 1;
        for _ in 0..3 {
            leb(&self.bytes, &mut cursor);
        }
        if augmentation.first() == Some(&b'z') {
            leb(&self.bytes, &mut cursor);
            for letter in &augmentation[1..] {
                match letter {
                    b'R' => {
                        addresses = self.bytes[cursor];
                        cursor += 1;
                    }
                    b'L' => {
                        table = self.bytes[cursor];
                        cursor += 1;
                    }
                    b'P' => {
                        cursor += 1 + if matches!(self.bytes[cursor] & 15, 0 | 4 | 12) {
                            8
                        } else {
                            4
                        }
                    }
                    _ => {}
                }
            }
        }
        (addresses, table)
    }
}

/// The driver libraries under `linux` that the route uses.
pub fn drivers(linux: &str) -> Vec<String> {
    const VERSION: &str = "so.620.85.02";
    let nvidia = |name: &str| format!("{linux}/nvidia/lib/{name}.{VERSION}");
    let mut out = vec![
        format!("{linux}/amd/libvulkan_radeon.so"),
        format!("{linux}/nvidia/lib/libdrm.so.2"),
    ];
    for name in [
        "libEGL_nvidia",
        "libnvidia-allocator",
        "libnvidia-cfg",
        "libnvidia-eglcore",
        "libnvidia-encode",
        "libnvidia-glsi",
        "libnvidia-glvkspirv",
        "libnvidia-ml",
        "libnvidia-opticalflow",
        "libnvidia-present",
        "libnvidia-rmapi-tegra",
        "libnvidia-rtcore",
        "libnvidia-tls",
        "libnvcuextend",
        "libnvidia-gpucomp",
    ] {
        out.push(nvidia(name));
    }
    out
}
