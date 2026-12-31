// SPDX-License-Identifier: GPL-3.0-only
//! What functions of a library may assume about each other's registers. In each case x9 holds a value that is still
//! read, although it does not look like it at first, and x18 needs a register for a moment: it must not be x9.
use ready_elf_aot::isa;
use ready_elf_aot::virtualize::{translate, Error, Function, Output, Text};

const START: u64 = 0x10000;
/// STP x29, x30, [sp, #-16]! and the way back
const ENTER: u32 = 0xa9bf_7bfd;
const LEAVE: [u32; 2] = [0xa8c1_7bfd, 0xd65f_03c0];
/// MOV x9, #5; MOV x18, #7; STR x18, [x1]
const VALUES: [u32; 3] = [0xd280_00a9, 0xd280_00f2, 0xf900_0032];
/// ADD x0, x0, x9
const USE: u32 = 0x8b09_0000;

fn library(functions: &[&[u32]]) -> Result<Output, Error> {
    let bytes: Vec<u8> = functions.iter().flat_map(|f| f.iter()).flat_map(|word| word.to_le_bytes()).collect();
    let mut at = START;
    let ranges: Vec<Function> = functions
        .iter()
        .map(|f| {
            let start = at;
            at += 4 * f.len() as u64;
            Function { start, end: at }
        })
        .collect();
    translate(&Text::new().code(START, &bytes).pointers([]), &ranges, -0x10_0000)
}

/// Whether no instruction in its own place writes x9, and each sequence that does puts it back from below the stack
/// pointer at the end.
fn x9_is_left_alone(output: &Output) -> bool {
    let writes = |word: &u32| isa::decode(*word).is_some_and(|i| i.writes() & 1 << 9 != 0);
    let restores = |word: &u32| matches!(*word, 0xf85f_03e9 | 0xf85f_83e9); // LDUR x9, [sp, #-16] or [sp, #-8]
    let ends = |word: &u32| word >> 26 == 0b000101; // B
    !output.words.iter().any(|(_, word)| writes(word))
        && output.sequences.split(ends).all(|s| s.iter().rfind(|word| writes(word)).is_none_or(restores))
}

#[test]
fn a_register_that_nobody_reads_is_used() {
    let output = library(&[&[&VALUES[..], &[0xd65f_03c0]].concat()]).unwrap();
    assert!(!x9_is_left_alone(&output), "these cases show nothing any more");
}

/// A function jumps to a part of itself that was laid elsewhere, from two places. Only on one of them x9 has a value,
/// and w3 tells the part which it was.
#[test]
fn a_part_that_was_laid_elsewhere_reads_what_only_one_way_sets() {
    let function = [
        &[ENTER, 0xb400_00c0][..], // CBZ x0, over the next five
        &VALUES,
        &[0x5280_0023, 0x1400_0006],              // MOV w3, #1; B part
        &[0x9400_0003, 0x5280_0003, 0x1400_0003], // BL other; MOV w3, #0; B part
    ]
    .concat();
    let other = [0xd280_0029, 0xd65f_03c0]; // MOV x9, #1
    let part = [0x3400_0043, 0xf900_0049, LEAVE[0], LEAVE[1]]; // CBZ w3, over the next; STR x9, [x2]
    assert!(x9_is_left_alone(&library(&[&function, &other, &part]).unwrap()));
}

/// Two callers: one keeps x9 across the call, the other has nothing in it.
fn around_a_call(callee: &[&[u32]]) -> Result<Output, Error> {
    let caller = [&[ENTER][..], &VALUES, &[0x9400_0008, USE], &LEAVE].concat();
    let other = [ENTER, 0x9400_0003, LEAVE[0], LEAVE[1]];
    let mut functions = vec![&caller[..], &other];
    functions.extend(callee);
    library(&functions)
}

/// The caller knows that the function it calls does not touch x9. The function goes on in the middle of a part of it
/// that was laid elsewhere.
#[test]
fn a_function_with_parts_elsewhere_changes_only_what_it_writes() {
    let callee = [0xb400_0060, 0xd65f_03c0]; // CBZ x0, the second instruction of the part
    let part = [0x5280_0040, 0x5280_0020, 0xd65f_03c0];
    assert!(x9_is_left_alone(&around_a_call(&[&callee, &part]).unwrap()));
}

