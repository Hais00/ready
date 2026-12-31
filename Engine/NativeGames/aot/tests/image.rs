// SPDX-License-Identifier: GPL-3.0-only
//! The dylib of a small ELF made here: loaded by dyld, accepted by codesign, checked by `verify`, kept by the cache.
use ready_elf_aot::{cache, image, sha256};
use std::ffi::{c_char, c_int, c_void, CStr, CString};
use std::fs;
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::{Duration, Instant};

const TEXT: u64 = 0x1_0000;
const DATA: u64 = 0x2_0040;
const MRS_TPIDR_X0: u32 = 0xd53b_d040;
const MRS_CTR_X3: u32 = 0xd53b_0023;
const RET: u32 = 0xd65f_03c0;

fn put(out: &mut Vec<u8>, at: u64, bytes: &[u8]) {
    let end = at as usize + bytes.len();
    if out.len() < end {
        out.resize(end, 0);
    }
    out[at as usize..end].copy_from_slice(bytes);
}
fn words(words: &[u32]) -> Vec<u8> {
    words.iter().flat_map(|word| word.to_le_bytes()).collect()
}
fn longs(longs: &[u64]) -> Vec<u8> {
    longs.iter().flat_map(|long| long.to_le_bytes()).collect()
}

/// What a test changes in the ELF.
#[derive(Clone)]
struct Shape {
    answer: u32,
    writable_code: bool,
    relocation: (u64, u64),
    text_vaddr: u64,
    function_size: u32,
    dynamic_extra: (u64, u64),
}
impl Default for Shape {
    fn default() -> Self {
        Shape {
            answer: 42,
            writable_code: false,
            relocation: (DATA + 8, 1027),
            text_vaddr: TEXT,
            function_size: 12,
            dynamic_extra: (0x6fff_fef5, 0x700),
        }
    }
}

/// Three PT_LOADs: headers and tables, code, data with 64 KiB of zeroes after it. Three functions: the answer, the
/// thread pointer, the cache geometry. The file is packed, the addresses are 64 KiB apart.
fn elf(shape: &Shape) -> Vec<u8> {
    let mut out = Vec::new();
    let text_at = 0x1000 + (shape.text_vaddr & 0xfff);
    let data_at = 0x2040;
    let code = [
        [0x5280_0000 | shape.answer << 5, RET, RET],
        [MRS_TPIDR_X0, RET, RET],
        [MRS_CTR_X3, 0xaa03_03e0, RET], // mov x0, x3
    ];
    put(&mut out, 0, b"\x7fELF\x02\x01\x01");
    put(&mut out, 16, &[3, 0, 183, 0, 1, 0, 0, 0]);
    put(&mut out, 32, &longs(&[64]));
    put(&mut out, 54, &[56, 0, 5, 0]);
    let mut header = |i: u64, kind: u32, flags: u32, rest: [u64; 6]| {
        put(&mut out, 64 + i * 56, &words(&[kind, flags]));
        put(&mut out, 72 + i * 56, &longs(&rest));
    };
    header(0, 1, 4, [0, 0, 0, 0x800, 0x800, 0x1_0000]);
    header(1, 1, if shape.writable_code { 7 } else { 5 }, [text_at, shape.text_vaddr, 0, 40, 40, 0x1_0000]);
    header(2, 1, 6, [data_at, DATA, 0, 0x200, 0x1_0200, 0x1_0000]);
    header(3, 2, 6, [data_at + 0x100, DATA + 0x100, 0, 0x60, 0x60, 8]);
    header(4, 0x6474_e550, 4, [0x400, 0x400, 0, 44, 44, 4]);
    // .eh_frame_hdr: pc-relative frame, absolute count, table relative to the header.
    put(&mut out, 0x400, &[1, 0x1b, 0x03, 0x3b]);
    put(&mut out, 0x404, &words(&[0x500 - 0x404, 3]));
    // A CIE "zR" with pc-relative 32-bit addresses, then a description for each function.
    put(&mut out, 0x500, &words(&[16, 0]));
    put(&mut out, 0x508, b"\x01zR\0\x04\x78\x1e\x01\x1b\x0c\x1f\0");
    for (i, code) in code.iter().enumerate() {
        let (at, start) = (0x514 + i as u64 * 20, shape.text_vaddr + i as u64 * 12);
        put(&mut out, at, &words(&[16, at as u32 + 4 - 0x500]));
        put(&mut out, at + 8, &words(&[(start as i64 - at as i64 - 8) as u32, shape.function_size, 0]));
        // As a linker writes it for a function of no bytes at the address of another: the table names only one.
        let named = if i == 1 { 0x514 + 60 } else { at };
        put(&mut out, 0x40c + i as u64 * 8, &words(&[(start as i64 - 0x400) as u32, named as u32 - 0x400]));
        put(&mut out, text_at + i as u64 * 12, &words(code));
    }
    let empty = 0x514 + 60;
    put(&mut out, empty, &words(&[16, empty as u32 + 4 - 0x500, (shape.text_vaddr as i64 + 12 - empty as i64 - 8) as u32, 0, 0]));
    put(&mut out, text_at + 36, &words(&[RET]));
    put(&mut out, 0x600, &longs(&[shape.relocation.0, shape.relocation.1, 0x10]));
    put(&mut out, data_at, b"the data of the library");
    let dynamic = [7, 0x600, 8, 24, 9, 24, shape.dynamic_extra.0, shape.dynamic_extra.1, 0, 0];
    put(&mut out, data_at + 0x100, &longs(&dynamic));
    put(&mut out, data_at + 0x1ff, &[0x99]);
    out
}

