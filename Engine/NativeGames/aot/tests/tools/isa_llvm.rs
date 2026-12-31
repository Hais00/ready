// SPDX-License-Identifier: GPL-3.0-only
//! Compares `isa::decode` with LLVM's instruction tables: names, reads, writes, flags, memory, control flow.
//! Run by tests/tools/isa_llvm.sh, which links LLVM.
//!   isa_llvm files LINUX      every function of every driver library
//!   isa_llvm space            every opcode with chosen register numbers
//!   isa_llvm classes LINUX    the instructions that name x18, as classes: tests/classes.txt
#[path = "../support/elf.rs"]
#[allow(dead_code)]
mod elf;
#[path = "../../src/isa.rs"]
#[allow(dead_code)]
mod isa;
use std::collections::BTreeMap;
use std::ffi::{c_char, CStr, CString};
use std::sync::Mutex;

#[repr(C)]
struct Description {
    reads: u32,
    writes: u32,
    fields: [[u8; 33]; 2],
    reads_flags: u8,
    writes_flags: u8,
    load: u8,
    store: u8,
    branch: u8,
    group: u8,
    opcode: u32,
}

enum State {}
extern "C" {
    fn llvm_open(features: *const c_char) -> *mut State;
    fn llvm_describe(state: *mut State, word: u32, out: *mut Description) -> i32;
    fn llvm_opcode(state: *mut State, opcode: u32) -> *const c_char;
}

/// Times met and one example.
type Met = (u64, u32);

#[derive(Default)]
struct Count {
    words: u64,
    registers: u64,
    both_unknown: u64,
    different: BTreeMap<String, Met>,
    unknown_here: BTreeMap<String, Met>,
    unknown_there: BTreeMap<String, Met>,
    classes: BTreeMap<u32, u64>,
}

struct Checker(*mut State);

fn met(map: &mut BTreeMap<String, Met>, key: String, word: u32) {
    map.entry(key).or_insert((0, word)).0 += 1;
}

impl Checker {
    fn new() -> Self {
        let features = CString::new("+all").unwrap();
        Checker(unsafe { llvm_open(features.as_ptr()) })
    }

    fn name(&self, opcode: u32) -> String {
        unsafe { CStr::from_ptr(llvm_opcode(self.0, opcode)) }
            .to_string_lossy()
            .into_owned()
    }

    fn check(&self, word: u32, count: &mut Count) {
        count.words += 1;
        let mut there = std::mem::MaybeUninit::<Description>::zeroed();
        let status = unsafe { llvm_describe(self.0, word, there.as_mut_ptr()) };
        let mut there = unsafe { there.assume_init() };
        let (here, there) = match (isa::decode(word), status) {
            (None, 0) => return count.both_unknown += 1,
            (None, _) => return met(&mut count.unknown_here, self.name(there.opcode), word),
            (Some(_), 0) => {
                return met(
                    &mut count.unknown_there,
                    format!("{:#010x}", word >> 21 << 21),
                    word,
                )
            }
            (Some(here), _) => (here, &mut there),
        };
        *count.classes.entry(there.opcode).or_default() += 1;
        let mut fields = [[0u8; 33]; 2];
        for operand in here.operands() {
            let number = if operand.number == 31 && !operand.sp {
                32
            } else {
                operand.number
            };
            fields[usize::from(operand.wide)][usize::from(number)] += 1;
            count.registers += 1;
        }
        // LLVM lets calls and exception returns use SP, which no field says.
        let trap = here.flow == isa::Flow::Trap;
        let call = trap || matches!(here.flow, isa::Flow::Call(_) | isa::Flow::IndirectCall);
        let sp = if call { !(1 << 31) } else { !0 };
        // An immediate post-index of a structure is written as the zero register.
        if matches!(
            here.memory,
            Some(isa::Memory {
                address: isa::Address::Post(_),
                ..
            })
        ) && word >> 24 & 0xbe == 0x0c
        {
            there.fields[1][32] = 0;
        }
        // LLVM's table has these as reading a register that they write, or as touching flags or memory in general.
        let system = word >> 23 == 0xd5 << 1;
        if system && word >> 19 & 7 == 5 {
            (there.reads, there.writes) = (there.writes, there.reads);
        }
        let mut what = String::new();
        if here.reads() & sp != there.reads & sp && !trap {
            what += &format!(" reads {:#x} not {:#x}", here.reads(), there.reads);
        }
        if here.writes() != there.writes {
            what += &format!(" writes {:#x} not {:#x}", here.writes(), there.writes);
        }
        // LDR and STR of ZA name W12 to W15 with two bits.
        let array = word >> 22 == 0b1110000100;
        if fields != there.fields && !here.group && !system && !array {
            what += " fields";
        }
        if (here.reads_flags, here.writes_flags)
            != (there.reads_flags != 0, there.writes_flags != 0)
            && !system
        {
            what += " flags";
        }
        let (load, store) = here.memory.map_or((false, false), |m| (m.load, m.store));
        let elsewhere =
            system || here.exclusive || matches!(here.relative, Some(isa::Relative::Literal(_)));
        if there.load != 0 && !load && !elsewhere {
            what += " load";
        }
        if there.store != 0 && !store && !elsewhere {
            what += " store";
        }
        if there.branch != u8::from(here.is_branch()) && !trap {
            what += " flow";
        }
        if !what.is_empty() {
            met(&mut count.different, self.name(there.opcode) + &what, word);
        }
    }
}

