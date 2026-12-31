// SPDX-License-Identifier: GPL-3.0-only
//! Compares `isa::decode` with the text of llvm-objdump for every instruction of the driver libraries: each
//! instruction must name the same registers the same number of times. Not a cargo test, the libraries are not
//! in the repository:
//!   rustc -O --edition 2021 tests/tools/isa_objdump.rs && ./isa_objdump OBJDUMP LINUX_DIRECTORY
#[path = "../support/elf.rs"]
#[allow(dead_code)]
mod elf;
#[path = "../../src/isa.rs"]
#[allow(dead_code)]
mod isa;
use std::collections::BTreeMap;
use std::io::{BufRead, BufReader};
use std::process::{Command, Stdio};
use std::sync::Mutex;

/// [64-bit][0-30, 31 SP, 32 ZR]
type Names = [[u8; 33]; 2];

/// The place of a register name in `Names`.
fn register(token: &[u8]) -> Option<(usize, usize)> {
    match token {
        b"sp" => return Some((1, 31)),
        b"wsp" => return Some((0, 31)),
        b"xzr" => return Some((1, 32)),
        b"wzr" => return Some((0, 32)),
        _ => {}
    }
    let wide = match token.first()? {
        b'x' => 1,
        b'w' => 0,
        _ => return None,
    };
    let digits = &token[1..];
    if digits.is_empty() || digits.len() > 2 || !digits.iter().all(u8::is_ascii_digit) {
        return None;
    }
    let number = digits
        .iter()
        .fold(0, |value, digit| value * 10 + usize::from(digit - b'0'));
    (number < 31).then_some((wide, number))
}

fn printed(text: &[u8]) -> Names {
    let mut names = [[0; 33]; 2];
    let text = text.split(|b| *b == b'<').next().unwrap();
    for token in text.split(|b| !b.is_ascii_alphanumeric() && *b != b'_') {
        if let Some((wide, number)) = register(token) {
            names[wide][number] += 1;
        }
    }
    names
}

fn decoded(word: u32) -> Option<Names> {
    let instruction = isa::decode(word)?;
    let mut names = [[0; 33]; 2];
    for operand in instruction.operands() {
        let number = if operand.number == 31 && !operand.sp {
            32
        } else {
            operand.number
        };
        names[usize::from(operand.wide)][usize::from(number)] += 1;
    }
    Some(names)
}

/// The names as llvm-objdump prints the few aliases that it keeps with "no-aliases".
fn spelled(name: &str, word: u32, mut names: Names) -> Names {
    match name {
        // The zero register of ORR (immediate) is left out.
        "mov" if word >> 23 & 0x3f == 0b100100 => (names[0][32], names[1][32]) = (0, 0),
        // The source of SBFM is printed with 32 bits.
        "sxtb" | "sxth" | "sxtw" if word >> 31 != 0 => {
            let source = if word >> 5 & 31 == 31 {
                32
            } else {
                (word >> 5 & 31) as usize
            };
            names[1][source] -= 1;
            names[0][source] += 1;
        }
        // The two bits that name W12 to W15
        "ldr" | "str" if word >> 22 == 0b1110000100 => {
            names[0][12 + (word >> 13 & 3) as usize] += 1
        }
        _ => {}
    }
    names
}

fn main() {
    let arguments: Vec<String> = std::env::args().skip(1).collect();
    let (objdump, linux) = (&arguments[0], &arguments[1]);
    let total = Mutex::new((0u64, 0u64, BTreeMap::<String, (u64, u32)>::new()));
    for path in elf::drivers(linux) {
        let elf = elf::Elf::read(&path);
        let words: u64 = elf
            .functions
            .iter()
            .map(|(start, end)| (end - start) / 4)
            .sum();
        let before = total.lock().unwrap().0;
        // Four parts with about the same number of words
        let mut parts = Vec::new();
        let (mut first, mut sum) = (0, 0);
        for (index, (start, end)) in elf.functions.iter().enumerate() {
            sum += (end - start) / 4;
            if sum * 4 >= words || index + 1 == elf.functions.len() {
                parts.push(&elf.functions[first..=index]);
                (first, sum) = (index + 1, 0);
            }
        }
        std::thread::scope(|scope| {
            for part in parts {
                let (path, total, elf) = (&path, &total, &elf);
                scope.spawn(move || {
                    let mut child = Command::new(objdump)
                        .args([
                            "-d",
                            "-z",
                            "-M",
                            "no-aliases",
                            "--mattr=+all",
                            "--no-print-imm-hex",
                        ])
                        .arg(format!("--start-address={}", part[0].0))
                        .arg(format!("--stop-address={}", part[part.len() - 1].1))
                        .arg(path)
                        .stdout(Stdio::piped())
                        .spawn()
                        .unwrap();
                    let mut lines = BufReader::with_capacity(1 << 20, child.stdout.take().unwrap());
                    let mut line = Vec::new();
                    let (mut count, mut named, mut different) = (0, 0, BTreeMap::new());
                    let mut functions = part.iter().peekable();
                    while lines.read_until(b'\n', &mut line).unwrap() != 0 {
                        // "  address: word     \tmnemonic\toperands"
                        let parsed = std::str::from_utf8(&line).ok().and_then(|text| {
                            let (address, rest) = text.trim_start().split_once(": ")?;
                            let address = u64::from_str_radix(address, 16).ok()?;
                            let rest = rest.trim_start();
                            let word = u32::from_str_radix(rest.get(..8)?, 16).ok()?;
                            Some((address, word, rest.get(8..)?))
                        });
                        if let Some((address, word, text)) = parsed {
                            while functions.peek().is_some_and(|f| address >= f.1) {
                                functions.next();
                            }
                            if functions.peek().is_some_and(|f| address >= f.0) {
                                assert_eq!(word, elf.word(address));
                                count += 1;
                                let there = printed(text.as_bytes());
                                named += there.iter().flatten().map(|n| u64::from(*n)).sum::<u64>();
                                let name = text.split_whitespace().next().unwrap_or("");
                                if decoded(word).map(|here| spelled(name, word, here))
                                    != Some(there)
                                {
                                    different.entry(name.to_string()).or_insert((0, word)).0 += 1;
                                }
                            }
                        }
                        line.clear();
                    }
                    assert!(child.wait().unwrap().success());
                    let mut total = total.lock().unwrap();
                    total.0 += count;
                    total.1 += named;
                    for (key, value) in different {
                        total.2.entry(key).or_insert((0, value.1)).0 += value.0;
                    }
                });
            }
        });
        let seen = total.lock().unwrap().0 - before;
        assert_eq!(seen, words, "{}: instructions printed", elf.name);
        println!(
            "{}: functions={} instructions={words}",
            elf.name,
            elf.functions.len()
        );
    }
    let total = total.into_inner().unwrap();
    let different: u64 = total.2.values().map(|v| v.0).sum();
    println!(
        "objdump: instructions={} registers_named={} different={different}",
        total.0, total.1
    );
    for (name, (count, word)) in &total.2 {
        println!("  {name}: {count}, {word:08x}");
    }
    std::process::exit(i32::from(different != 0));
}
