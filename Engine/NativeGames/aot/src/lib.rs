// SPDX-License-Identifier: GPL-3.0-only
//! Ahead-of-time translation of Linux AArch64 shared objects to macOS dylibs (contracts C1 and C2).
pub mod cache;
mod calls;
mod check;
pub mod elf;
mod flow;
pub mod image;
pub mod isa;
pub mod macho;
pub mod manifest;
pub mod sha256;
pub mod sign;
pub mod virtualize;

/// Changes when the same ELF would give a different dylib. Part of the file name.
pub const TRANSLATION_VERSION: u32 = image::VERSION * 100 + virtualize::VERSION;
/// The pthread key that holds a thread's guest x18, at [TPIDRRO_EL0, #KEY * 8].
pub const X18_KEY: u32 = 508;
const _: () = assert!(X18_KEY * 8 == virtualize::SLOT);