struct Scratch(PathBuf);
impl Scratch {
    fn new(name: &str) -> Self {
        let path = std::env::temp_dir().join(format!("ready-elf-aot-{name}-{}", std::process::id()));
        _ = fs::remove_dir_all(&path);
        fs::create_dir_all(&path).unwrap();
        Scratch(path)
    }
    fn elf(&self, name: &str, shape: &Shape) -> PathBuf {
        let path = self.0.join(name);
        fs::write(&path, elf(shape)).unwrap();
        path
    }
    fn cache(&self) -> PathBuf {
        self.0.join("cache")
    }
}
impl Drop for Scratch {
    fn drop(&mut self) {
        _ = fs::remove_dir_all(&self.0);
    }
}
/// The dylibs a manifest names, in its order.
fn dylibs(manifest: &Path) -> Vec<PathBuf> {
    let text = fs::read_to_string(manifest).unwrap();
    let mut lines = text.lines();
    assert_eq!(lines.next(), Some("ready-elf-aot 1"));
    lines.map(|line| line.split('\t').nth(2).unwrap().into()).collect()
}
fn count(directory: &Path, end: &str) -> usize {
    fs::read_dir(directory).unwrap().flatten().filter(|entry| entry.file_name().to_string_lossy().ends_with(end)).count()
}

extern "C" {
    fn dlopen(path: *const c_char, mode: c_int) -> *mut c_void;
    fn dlsym(handle: *mut c_void, name: *const c_char) -> *mut c_void;
    fn dlerror() -> *const c_char;
}
#[repr(C)]
struct AotImage {
    magic: u32,
    version: u32,
    x18_key: u32,
    flags: u32,
    elf_sha256: [u8; 32],
    image_base: i64,
    image_span: u64,
    ehdr_vaddr: u64,
    sequences: i64,
    sequences_size: u64,
    patched: u32,
    tpidr: u32,
}

