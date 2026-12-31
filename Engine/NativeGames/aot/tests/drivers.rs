// SPDX-License-Identifier: GPL-3.0-only
//! Translates the driver libraries of an installation and checks the result in three ways that do not depend on
//! `translate`: every jump, whole functions in an emulator, and broken translations, which must be refused.
//!
//! The libraries are not in the repository. READY_LINUX_LIBRARIES names the engine's `linux` directory:
//!   READY_LINUX_LIBRARIES=.../Engine/linux cargo test --release --test drivers -- --ignored --nocapture
//! READY_LINUX_LIBRARY keeps only the files with that text in their names, READY_EMULATOR_SEEDS is how many
//! starting states each function gets.
#[path = "support/elf.rs"]
#[allow(dead_code)]
mod elf;
#[path = "support/emulator.rs"]
mod emulator;
use emulator::{Emulation, Seen};
use ready_elf_aot::elf::Elf;
use ready_elf_aot::isa::{self, Flow};
use ready_elf_aot::virtualize::{translate, verify, Function, Output, Text};
use std::collections::HashMap;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Mutex;
use std::time::Instant;

fn libraries() -> Vec<elf::Elf> {
    let linux = std::env::var("READY_LINUX_LIBRARIES").expect("READY_LINUX_LIBRARIES");
    let only = std::env::var("READY_LINUX_LIBRARY").unwrap_or_default();
    elf::drivers(&linux)
        .iter()
        .filter(|path| path.contains(&only))
        .map(|path| elf::Elf::read(path))
        .collect()
}

fn text(elf: &elf::Elf) -> Text<'_> {
    let mut text = Text::new();
    for segment in &elf.segments {
        if segment.executable {
            text = text.code(segment.vaddr, elf.data(segment));
        } else if !segment.writable {
            text = text.data(segment.vaddr, elf.data(segment));
        }
    }
    text.pointers(elf.pointers.iter().copied())
}

fn functions(elf: &elf::Elf) -> Vec<Function> {
    elf.functions
        .iter()
        .map(|(start, end)| Function {
            start: *start,
            end: *end,
        })
        .collect()
}

/// Eight bytes that the library never changes.
fn constant(elf: &elf::Elf, address: u64) -> Option<u64> {
    let end = address.checked_add(8)?;
    let segment = elf
        .segments
        .iter()
        .find(|s| address >= s.vaddr && end <= s.vaddr + s.size as u64)?;
    let at = (address - segment.vaddr) as usize;
    (!segment.writable)
        .then(|| u64::from_le_bytes(elf.data(segment)[at..at + 8].try_into().unwrap()))
}

/// Runs `work` for 0..count on four threads.
fn spread(count: usize, work: impl Fn(usize) + Sync) {
    let next = AtomicUsize::new(0);
    std::thread::scope(|scope| {
        for _ in 0..4 {
            scope.spawn(|| loop {
                let index = next.fetch_add(1, Ordering::Relaxed);
                if index >= count {
                    break;
                }
                work(index);
            });
        }
    });
}

/// Where the sequences go in the library: whole 64 KiB before the image.
fn place(output: &Output) -> i64 {
    -((output.sequences.len() as i64 * 4 + 0xffff) & !0xffff) - 0x10000
}

