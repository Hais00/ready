// SPDX-License-Identifier: GPL-3.0-only
//! Translates small functions that contain every class of instruction with x18 of the drivers (tests/classes.txt)
//! and runs them next to the originals, in which another register stands for x18. See tests/native.c.
//! READY_NATIVE_SECONDS is how long the run with threads and signals takes, 5 by default.
#![cfg(all(target_os = "macos", target_arch = "aarch64"))]
use ready_elf_aot::isa::{self, Address, Flow, Relative};
use ready_elf_aot::virtualize::{translate, Function, Text};
use std::fmt::Write;
use std::path::Path;
use std::process::Command;

#[derive(Clone, Copy, PartialEq)]
enum Kind {
    Random,
    Pointer,
    Index,
    Helper,
    Leave,
    ZeroOrNot,
}

/// Stands for x18 in the originals; neither it nor the harness's x26 is an operand.
const STAND_IN: u8 = 25;
const IMAGE: u64 = 0x10000;
/// Where the functions end: a jump out of the image
const LEAVE: u64 = IMAGE;
const FIRST: u64 = IMAGE + 0x40;

struct Random(u64);

impl Random {
    fn next(&mut self, count: usize) -> usize {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0.wrapping_mul(0x2545_f491_4f6c_dd1d) >> 33) as usize % count
    }

    fn register(&mut self, used: u32) -> u8 {
        loop {
            let register = self.next(31) as u8;
            if !matches!(register, 18 | STAND_IN | 26) && used & 1 << register == 0 {
                return register;
            }
        }
    }
}

struct Case {
    words: Vec<u32>,
    kinds: [Kind; 31],
    compared: u32,
    relative: u32,
    word: u32,
}

fn field(word: u32, shift: u8, register: u8) -> u32 {
    word & !(31 << shift) | u32::from(register) << shift
}

/// MOV (register), 64 bits
fn copy(to: u8, from: u8) -> u32 {
    0xaa00_03e0 | u32::from(from) << 16 | u32::from(to)
}

/// MOVZ, 64 bits
fn constant(to: u8, value: u32) -> u32 {
    0xd280_0000 | value << 5 | u32::from(to)
}

/// B from an instruction of a case, relative until the case has its place
const JUMP_AWAY: u32 = 0x1400_0000;

/// A class with registers: x18 where the class names it, different ones elsewhere.
fn instance(bare: u32, fields: u32, random: &mut Random) -> (u32, [Kind; 31]) {
    let instruction = isa::decode(bare).expect("a class that isa.rs does not know");
    let mut kinds = [Kind::Random; 31];
    let mut used = 0u32;
    let mut word = bare;
    for operand in instruction.operands() {
        let register = if fields & 1 << operand.shift != 0 {
            18
        } else if operand.number == 31 {
            continue;
        } else if instruction.memory.is_none() && used & !(1 << 18) != 0 && random.next(5) == 0 {
            // The same register twice
            (used & !(1 << 18)).trailing_zeros() as u8
        } else {
            random.register(used)
        };
        used |= 1 << register;
        word = field(word, operand.shift, register);
        if let Some(memory) = instruction.memory {
            if operand.shift == memory.base {
                kinds[usize::from(register)] = Kind::Pointer;
            } else if operand.shift == 16
                && matches!(
                    memory.address,
                    Address::Register { .. } | Address::PostRegister
                )
            {
                kinds[usize::from(register)] = Kind::Index;
            }
        }
    }
    (word, kinds)
}