#[test]
fn dyld_maps_the_image_and_its_code_runs() {
    let scratch = Scratch::new("load");
    let source = scratch.elf("a.so", &Shape::default());
    let dylib = &dylibs(&cache::prepare(&scratch.cache(), &[source.clone()]).unwrap())[0];
    let signed = Command::new("/usr/bin/codesign").args(["--verify", "--strict", "--verbose=4"]).arg(dylib).output().unwrap();
    assert!(signed.status.success(), "{}", String::from_utf8_lossy(&signed.stderr));
    // SAFETY: the dylib was made here; its functions take nothing and return a number.
    unsafe {
        let handle = dlopen(CString::new(dylib.to_str().unwrap()).unwrap().as_ptr(), 2);
        assert!(!handle.is_null(), "{}", CStr::from_ptr(dlerror()).to_string_lossy());
        let image = dlsym(handle, c"ready_aot_image".as_ptr()) as *const AotImage;
        let m = &*image;
        assert_eq!((m.magic, m.version, m.x18_key, m.flags), (0x544f_4152, 1, 508, 0));
        assert_eq!(m.elf_sha256, sha256::digest(&fs::read(&source).unwrap()));
        assert_eq!((m.image_span, m.ehdr_vaddr, m.patched, m.tpidr, m.sequences_size), (0x3_4000, 0, 1, 1, 12));
        let base = image.cast::<u8>().offset(m.image_base as isize);
        assert_eq!(std::slice::from_raw_parts(base, 4), b"\x7fELF");
        assert_eq!(std::slice::from_raw_parts(base.add(DATA as usize), 23), b"the data of the library");
        assert_eq!(*base.add(DATA as usize + 0x1ff), 0x99);
        let zeroes = base.add(DATA as usize + 0x200).cast_mut();
        assert_eq!((*zeroes, *zeroes.add(0xffff)), (0, 0));
        *zeroes.add(0xffff) = 7; // writable
        let function = |i: usize| std::mem::transmute::<*const u8, extern "C" fn() -> u64>(base.add(TEXT as usize + i * 12));
        assert_eq!(function(0)(), 42);
        let thread: u64;
        std::arch::asm!("mrs {}, tpidrro_el0", out(reg) thread);
        assert_eq!(function(1)(), thread);
        assert_eq!(function(2)(), 0x8444_c004);
    }
}

#[test]
fn verify_finds_any_other_difference() {
    let source = elf(&Shape::default());
    let digest = sha256::digest(&source);
    let good = image::build(&source, &digest, 1).unwrap().dylib;
    assert!(good == image::build(&source, &digest, 3).unwrap().dylib, "the same bytes every time");
    let proof = image::verify(&source, &good, 2).unwrap();
    assert_eq!((proof.words, proof.branches, proof.thread_pointers), (2, 1, 1));
    for at in (0..good.len()).step_by(997) {
        let mut bad = good.clone();
        bad[at] ^= 1;
        assert!(image::verify(&source, &bad, 1).is_err(), "{at:#x}");
    }
    assert!(image::verify(&source, &good[..good.len() - 1], 1).is_err());
    assert!(image::verify(&elf(&Shape { answer: 43, ..Shape::default() }), &good, 1).is_err());
}

#[test]
fn the_words_are_judged_without_the_translation() {
    let source = elf(&Shape::default());
    let good = image::build(&source, &sha256::digest(&source), 1).unwrap().dylib;
    let reader = ready_elf_aot::macho::Reader::parse(&good, image::SYMBOL).unwrap();
    let offset = |name: &str| reader.segments.iter().find(|s| s.name == name).unwrap().offset as usize;
    let branch = u32::from_le_bytes(good[offset("__ELF1") + 24..][..4].try_into().unwrap());
    assert_eq!(branch >> 26, 5);
    // (where, the word, what it says). Every page is signed again, so that only the word is wrong.
    let cases = [
        (offset("__ELF0") + 0x700, 1, "data at"),
        (offset("__ELF1"), 0xd503_201f, "is not allowed"),
        (offset("__ELF1") + 12, MRS_TPIDR_X0 | 0x21, "is not allowed"),
        (offset("__ELF1") + 12, MRS_TPIDR_X0, "still names"),
        (offset("__ELF1") + 24, branch | 0x8000_0000, "is not allowed"), // BL
        (offset("__ELF1") + 24, branch - 1, "is not allowed"),           // before the sequences
        (offset("__ELF1") + 4, branch + 5, "is not allowed"), // where no sequence begins
        (offset("__ELF1") + 40, 1, "bytes around"),
        (offset("__ELF2") + 0x40, 1, "data at"),
        (offset("__ELF2"), 1, "bytes around"),
    ];
    for (at, word, reason) in cases {
        let mut bad = good.clone();
        bad[at..at + 4].copy_from_slice(&word.to_le_bytes());
        let error = image::differences(&source, &resign(&bad), 1).err().map(|e| e.0).unwrap_or_default();
        assert!(error.contains(reason), "{at:#x} {reason}: {error}");
        assert!(image::differences(&source, &bad, 1).is_err_and(|e| e.0.contains("a page does not have the hash")));
    }
    assert_eq!(image::differences(&source, &resign(&good), 1).unwrap().words, 2);
}

