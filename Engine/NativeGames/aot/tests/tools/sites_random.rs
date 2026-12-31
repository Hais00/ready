// SPDX-License-Identifier: GPL-3.0-only
//! Prints a Linux library of functions with random instructions, for sites_random.sh: sites_random SEED FUNCTIONS.
//! x18 is a register like any other, only a more frequent one. Functions jump to others and into the middle of them, as
//! the parts of a function do that were laid elsewhere, and call each other and another library.
#[path = "../../src/isa.rs"]
#[allow(dead_code)]
mod isa;
use isa::Flow;

struct Random(u64);

impl Random {
    fn next(&mut self, count: usize) -> usize {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 >> 20) as usize % count
    }
}

fn main() {
    let numbers: Vec<u64> = std::env::args().skip(1).map(|word| word.parse().expect("SEED FUNCTIONS")).collect();
    let [seed, count] = numbers[..] else { panic!("usage: sites_random SEED FUNCTIONS") };
    let count = count as usize;
    let mut random = Random(seed * 0x9e37_79b9 + 12345);
    let classes: Vec<u32> = include_str!("../classes.txt")
        .lines()
        .filter(|line| !line.starts_with('#'))
        .flat_map(|line| line.split(' ').skip(3))
        .map(|word| u32::from_str_radix(word, 16).unwrap())
        // The stack pointer stays, nothing is put below it, and nothing depends on where the code is.
        .filter(|word| {
            let i = isa::decode(*word).unwrap();
            let below = i.memory.is_some_and(|m| word >> m.base & 31 == 31 && word >> 21 & 7 == 0);
            i.writes() & 1 << 31 == 0 && i.relative.is_none() && !i.exclusive && !below
        })
        .collect();
    let lengths: Vec<usize> = (0..count).map(|_| 5 + random.next(50)).collect();
    println!(".text\n.p2align 4");
    for (f, length) in lengths.iter().enumerate() {
        println!(".type f{f}, @function\nf{f}:\n.cfi_startproc");
        // A function that uses few registers leaves many without a value.
        let few = 5 + random.next(14);
        let register = |random: &mut Random| match random.next(4) {
            0 => 18,
            _ => ((random.next(few) + f * 3) % 31) as u8,
        };
        let near = |random: &mut Random| format!(".L{f}_{}", random.next(*length));
        let away = |random: &mut Random| match random.next(count) {
            g if random.next(3) == 0 => format!(".L{g}_{}", random.next(lengths[g])),
            g => format!("f{g}"),
        };
        for place in 0..*length {
            println!(".L{f}_{place}:");
            if place + 1 == *length || random.next(24) == 0 {
                match random.next(8) {
                    0 => println!("b {}", near(&mut random)),
                    1 | 2 => println!("b {}", away(&mut random)),
                    3 => println!("ldr x17, [x0]\nbr x17"),
                    _ => println!("ret"),
                }
                continue;
            }
            match random.next(18) {
                0 | 1 => {
                    let test = ["cbz w", "cbnz w", "cbz x", "cbnz x"][random.next(4)];
                    let target = if random.next(6) == 0 { away(&mut random) } else { near(&mut random) };
                    println!("{test}{}, {target}", register(&mut random));
                }
                2 => println!("b.{} {}", ["eq", "ne", "lo", "hi", "lt"][random.next(5)], near(&mut random)),
                3 | 4 => println!("bl f{}", random.next(count)),
                5 if random.next(3) == 0 => println!("blr x{}", register(&mut random)),
                6 if random.next(4) == 0 => println!("bl outside"),
                _ => loop {
                    let bare = classes[random.next(classes.len())];
                    let instruction = isa::decode(bare).unwrap();
                    let (mut used, mut distinct) = (0u32, true);
                    let word = instruction.operands().iter().filter(|o| o.number != 31).fold(bare, |word, o| {
                        let register = register(&mut random);
                        distinct &= used & 1 << register == 0 || (instruction.memory.is_none() && !o.write);
                        used |= 1 << register;
                        word | u32::from(register) << o.shift
                    });
                    if distinct && instruction.flow == Flow::Next && isa::decode(word).is_some() {
                        println!(".inst {word:#010x}");
                        break;
                    }
                },
            }
        }
        println!(".cfi_endproc\n.size f{f}, .-f{f}");
    }
}