#[test]
#[ignore = "needs READY_LINUX_LIBRARIES"]
fn every_library_is_translated_and_every_jump_arrives() {
    let mut sum = [0u64; 12];
    for elf in libraries() {
        let (text, functions) = (text(&elf), functions(&elf));
        let now = Instant::now();
        // The first pass tells how much room the sequences need.
        let first = translate(&text, &functions, -0x100_0000)
            .unwrap_or_else(|e| panic!("{}: {e}", elf.name));
        let time = now.elapsed();
        let base = place(&first);
        let output = translate(&text, &functions, base).unwrap();
        assert_eq!(
            output,
            translate(&text, &functions, base).unwrap(),
            "not the same twice"
        );
        assert_eq!(first.sequences.len(), output.sequences.len());
        let end = base + 4 * output.sequences.len() as i64;
        let function = |vaddr: i64| {
            let index = functions.partition_point(|f| f.start as i64 <= vaddr);
            index > 0 && vaddr < functions[index - 1].end as i64
        };
        let (mut jumps, mut farthest, mut names) = (0, 0i64, 0);
        for (vaddr, word) in &output.words {
            let old = text.word(*vaddr).unwrap();
            let new = isa::decode(*word).unwrap();
            assert!(!new.names(18) && isa::system_register(*word) != isa::TPIDR_EL0);
            names += u32::from(isa::decode(old).unwrap().names(18));
            if let (Flow::Jump(offset) | Flow::Call(offset), true) = (new.flow, old >> 26 & 31 != 5)
            {
                let target = *vaddr as i64 + offset;
                assert!(target >= base && target < end);
                (jumps, farthest) = (jumps + 1, farthest.max(offset.abs()));
            }
        }
        for (index, word) in output.sequences.iter().enumerate() {
            let here = base + 4 * index as i64;
            let new = isa::decode(*word).unwrap();
            assert!(!new.names(18));
            if let Flow::Jump(offset) = new.flow {
                assert!(
                    function(here + offset),
                    "{:#x} -> {:#x}",
                    here,
                    here + offset
                );
                (jumps, farthest) = (jumps + 1, farthest.max(offset.abs()));
            }
        }
        // Nothing names x18 any more, and no other word has changed.
        let mut left = 0;
        for f in &functions {
            left += (f.start..f.end)
                .step_by(4)
                .filter(|v| isa::decode(text.word(*v).unwrap()).unwrap().names(18))
                .count();
        }
        assert_eq!(left, names as usize);
        let r = output.report;
        println!(
            "{}: {:?} functions={} instructions={} x18={}/{} in_place={} runs={} moved={} sequence_words={} dead={} spilled={} \
             loads={} stores={} tpidr={} tables={} unknown_jumps={} jumps={jumps} farthest={:.1}MiB",
            elf.name,
            time,
            r.functions,
            r.instructions,
            r.virtual_functions,
            r.virtual_instructions,
            r.renamed,
            r.runs,
            r.moved,
            r.sequence_words,
            r.dead,
            r.spilled,
            r.loads,
            r.stores,
            r.thread_reads,
            r.tables,
            r.unknown_jumps,
            farthest as f64 / 1048576.0
        );
        let parts = [
            r.instructions,
            r.functions.into(),
            r.virtual_functions.into(),
            r.virtual_instructions.into(),
            r.renamed.into(),
            r.moved_virtual.into(),
            r.runs.into(),
            r.moved.into(),
            r.sequence_words.into(),
            r.dead.into(),
            r.spilled.into(),
            r.thread_reads.into(),
        ];
        sum.iter_mut()
            .zip(parts)
            .for_each(|(sum, part)| *sum += part);
    }
    let [instructions, functions, users, uses, in_place, with_runs, runs, moved, words, dead, spilled, tpidr] =
        sum;
    let per_run = |count: u64| count as f64 / runs.max(1) as f64;
    println!(
        "all: functions={functions} instructions={instructions} x18={users}/{uses} in_place={in_place} in_runs={with_runs} \
         runs={runs} instructions_per_run={:.2} words_per_run={:.2} dead={dead} spilled={spilled} tpidr={tpidr}",
        per_run(moved),
        per_run(words)
    );
}

#[test]
#[ignore = "needs READY_LINUX_LIBRARIES"]
fn whole_functions_do_the_same_in_an_emulator() {
    let seeds: u64 = std::env::var("READY_EMULATOR_SEEDS")
        .ok()
        .and_then(|s| s.parse().ok())
        .unwrap_or(24);
    for elf in libraries() {
        let (text, functions) = (text(&elf), functions(&elf));
        let base = -0x100_0000;
        let output = translate(&text, &functions, base).unwrap();
        let changed: HashMap<u64, u32> = output.words.iter().copied().collect();
        let constant = |address| constant(&elf, address);
        let emulation = Emulation::new(&text, &functions, &constant);
        let names = |v: u64| isa::decode(text.word(v).unwrap()).unwrap().names(18);
        let chosen: Vec<&Function> = functions
            .iter()
            .filter(|f| (f.start..f.end).step_by(4).any(names))
            .collect();
        let total = Mutex::new(Seen::default());
        spread(chosen.len(), |index| {
            let seen = emulation
                .compare(chosen[index], &changed, &output, base, seeds)
                .unwrap_or_else(|error| panic!("{} {error}", elf.name));
            let mut total = total.lock().unwrap();
            total.runs += seen.runs;
            total.left += seen.left;
            total.events += seen.events;
            total.x18.extend(seen.x18);
            total.sequences.extend(seen.sequences);
        });
        let total = total.into_inner().unwrap();
        println!(
            "{}: functions={} runs={} left={} events={} x18_instructions={}/{} sequence_words={}/{}",
            elf.name,
            chosen.len(),
            total.runs,
            total.left,
            total.events,
            total.x18.len(),
            output.report.virtual_instructions,
            total.sequences.len(),
            output.sequences.len()
        );
    }
}

/// Exceptions enter functions where no jump leads. Nothing changes when `translate` is told where.
#[test]
#[ignore = "needs READY_LINUX_LIBRARIES"]
fn landing_pads_change_nothing() {
    for elf in libraries()
        .into_iter()
        .filter(|elf| !elf.landings.is_empty())
    {
        let (text, functions) = (text(&elf), functions(&elf));
        let (same, mut landings) = Elf::parse(&elf.bytes).unwrap().functions().unwrap();
        assert_eq!(same, functions, "{}", elf.name);
        landings.retain(|pad| same.iter().all(|f| f.end != *pad)); // the compiler's place for what cannot happen
        let known = elf.landings.iter().filter(|pad| same.iter().all(|f| f.end != **pad));
        assert!(known.eq(&landings), "{}", elf.name);
        let base = -0x100_0000;
        let without = translate(&text, &functions, base).unwrap();
        let with = translate(
            &text.landings(elf.landings.iter().copied()),
            &functions,
            base,
        )
        .unwrap();
        assert_eq!(
            (&with.words, &with.sequences),
            (&without.words, &without.sequences),
            "{}",
            elf.name
        );
        println!("{}: landing_pads={}", elf.name, elf.landings.len());
    }
}