/// The same file with the hashes of its pages computed again.
fn resign(dylib: &[u8]) -> Vec<u8> {
    let at = (0..dylib.len() - 8).step_by(16).rev().find(|&at| dylib[at..at + 4] == [0xfa, 0xde, 0x0c, 0xc0]).unwrap();
    let directory = at + 36;
    let hashes = directory + u32::from_be_bytes(dylib[directory + 16..][..4].try_into().unwrap()) as usize;
    let mut out = dylib.to_vec();
    let pages = sha256::pages(&dylib[..at], 4096, 1);
    out[hashes..hashes + pages.len()].copy_from_slice(&pages);
    out
}

#[test]
fn a_damaged_elf_is_an_error_or_a_module_never_a_panic() {
    let source = elf(&Shape::default());
    let mut state = 0x2545_f491_4f6c_dd1du64;
    let mut next = |below: usize| {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        (state % below as u64) as usize
    };
    for _ in 0..6000 {
        let mut bad = source.clone();
        for _ in 0..1 + next(3) {
            // Mostly in the headers and the tables.
            let at = if next(4) == 0 { next(bad.len()) } else { next(0x640) };
            bad[at] = [0, 0xff, 0x7f, 0x80, next(256) as u8][next(5)];
        }
        if let Ok(built) = image::build(&bad, &sha256::digest(&bad), 1) {
            image::differences(&bad, &built.dylib, 1).unwrap();
        }
    }
}

#[test]
fn an_elf_the_loader_could_not_use_is_refused() {
    let cases: [(&str, Shape); 7] = [
        ("writable and executable", Shape { writable_code: true, ..Shape::default() }),
        ("not in a writable segment", Shape { relocation: (TEXT, 1027), ..Shape::default() }),
        ("relocation type 1029", Shape { relocation: (DATA, 1029), ..Shape::default() }),
        ("shares a 16 KiB page", Shape { text_vaddr: 0x400, ..Shape::default() }),
        ("is not code", Shape { function_size: 0x1_0000, ..Shape::default() }),
        ("begins inside", Shape { function_size: 16, ..Shape::default() }),
        ("text relocations", Shape { dynamic_extra: (22, 0), ..Shape::default() }),
    ];
    for (reason, shape) in cases {
        let source = elf(&shape);
        let error = image::build(&source, &sha256::digest(&source), 1).err().map(|e| e.0).unwrap_or_default();
        assert!(error.contains(reason), "{reason}: {error}");
    }
    // Any cut of a good one ends in an error, never in a panic.
    let source = elf(&Shape::default());
    for length in 0..source.len() - 1 {
        assert!(image::build(&source[..length], &[0; 32], 1).is_err(), "{length}");
    }
}