/// The same with a switch whose table cannot be read.
#[test]
fn a_function_with_an_unknown_switch_changes_only_what_it_writes() {
    // ADR x3, label; LDRB w4, [x5, w0, uxtw]; ADD x3, x3, w4, sxtb #2; BR x3
    let callee = [0x1000_0083, 0x3860_48a4, 0x8b24_8863, 0xd61f_0060, 0x5280_0020, 0xd65f_03c0];
    assert!(x9_is_left_alone(&around_a_call(&[&callee]).unwrap()));
}

/// A switch whose table cannot be read and whose entries count from the table itself: no address of a label exists, and
/// yet the jump stays in the function.
#[test]
fn a_switch_without_labels_is_no_jump_out_of_the_function() {
    // LDRSW x4, [x5, x0, lsl #2]; ADD x4, x5, x4; BR x4
    let function = [&VALUES[..], &[0xb8a0_78a4, 0x8b04_00a4, 0xd61f_0080, USE, LEAVE[1]]].concat();
    assert!(x9_is_left_alone(&library(&[&function]).unwrap()));
}

/// An exception enters between two instructions that would otherwise move together.
#[test]
fn a_landing_pad_is_not_moved_over() {
    let words = [VALUES[1], VALUES[2], 0xd65f_03c0];
    let bytes: Vec<u8> = words.iter().flat_map(|word| word.to_le_bytes()).collect();
    let text = Text::new().code(START, &bytes).pointers([]).landings([START + 4]);
    let output = translate(&text, &[Function { start: START, end: START + 12 }], -0x10_0000).unwrap();
    let branches = |(_, word): &(u64, u32)| word >> 26 == 0b000101;
    assert_eq!((output.words.len(), output.report.runs), (2, 2), "{output:x?}");
    assert!(output.words.iter().all(branches));
}

/// The function behind a TLS descriptor keeps every register but x0, which only the form of the call tells.
#[test]
fn a_tls_descriptor_called_in_another_way_is_refused() {
    // ADRP x0, this page; LDR x1, [x0, #0x800]; ADD x0, x0, #0x800; BLR x1
    let (adrp, load, add, call) = (0x9000_0000, 0xf944_0001, 0x9120_0000, 0xd63f_0020);
    let made = |words: &[u32]| {
        let words = [&[ENTER][..], words, &VALUES, &LEAVE].concat();
        let bytes: Vec<u8> = words.iter().flat_map(|word| word.to_le_bytes()).collect();
        let text = Text::new().code(START, &bytes).pointers([]).descriptors([START + 0x800]);
        translate(&text, &[Function { start: START, end: START + bytes.len() as u64 }], -0x10_0000)
    };
    assert!(made(&[adrp, load, add, call]).is_ok());
    let error = made(&[adrp, load, 0xd503_201f, add, call]).unwrap_err();
    assert!(error.why.contains("TLS descriptor"), "{error}");
}

/// The compiler knew that the second value of three cannot happen: its entry leads behind the function. The table goes on.
#[test]
fn a_table_does_not_end_at_what_cannot_happen() {
    // ADRP x5, the next page; ADR x3, case 0; LDRB w4, [x5, w0, uxtw]; ADD x3, x3, w4, uxtb #2; BR x3; RET; USE; RET
    let switch = [0xb000_0005, 0x1000_0083, 0x3860_48a4, 0x8b24_0863, 0xd61f_0060, LEAVE[1], USE, LEAVE[1]];
    let bytes: Vec<u8> = VALUES.iter().chain(&switch).flat_map(|word| word.to_le_bytes()).collect();
    let table = [0u8, 3, 1, 0xff];
    let text = Text::new().code(START, &bytes).data(START + 0x1000, &table).pointers([]);
    let output = translate(&text, &[Function { start: START, end: START + 44 }], -0x10_0000).unwrap();
    assert_eq!((output.report.tables, output.report.unknown_jumps), (1, 0));
    assert!(x9_is_left_alone(&output));
}