#[test]
#[ignore = "needs READY_LINUX_LIBRARIES"]
fn a_broken_translation_is_refused() {
    for elf in libraries()
        .into_iter()
        .filter(|elf| elf.bytes.len() < 30 << 20)
    {
        let (text, functions) = (text(&elf), functions(&elf));
        let base = -0x100_0000;
        let good = translate(&text, &functions, base).unwrap();
        verify(&text, &functions, &good, base).unwrap();
        let constant = |address| constant(&elf, address);
        let emulation = Emulation::new(&text, &functions, &constant);
        let (mut tried, mut refused, mut noticed, mut kept) = (0, 0, 0, Vec::new());
        let mut random = 0x5218_u64;
        let mut next = |count: usize| {
            random = emulator::mix(random, 1);
            random as usize % count
        };
        if good.sequences.is_empty() {
            continue;
        }
        // Where each word of the sequences belongs
        let mut owners = vec![0; good.sequences.len()];
        let starts: Vec<(usize, u64)> = good
            .words
            .iter()
            .filter_map(|(vaddr, word)| match isa::decode(*word).unwrap().flow {
                Flow::Jump(offset) | Flow::Call(offset) => {
                    Some(((*vaddr as i64 + offset - base) / 4, *vaddr))
                }
                _ => None,
            })
            .filter(|(at, _)| (0..good.sequences.len() as i64).contains(at))
            .map(|(at, vaddr)| (at as usize, vaddr))
            .collect();
        starts
            .iter()
            .for_each(|(at, vaddr)| owners[*at..].fill(*vaddr));
        let started = Instant::now();
        while tried < 200 && started.elapsed().as_secs() < 3 {
            let mut bad = good.clone();
            let place;
            // Another register in one field, an instruction left out, or one that jumps elsewhere
            let what = match next(4) {
                0 => {
                    let at = next(bad.sequences.len());
                    bad.sequences[at] = 0xd503_201f;
                    place = owners[at];
                    format!("sequence {at} left out")
                }
                1 => {
                    let at = next(bad.sequences.len());
                    let word = bad.sequences[at];
                    let Some(operand) = isa::decode(word).unwrap().operands().first().copied()
                    else {
                        continue;
                    };
                    let other = (u32::from(operand.number) + 1 + next(28) as u32) % 31;
                    if other == 18 || operand.number == 31 {
                        continue;
                    }
                    bad.sequences[at] = word & !(31 << operand.shift) | other << operand.shift;
                    place = owners[at];
                    format!("sequence {at} with x{other} for x{}", operand.number)
                }
                2 => {
                    let at = next(bad.words.len());
                    let (vaddr, word) = bad.words[at];
                    let old = isa::decode(text.word(vaddr).unwrap()).unwrap();
                    let Some(operand) = old.operands().iter().find(|o| o.number == 18) else {
                        continue;
                    };
                    if !matches!(isa::decode(word).unwrap().flow, Flow::Next) {
                        continue;
                    }
                    let other = (word >> operand.shift & 31) + 1 + next(28) as u32;
                    let other = other % 31;
                    if other == 18 {
                        continue;
                    }
                    bad.words[at].1 = word & !(31 << operand.shift) | other << operand.shift;
                    place = vaddr;
                    format!("{vaddr:#x} with x{other}")
                }
                _ => {
                    let at = next(bad.words.len());
                    let (vaddr, word) = bad.words[at];
                    if !matches!(isa::decode(word).unwrap().flow, Flow::Jump(_)) {
                        continue;
                    }
                    bad.words[at].1 = word + 1;
                    place = vaddr;
                    format!("{vaddr:#x} one word further")
                }
            };
            tried += 1;
            let refusal = verify(&text, &functions, &bad, base).is_err();
            if refusal {
                refused += 1;
            } else {
                kept.push(what);
            }
            let f = functions.iter().find(|f| f.end > place).unwrap();
            let changed: HashMap<u64, u32> = bad.words.iter().copied().collect();
            let run = || emulation.compare(f, &changed, &bad, base, 24).is_err();
            let differs =
                std::panic::catch_unwind(std::panic::AssertUnwindSafe(run)).unwrap_or(true);
            noticed += usize::from(differs);
            // A few changes are harmless: another free register for a value that is not used.
            assert!(refusal || !differs, "accepted, but it differs: {kept:?}");
        }
        println!(
            "{}: broken={tried} refused={refused} noticed_by_emulator={noticed} accepted={kept:?}",
            elf.name
        );
    }
}