#[test]
fn the_cache_does_the_work_once() {
    let scratch = Scratch::new("cache");
    let sources = [scratch.elf("a.so", &Shape::default()), scratch.elf("b.so", &Shape { answer: 7, ..Shape::default() })];
    let manifest = cache::prepare(&scratch.cache(), &sources).unwrap();
    let made = dylibs(&manifest);
    let stamps: Vec<_> = made.iter().map(|path| fs::metadata(path).unwrap().modified().unwrap()).collect();
    let again = (0..5).map(|_| {
        let started = Instant::now();
        assert_eq!(cache::prepare(&scratch.cache(), &sources).unwrap(), manifest);
        started.elapsed()
    });
    assert!(again.min().unwrap() < Duration::from_millis(50));
    assert_eq!(made.iter().map(|path| fs::metadata(path).unwrap().modified().unwrap()).collect::<Vec<_>>(), stamps);
    // The same module twice is one line; another order is another manifest over the same dylibs.
    let other = cache::prepare(&scratch.cache(), &[sources[1].clone(), sources[0].clone(), sources[1].clone()]).unwrap();
    assert_ne!(other, manifest);
    assert_eq!(dylibs(&other), [made[1].clone(), made[0].clone()]);

    // A new library in the same place takes the old one's.
    fs::write(&sources[0], elf(&Shape { answer: 9, ..Shape::default() })).unwrap();
    let after = dylibs(&cache::prepare(&scratch.cache(), &sources).unwrap());
    assert!(after[0] != made[0] && !made[0].exists() && after[1] == made[1]);
    assert!(!manifest.exists(), "it names a dylib that is gone");
    assert_eq!(count(&scratch.cache(), ".dylib"), 2);

    // A dylib that is damaged, and one that is gone, are made again.
    let whole = fs::read(&after[1]).unwrap();
    let mut damaged = whole.clone();
    damaged[0x8000] ^= 1;
    fs::write(&after[1], damaged).unwrap();
    fs::remove_file(&after[0]).unwrap();
    assert_eq!(dylibs(&cache::prepare(&scratch.cache(), &sources).unwrap()), after);
    assert!(fs::read(&after[1]).unwrap() == whole && after[0].exists());

    // One that cannot be translated is an error that names it; the others are still kept.
    let bad = scratch.elf("bad.so", &Shape { writable_code: true, ..Shape::default() });
    let error = cache::prepare(&scratch.cache(), &[sources[0].clone(), bad]).unwrap_err().0;
    assert!(error.contains("bad.so"), "{error}");
}

#[test]
fn a_cache_that_others_can_write_is_refused() {
    let scratch = Scratch::new("others");
    let library = scratch.elf("a.so", &Shape::default());
    fs::create_dir(scratch.cache()).unwrap();
    for (mode, good) in [(0o777, false), (0o770, false), (0o755, true)] {
        fs::set_permissions(scratch.cache(), fs::Permissions::from_mode(mode)).unwrap();
        assert_eq!(cache::prepare(&scratch.cache(), std::slice::from_ref(&library)).is_ok(), good, "{mode:o}");
    }
}

#[test]
fn programs_at_the_same_time_agree() {
    let scratch = Scratch::new("race");
    let sources: Vec<_> = (0..6).map(|i| scratch.elf(&format!("{i}.so"), &Shape { answer: i, ..Shape::default() })).collect();
    let children: Vec<_> = (0..6)
        .map(|_| {
            let mut command = Command::new(env!("CARGO_BIN_EXE_ready-elf-aot"));
            command.arg("prepare").arg("--cache").arg(scratch.cache()).args(&sources);
            command.stdout(std::process::Stdio::piped()).stderr(std::process::Stdio::null()).spawn().unwrap()
        })
        .collect();
    let answers: Vec<_> = children.into_iter().map(|child| child.wait_with_output().unwrap()).collect();
    assert!(answers.iter().all(|a| a.status.success() && a.stdout == answers[0].stdout));
    let manifest = PathBuf::from(String::from_utf8(answers[0].stdout.clone()).unwrap().trim());
    for (source, dylib) in sources.iter().zip(dylibs(&manifest)) {
        image::verify(&fs::read(source).unwrap(), &fs::read(dylib).unwrap(), 1).unwrap();
    }
    assert_eq!(fs::read_dir(scratch.cache()).unwrap().flatten().filter(|e| e.file_name().to_string_lossy().starts_with(".new-")).count(), 0);
}
