// SPDX-License-Identifier: GPL-3.0-only
//! The ad hoc signature of a dylib, as `codesign --sign -` lays it out: a code directory with SHA-256 of 4 KiB pages,
//! empty requirements and an empty signature.
use crate::sha256;

pub const PAGE: usize = 4096;
const DIRECTORY: usize = 88; // CodeDirectory, version 0x20400
const REQUIREMENTS: [u8; 12] = [0xfa, 0xde, 0x0c, 0x01, 0, 0, 0, 12, 0, 0, 0, 0];
const WRAPPER: [u8; 8] = [0xfa, 0xde, 0x0b, 0x01, 0, 0, 0, 8];
const SPECIAL: usize = 2; // Info.plist (none) and the requirements
const INDEX: usize = 12 + 3 * 8;

fn directory_size(code: usize, identifier: &str) -> usize {
    DIRECTORY + identifier.len() + 1 + (SPECIAL + code.div_ceil(PAGE)) * 32
}

/// The size of the signature of `code` bytes.
pub fn size(code: usize, identifier: &str) -> usize {
    INDEX + directory_size(code, identifier) + REQUIREMENTS.len() + WRAPPER.len()
}

/// Signs everything before the signature. `text` is the size of __TEXT, which begins the file.
pub fn signature(code: &[u8], identifier: &str, text: u64, threads: usize) -> Vec<u8> {
    let directory = directory_size(code.len(), identifier);
    let mut out = Vec::with_capacity(size(code.len(), identifier));
    let mut word = |value: usize| out.extend_from_slice(&(value as u32).to_be_bytes());
    word(0xfade_0cc0);
    word(size(code.len(), identifier));
    word(3);
    for (kind, offset) in [(0, INDEX), (2, INDEX + directory), (0x10000, INDEX + directory + REQUIREMENTS.len())] {
        word(kind);
        word(offset);
    }
    word(0xfade_0c02);
    word(directory);
    word(0x20400);
    word(2); // ad hoc
    word(DIRECTORY + identifier.len() + 1 + SPECIAL * 32); // where the hashes of the pages begin
    word(DIRECTORY);
    word(SPECIAL);
    word(code.len().div_ceil(PAGE));
    word(code.len());
    out.extend_from_slice(&[32, 2, 0, PAGE.trailing_zeros() as u8]); // hash size, SHA-256, platform, page size
    out.extend_from_slice(&[0; 24]); // spare, scatter, team, spare, 64-bit limit
    for value in [0u64, text, 0] {
        out.extend_from_slice(&value.to_be_bytes()); // executable segment: base, limit, flags
    }
    debug_assert_eq!(out.len(), INDEX + DIRECTORY);
    out.extend_from_slice(identifier.as_bytes());
    out.push(0);
    out.extend_from_slice(&sha256::digest(&REQUIREMENTS));
    out.extend_from_slice(&[0; 32]);
    out.extend_from_slice(&sha256::pages(code, PAGE, threads));
    out.extend_from_slice(&REQUIREMENTS);
    out.extend_from_slice(&WRAPPER);
    out
}