/// The functions made from one class word.
fn cases(bare: u32, fields: u32, random: &mut Random, out: &mut Vec<Case>) {
    let instruction = isa::decode(bare).unwrap();
    let all = 0x7fff_ffff & !(1 << STAND_IN);
    match instruction.flow {
        Flow::Conditional(_) => {
            for bits in [0, random.next(8) as u32] {
                let (word, mut kinds) = instance(bare, fields, random);
                kinds[18] = Kind::ZeroOrNot;
                let narrow = word >> 25 & 1 != 0;
                let offset = if narrow {
                    word & !(0x3fff << 5) & !(7 << 19) | bits << 19
                } else {
                    word & !(0x7_ffff << 5)
                };
                let words = vec![
                    offset | 3 << 5,
                    constant(26, 1),
                    JUMP_AWAY,
                    constant(26, 2),
                    JUMP_AWAY,
                ];
                out.push(Case {
                    words,
                    kinds,
                    compared: all,
                    relative: 0,
                    word,
                });
            }
            return;
        }
        Flow::IndirectCall => {
            let (word, mut kinds) = instance(bare, fields, random);
            kinds[18] = Kind::Helper;
            // The return address is an address of the image, what the callee may change does not count.
            out.push(Case {
                words: vec![word, JUMP_AWAY],
                kinds,
                compared: all & !0x3_fe00 & !(1 << 18),
                relative: 1 << 30,
                word,
            });
            return;
        }
        Flow::IndirectJump => {
            let (word, mut kinds) = instance(bare, fields, random);
            kinds[18] = Kind::Leave;
            out.push(Case {
                words: vec![word],
                kinds,
                compared: all & !0x7_fe00,
                relative: 0,
                word,
            });
            return;
        }
        _ => {}
    }
    let relative = |word: u32| match isa::decode(word).unwrap().relative {
        Some(Relative::Adr(_) | Relative::Adrp(_)) => 1 << (word & 31),
        _ => 0,
    };
    // Every register has a value afterwards: the stand-ins are put aside.
    let (word, kinds) = instance(bare, fields, random);
    out.push(Case {
        words: vec![word, JUMP_AWAY],
        kinds,
        compared: all,
        relative: relative(word),
        word,
    });
    // One or two registers are free.
    for free in 1..3 {
        let (word, kinds) = instance(bare, fields, random);
        let named = isa::decode(word).map_or(0, |i| i.reads() | i.writes());
        let mut words = vec![word];
        let mut used = named;
        for _ in 0..free {
            let register = random.register(used);
            used |= 1 << register;
            words.push(constant(register, 7));
        }
        words.push(JUMP_AWAY);
        out.push(Case {
            words,
            kinds,
            compared: all,
            relative: relative(word),
            word,
        });
    }
    // The value of x18 is made and used here, and a register is free meanwhile: it changes in place.
    let (word, mut kinds) = instance(bare, fields, random);
    let named = isa::decode(word).map_or(0, |i| i.reads() | i.writes());
    let source = random.register(named);
    let target = random.register(named | 1 << source);
    let free = random.register(named | 1 << source | 1 << target);
    kinds[usize::from(source)] = kinds[18];
    let words = vec![
        copy(18, source),
        word,
        copy(target, 18),
        constant(free, 9),
        constant(18, 1),
        JUMP_AWAY,
    ];
    let moved = if relative(word) != 0 && word & 31 == 18 {
        1 << target
    } else {
        relative(word)
    };
    out.push(Case {
        words,
        kinds,
        compared: all,
        relative: moved,
        word,
    });
}

/// Several instructions of the classes in one block, with others between them.
fn runs(classes: &[(u32, u32)], random: &mut Random, out: &mut Vec<Case>) {
    // Without addresses in x18, so that any order makes sense. x27 and x28 point to memory and never change.
    let plain: Vec<(u32, u32)> = classes
        .iter()
        .copied()
        .filter(|(bare, fields)| {
            let i = isa::decode(*bare).unwrap();
            let simple = i.memory.is_none_or(|m| {
                matches!(m.address, Address::Offset(_))
                    && fields & 1 << m.base == 0
                    && *bare >> m.base & 31 != 31
            });
            i.flow == Flow::Next && i.relative.is_none() && simple && i.writes() & 1 << 31 == 0
        })
        .collect();
    for _ in 0..1500 {
        let mut words = Vec::new();
        let mut kinds = [Kind::Random; 31];
        (kinds[27], kinds[28]) = (Kind::Pointer, Kind::Pointer);
        for _ in 0..2 + random.next(6) {
            let (bare, fields) = plain[random.next(plain.len())];
            loop {
                let (mut word, _) = instance(bare, fields, random);
                if let Some(memory) = isa::decode(bare).unwrap().memory {
                    word = field(word, memory.base, 27 + random.next(2) as u8);
                }
                let instruction = isa::decode(word).unwrap();
                let loads = instruction
                    .operands()
                    .iter()
                    .filter(|o| o.write)
                    .fold(0, |mask, o| {
                        // The registers of a pair must differ.
                        if mask & 1 << o.number != 0 {
                            !0
                        } else {
                            mask | 1 << o.number
                        }
                    });
                if instruction.writes() & 3 << 27 == 0 && loads != !0 {
                    words.push(word);
                    break;
                }
            }
            for _ in 0..random.next(4) {
                // ADDS with registers of the pool
                let (a, b, c) = (
                    random.register(3 << 27),
                    random.register(0),
                    random.register(0),
                );
                words.push(0xab00_0000 | u32::from(c) << 16 | u32::from(b) << 5 | u32::from(a));
            }
        }
        for _ in 0..random.next(3) {
            words.push(constant(random.register(3 << 27), 5));
        }
        if random.next(3) == 0 {
            words.push(constant(18, 3));
        }
        words.push(JUMP_AWAY);
        let word = words[0];
        out.push(Case {
            words,
            kinds,
            compared: 0x7fff_ffff & !(1 << STAND_IN),
            relative: 0,
            word,
        });
    }
}