fn merge(into: &Mutex<Count>, from: Count) {
    let mut into = into.lock().unwrap();
    let into = &mut *into;
    into.words += from.words;
    into.registers += from.registers;
    into.both_unknown += from.both_unknown;
    for (source, target) in [
        (from.different, &mut into.different),
        (from.unknown_here, &mut into.unknown_here),
        (from.unknown_there, &mut into.unknown_there),
    ] {
        for (key, value) in source {
            target.entry(key).or_insert((0, value.1)).0 += value.0;
        }
    }
    for (key, value) in from.classes {
        *into.classes.entry(key).or_default() += value;
    }
}

fn report(title: &str, count: Count) -> bool {
    let sum = |map: &BTreeMap<String, Met>| map.values().map(|v| v.0).sum::<u64>();
    println!(
        "{title}: words={} register_fields={} classes={} different={} unknown_here={} unknown_to_llvm={} both_unknown={}",
        count.words,
        count.registers,
        count.classes.len(),
        sum(&count.different),
        sum(&count.unknown_here),
        sum(&count.unknown_there),
        count.both_unknown
    );
    if std::env::var_os("VERBOSE").is_some() {
        for (title, map) in [
            ("different", &count.different),
            ("unknown here", &count.unknown_here),
            ("unknown to LLVM", &count.unknown_there),
        ] {
            for (key, (times, word)) in map {
                println!("  {title} {key}: {times}, {word:08x}");
            }
        }
    }
    count.different.is_empty()
}

/// Runs `work` for 0..count on a few threads, each with its own LLVM state.
fn spread(count: usize, total: &Mutex<Count>, work: impl Fn(usize, &Checker, &mut Count) + Sync) {
    let next = std::sync::atomic::AtomicUsize::new(0);
    std::thread::scope(|scope| {
        for _ in 0..4 {
            scope.spawn(|| {
                let checker = Checker::new();
                let mut own = Count::default();
                loop {
                    let index = next.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                    if index >= count {
                        break;
                    }
                    work(index, &checker, &mut own);
                }
                merge(total, own);
            });
        }
    });
}

/// Prints for each LLVM opcode and each choice of fields that name x18 how often it occurs, and a few words with
/// different immediates. The register fields are cleared; only encodings are left, no code.
fn classes(linux: &str) {
    const SAMPLES: usize = 6;
    let checker = Checker::new();
    let mut classes: BTreeMap<(String, u32), (u64, BTreeMap<u32, ()>)> = BTreeMap::new();
    for path in elf::drivers(linux) {
        let elf = elf::Elf::read(&path);
        for (start, end) in &elf.functions {
            for vaddr in (*start..*end).step_by(4) {
                let word = elf.word(vaddr);
                let Some(instruction) = isa::decode(word).filter(|i| i.names(18)) else {
                    continue;
                };
                let mut there = std::mem::MaybeUninit::<Description>::zeroed();
                assert!(unsafe { llvm_describe(checker.0, word, there.as_mut_ptr()) } != 0);
                let name = checker.name(unsafe { there.assume_init() }.opcode);
                let (mut fields, mut bare) = (0, word);
                for operand in instruction.operands() {
                    if operand.number == 18 {
                        fields |= 1 << operand.shift;
                    }
                    // SP and the zero register stay: they belong to the form.
                    if operand.number != 31 {
                        bare &= !(31 << operand.shift);
                    }
                }
                let class = classes.entry((name, fields)).or_default();
                class.0 += 1;
                // Words far apart rather than the first ones met
                class.1.insert(bare.wrapping_mul(0x9e37_79b1), ());
                if class.1.len() > SAMPLES {
                    class.1.pop_last();
                }
            }
        }
    }
    println!("# opcode, fields that name x18, occurrences, words with the register fields cleared");
    for ((name, fields), (count, words)) in classes {
        // The inverse of the factor above
        let words: Vec<String> = words
            .keys()
            .map(|w| format!("{:08x}", w.wrapping_mul(0x0e8b_2f51)))
            .collect();
        println!("{name} {fields:x} {count} {}", words.join(" "));
    }
}

fn main() {
    let arguments: Vec<String> = std::env::args().skip(1).collect();
    let total = Mutex::new(Count::default());
    let good = match arguments.first().map(String::as_str) {
        Some("files") => {
            for path in elf::drivers(&arguments[1]) {
                let elf = elf::Elf::read(&path);
                let words: u64 = elf
                    .functions
                    .iter()
                    .map(|(start, end)| (end - start) / 4)
                    .sum();
                println!(
                    "{}: functions={} words={words}",
                    elf.name,
                    elf.functions.len()
                );
                spread(elf.functions.len(), &total, |index, checker, count| {
                    let (start, end) = elf.functions[index];
                    for vaddr in (start..end).step_by(4) {
                        checker.check(elf.word(vaddr), count);
                    }
                });
            }
            let total = total.into_inner().unwrap();
            let known = total.unknown_here.is_empty() && total.unknown_there.is_empty();
            report("files", total) && known
        }
        Some("space") => {
            // Bits 31:21 and 15:10 in full; the register fields from the numbers that matter, each in turn in full.
            const NUMBERS: [u32; 6] = [0, 1, 18, 24, 30, 31];
            spread(1 << 11, &total, |high, checker, count| {
                for middle in 0..64 {
                    let mut check = |rm: u32, rn: u32, rd: u32| {
                        checker.check(
                            (high as u32) << 21 | rm << 16 | middle << 10 | rn << 5 | rd,
                            count,
                        );
                    };
                    for a in NUMBERS {
                        for b in NUMBERS {
                            for c in 0..32 {
                                check(c, a, b);
                                check(a, c, b);
                                check(a, b, c);
                            }
                        }
                    }
                }
            });
            report("space", total.into_inner().unwrap())
        }
        Some("classes") => {
            classes(&arguments[1]);
            true
        }
        _ => panic!("files LINUX | space | classes LINUX"),
    };
    std::process::exit(i32::from(!good));
}
