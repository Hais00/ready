// SPDX-License-Identifier: GPL-3.0-only
//! Functions of random instructions, jumps and calls: `translate` must either prove its result or name what it
//! cannot do, and what it accepts must do the same in the emulator. READY_RANDOM_ROUNDS is the number of
//! libraries, 150 by default.
#[path = "support/emulator.rs"]
mod emulator;
use emulator::Emulation;
use ready_elf_aot::isa::{self, Flow};
use ready_elf_aot::virtualize::{translate, Function, Text};
use std::collections::HashMap;

struct Random(u64);

impl Random {
    fn next(&mut self, count: usize) -> usize {
        self.0 = emulator::mix(self.0, 7);
        (self.0 >> 20) as usize % count
    }
}

const START: u64 = 0x10000;

/// A library of `count` functions. x18 is a register like any other here, only a more frequent one.
fn library(random: &mut Random, classes: &[u32], count: usize) -> (Vec<u32>, Vec<Function>) {
    let lengths: Vec<usize> = (0..count).map(|_| 4 + random.next(60)).collect();
    let mut functions = Vec::new();
    let mut at = START;
    for length in &lengths {
        functions.push(Function {
            start: at,
            end: at + 4 * *length as u64,
        });
        at += 4 * *length as u64;
    }
    let mut words = Vec::new();
    for (index, length) in lengths.iter().enumerate() {
        let few = 6 + random.next(20) as u8;
        for place in 0..*length {
            let here = START + 4 * words.len() as u64;
            let near = |random: &mut Random| (random.next(*length) as i64 - place as i64) as u32;
            let register = |random: &mut Random| match random.next(4) {
                0 => 18,
                // A function that uses few registers leaves many without a value.
                _ => (random.next(few as usize) as u8 + index as u8) % 31,
            };
            words.push(if place + 1 == *length || random.next(24) == 0 {
                match random.next(5) {
                    0 => 0x1400_0000 | near(random) & 0x3ff_ffff,
                    1 => {
                        let target = functions[random.next(count)].start;
                        0x1400_0000 | (target.wrapping_sub(here) >> 2) as u32 & 0x3ff_ffff
                    }
                    _ => 0xd65f_03c0,
                }
            } else {
                match random.next(16) {
                    0 | 1 => {
                        let test = 0x3400_0000
                            | (random.next(4) as u32) << 24 & 0x100_0000
                            | (random.next(2) as u32) << 31;
                        test | (near(random) & 0x7_ffff) << 5 | u32::from(register(random))
                    }
                    2 => 0x5400_0000 | (near(random) & 0x7_ffff) << 5 | random.next(14) as u32,
                    3 => {
                        let target = functions[random.next(count)].start;
                        0x9400_0000 | (target.wrapping_sub(here) >> 2) as u32 & 0x3ff_ffff
                    }
                    4 if random.next(3) == 0 => 0xd63f_0000 | u32::from(register(random)) << 5,
                    _ => loop {
                        let bare = classes[random.next(classes.len())];
                        let instruction = isa::decode(bare).unwrap();
                        let mut used = 0u32;
                        let mut distinct = true;
                        let word = instruction
                            .operands()
                            .iter()
                            .filter(|o| o.number != 31)
                            .fold(bare, |word, o| {
                                let register = register(random);
                                distinct &= used & 1 << register == 0
                                    || (instruction.memory.is_none() && !o.write);
                                used |= 1 << register;
                                word | u32::from(register) << o.shift
                            });
                        if distinct && instruction.flow == Flow::Next {
                            break word;
                        }
                    },
                }
            });
        }
    }
    (words, functions)
}

#[test]
fn random_functions_keep_their_meaning() {
    let classes: Vec<u32> = include_str!("classes.txt")
        .lines()
        .filter(|line| !line.starts_with('#'))
        .flat_map(|line| line.split(' ').skip(3))
        .map(|word| u32::from_str_radix(word, 16).unwrap())
        // The stack pointer goes where the program wants it, but no program puts anything below it.
        .filter(|word| {
            let i = isa::decode(*word).unwrap();
            i.writes() & 1 << 31 == 0
                && !i
                    .memory
                    .is_some_and(|m| word >> m.base & 31 == 31 && word >> 21 & 7 == 0)
        })
        .collect();
    let rounds: usize = std::env::var("READY_RANDOM_ROUNDS")
        .ok()
        .and_then(|r| r.parse().ok())
        .unwrap_or(150);
    let (mut accepted, mut refused, mut events, mut instructions, mut runs) =
        (0, HashMap::new(), 0, 0, 0);
    for round in 0..rounds {
        let mut random = Random(round as u64 + 1);
        let (words, functions) = library(&mut random, &classes, 24);
        let bytes: Vec<u8> = words.iter().flat_map(|word| word.to_le_bytes()).collect();
        let text = Text::new().code(START, &bytes).pointers([]);
        let base = -0x10_0000;
        let output = match translate(&text, &functions, base) {
            Ok(output) => output,
            Err(error) => {
                if error.why.contains("not proven") {
                    let f = functions.iter().find(|f| f.end > error.vaddr).unwrap();
                    let words: Vec<_> = (f.start..f.end)
                        .step_by(4)
                        .map(|v| text.word(v).unwrap())
                        .collect();
                    panic!("round {round}: {error} in {:#x}: {words:08x?}", f.start);
                }
                *refused.entry(error.why).or_insert(0) += 1;
                continue;
            }
        };
        accepted += 1;
        instructions += output.report.virtual_instructions;
        runs += output.report.runs;
        let changed: HashMap<u64, u32> = output.words.iter().copied().collect();
        let constant = |_| None;
        let emulation = Emulation::new(&text, &functions, &constant);
        for f in &functions {
            let seen = emulation.compare(f, &changed, &output, base, 20);
            events += seen
                .unwrap_or_else(|error| panic!("round {round}: {error}"))
                .events;
        }
    }
    println!(
        "libraries={rounds} accepted={accepted} refused={refused:?} x18_instructions={instructions} runs={runs} events={events}"
    );
    assert!(accepted * 2 > rounds);
}