fn build(directory: &Path) -> std::path::PathBuf {
    let mut classes: Vec<(u32, u32)> = Vec::new();
    for line in include_str!("classes.txt")
        .lines()
        .filter(|line| !line.starts_with('#'))
    {
        let mut parts = line.split(' ').skip(1);
        let fields = u32::from_str_radix(parts.next().unwrap(), 16).unwrap();
        parts.next();
        classes.extend(parts.map(|word| (u32::from_str_radix(word, 16).unwrap(), fields)));
    }
    // Not in the drivers today: LDADD, SWP, CAS, STXR, LDP and STP with x18 as a changing base, MRS TPIDR_EL0, ADR
    for (word, fields) in [
        (0xf820_0000, 1 << 16),
        (0xf820_0000, 1),
        (0xf820_0000, 1 << 5),
        (0xb8e0_8000, 1),
        (0xc8a0_7c00, 1 << 16),
        (0xc8a0_7c00, 1),
        (0x8800_7c00, 1 << 16),
        (0xa9bf_0000, 1 << 5),
        (0xa8c1_0000, 1 << 5),
        (0xf840_8400, 1 << 5),
        (0xf800_8c00, 1 << 5),
        (0xd53b_d040, 1),
        (0x1000_0000, 1),
        (0x7000_0000, 1),
        (0x9bc0_7c00, 1 << 5 | 1),
        (0x5ac0_1000, 1),
        (0x1ac0_2000, 1 << 16),
        (0xfa40_0000, 1 << 5),
    ] {
        classes.push((word, fields));
    }
    let mut random = Random(0x5218);
    let mut all = Vec::new();
    for (bare, fields) in &classes {
        cases(*bare, *fields, &mut random, &mut all);
    }
    runs(&classes, &mut random, &mut all);
    // LDXR x18, [x27]; ADD x18, x18, x1; STXR w2, x18, [x27]; CBNZ w2, back
    let mut kinds = [Kind::Random; 31];
    kinds[27] = Kind::Pointer;
    let words = vec![
        0xc85f_7f72,
        0x8b01_0252,
        0xc802_7f72,
        0x35ff_ffa2,
        JUMP_AWAY,
    ];
    all.push(Case {
        words,
        kinds,
        compared: 0x7fff_ffff & !(1 << STAND_IN),
        relative: 0,
        word: 0xc85f_7f72,
    });

    // The image: the way out, then the functions
    let mut image = vec![0u32; ((FIRST - IMAGE) / 4) as usize];
    let mut functions = Vec::new();
    for case in &all {
        let start = IMAGE + 4 * image.len() as u64;
        for word in &case.words {
            let here = IMAGE + 4 * image.len() as u64;
            image.push(if *word == JUMP_AWAY {
                0x1400_0000 | (LEAVE.wrapping_sub(here) >> 2) as u32 & 0x3ff_ffff
            } else {
                *word
            });
        }
        functions.push(Function {
            start,
            end: IMAGE + 4 * image.len() as u64,
        });
    }
    let bytes: Vec<u8> = image.iter().flat_map(|word| word.to_le_bytes()).collect();
    let text = Text::new().code(IMAGE, &bytes).pointers([]);
    const SPACE: u64 = 0x80000;
    let output =
        translate(&text, &functions, IMAGE as i64 - SPACE as i64).unwrap_or_else(|error| {
            let case = functions.iter().position(|f| f.end > error.vaddr).unwrap();
            panic!("{error} in {:08x?}", all[case].words)
        });
    println!(
        "{} classes, {} functions, {:?}",
        classes.len(),
        functions.len(),
        output.report
    );
    assert!((output.sequences.len() as u64) < SPACE / 4);
    let mut translated = image.clone();
    for (vaddr, word) in &output.words {
        translated[((vaddr - IMAGE) / 4) as usize] = *word;
    }
    let original: Vec<u32> = image
        .iter()
        .map(|word| {
            let Some(instruction) = isa::decode(*word) else {
                return *word;
            };
            let word = instruction.rename(*word, 18, STAND_IN);
            let thread =
                isa::moves_system_register(word) && isa::system_register(word) == isa::TPIDR_EL0;
            if thread {
                word ^ (isa::TPIDR_EL0 ^ isa::TPIDRRO_EL0) << 5
            } else {
                word
            }
        })
        .collect();

    let mut source = String::from(".text\n");
    let mut emit = |label: &str, words: &[u32], leaves: bool| {
        writeln!(source, "{label}:").unwrap();
        if leaves {
            writeln!(source, "  b _leave").unwrap();
        }
        for part in words[usize::from(leaves)..].chunks(16) {
            let part: Vec<String> = part.iter().map(|word| format!("0x{word:x}")).collect();
            writeln!(source, "  .long {}", part.join(",")).unwrap();
        }
    };
    emit(
        ".p2align 14\n.globl _original_image\n_original_image",
        &original,
        true,
    );
    emit(".p2align 14\n_sequences", &output.sequences, false);
    let gap = SPACE - 4 * output.sequences.len() as u64;
    emit(
        &format!("  .space {gap}\n.globl _translated_image\n_translated_image"),
        &translated,
        true,
    );
    writeln!(
        source,
        ".section __TEXT,__const\n.p2align 3\n.globl _cases, _case_count"
    )
    .unwrap();
    writeln!(
        source,
        "_case_count: .long {}\n.p2align 3\n_cases:",
        all.len()
    )
    .unwrap();
    for (case, function) in all.iter().zip(&functions) {
        let from = output
            .words
            .partition_point(|(vaddr, _)| *vaddr < function.start);
        let runs = output.words[from..]
            .iter()
            .take_while(|(vaddr, _)| *vaddr < function.end)
            .any(|(vaddr, word)| *word >> 26 & 0x1f == 5 && text.word(*vaddr) != Some(*word));
        let kinds: Vec<String> = case
            .kinds
            .iter()
            .map(|kind| (*kind as u8).to_string())
            .collect();
        // x26 brought the harness here, except where the case writes it.
        let jumped = if case
            .words
            .iter()
            .any(|word| isa::decode(*word).is_some_and(|i| i.names(26)))
        {
            0
        } else {
            1 << 26
        };
        writeln!(
            source,
            "  .long {}, {}, {}\n  .byte {}, {}\n  .long {}",
            function.start - IMAGE,
            case.compared,
            case.relative | jumped,
            kinds.join(","),
            u8::from(runs),
            case.word
        )
        .unwrap();
    }
    let assembly = directory.join("cases.s");
    std::fs::write(&assembly, source).unwrap();
    let program = directory.join("native");
    let harness = Path::new(env!("CARGO_MANIFEST_DIR")).join("tests/native.c");
    let status = Command::new("cc")
        .args(["-O2", "-Wall", "-Wno-unused-function", "-Wno-format", "-o"])
        .arg(&program)
        .arg(harness)
        .arg(&assembly)
        .status()
        .expect("cc");
    assert!(status.success());
    program
}

#[test]
fn translated_functions_do_what_the_originals_do() {
    let program = build(Path::new(env!("CARGO_TARGET_TMPDIR")));
    assert!(Command::new(&program).status().unwrap().success());
    let seconds = std::env::var("READY_NATIVE_SECONDS").unwrap_or("5".into());
    assert!(Command::new(&program)
        .args(["threads", &seconds])
        .status()
        .unwrap()
        .success());
}
