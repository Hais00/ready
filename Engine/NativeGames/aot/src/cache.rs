// SPDX-License-Identifier: GPL-3.0-only
//! The directory of translated modules. An index tells which files are unchanged without reading them.
use crate::elf::Error;
use crate::image;
use crate::macho::Reader;
use crate::manifest::{self, Line};
use crate::sha256::{self, Digest};
use std::collections::BTreeMap;
use std::fs::{self, File, OpenOptions};
use std::io::Write;
use std::os::unix::fs::{DirBuilderExt, MetadataExt, OpenOptionsExt};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Mutex;
use std::time::Instant;

const INDEX: &str = "index.txt";
const INDEX_FIRST: &str = "ready-elf-aot index 1";
const TEMPORARY: &str = ".new-";
/// Files are translated side by side and their pages hashed side by side; the machine has other work too.
const THREADS: usize = 4;

fn with<T>(path: &Path, result: std::io::Result<T>) -> Result<T, Error> {
    result.map_err(|e| Error(format!("{}: {e}", path.display())))
}

/// What tells that a file is the one seen before: size, times, inode.
#[derive(Clone, PartialEq, Debug)]
struct Stamp(String);
impl Stamp {
    fn of(path: &Path) -> std::io::Result<Stamp> {
        let m = fs::metadata(path)?;
        Ok(Stamp(format!("{} {}.{:09} {}.{:09} {}", m.size(), m.mtime(), m.mtime_nsec(), m.ctime(), m.ctime_nsec(), m.ino())))
    }
}

struct Entry {
    elf: Stamp,
    digest: String,
    dylib: Stamp,
}
type Index = BTreeMap<String, Entry>;

fn read_index(path: &Path) -> Index {
    let mut index = Index::new();
    let text = fs::read_to_string(path).unwrap_or_default();
    let mut lines = text.lines();
    if lines.next() != Some(INDEX_FIRST) {
        return index;
    }
    for line in lines {
        if let [elf, stamp, digest, dylib] = line.split('\t').collect::<Vec<_>>()[..] {
            let entry = Entry { elf: Stamp(stamp.into()), digest: digest.into(), dylib: Stamp(dylib.into()) };
            index.insert(elf.into(), entry);
        }
    }
    index
}

/// Written under another name and renamed: a reader sees all of it or the one before.
fn publish(path: &Path, bytes: &[u8], sync: bool) -> Result<(), Error> {
    let name = path.file_name().unwrap().to_string_lossy();
    let temporary = path.with_file_name(format!("{TEMPORARY}{}-{name}", std::process::id()));
    let written = (|| {
        let mut file = OpenOptions::new().write(true).create_new(true).mode(0o600).open(&temporary)?;
        file.write_all(bytes)?;
        if sync {
            file.sync_all()?; // a page lost to a power cut would end the game that maps it
        }
        fs::rename(&temporary, path)
    })();
    if written.is_err() {
        _ = fs::remove_file(&temporary);
    }
    with(path, written)
}

/// A dylib already in the cache under this digest, whole and signed.
fn usable(path: &Path, digest: &Digest) -> bool {
    let Ok(bytes) = fs::read(path) else { return false };
    let Ok(reader) = Reader::parse(&bytes, image::SYMBOL) else { return false };
    image::metadata(&reader).is_ok_and(|m| m.elf_sha256 == *digest) && reader.check_signature(THREADS).is_ok()
}

struct Job {
    elf: PathBuf,
    name: String,
    size: u64,
}

/// The line of a module, and its new index entry when the old one did not do.
fn module(job: &Job, directory: &Path, index: &Index) -> Result<(Line, Option<Entry>), Error> {
    let started = Instant::now();
    let stamp = with(&job.elf, Stamp::of(&job.elf))?;
    if let Some(entry) = index.get(&job.name).filter(|entry| entry.elf == stamp) {
        if let Some(digest) = parse_digest(&entry.digest) {
            let dylib = directory.join(image::stem(&digest) + ".dylib");
            if Stamp::of(&dylib).is_ok_and(|now| now == entry.dylib) {
                return Ok((Line { digest, elf: job.elf.clone(), dylib }, None));
            }
        }
    }
    let bytes = with(&job.elf, fs::read(&job.elf))?;
    let digest = sha256::digest(&bytes);
    let dylib = directory.join(image::stem(&digest) + ".dylib");
    if usable(&dylib, &digest) {
        eprintln!("{}: already translated ({} ms)", job.name, started.elapsed().as_millis());
    } else {
        let built = image::build(&bytes, &digest, THREADS).map_err(|e| Error(format!("{}: {e}", job.name)))?;
        publish(&dylib, &built.dylib, true)?;
        eprintln!(
            "{}: {} functions, x18 in {} instructions ({} bytes of sequences), {} thread pointers, {} bytes, {} ms",
            job.name, built.functions, built.metadata.patched, built.metadata.sequences_size, built.metadata.tpidr,
            built.dylib.len(), started.elapsed().as_millis()
        );
    }
    // The file must not have changed under the reader.
    if with(&job.elf, Stamp::of(&job.elf))? != stamp {
        return Err(Error(format!("{}: changed while it was read", job.name)));
    }
    let entry = Entry { elf: stamp, digest: sha256::hex(&digest), dylib: with(&dylib, Stamp::of(&dylib))? };
    Ok((Line { digest, elf: job.elf.clone(), dylib }, Some(entry)))
}

fn parse_digest(text: &str) -> Option<Digest> {
    let mut digest = [0; 32];
    if text.len() != 64 || !text.is_ascii() {
        return None;
    }
    for (i, byte) in digest.iter_mut().enumerate() {
        *byte = u8::from_str_radix(&text[i * 2..i * 2 + 2], 16).ok()?;
    }
    Some(digest)
}

/// Removes what no module of the index can use any more: dylibs of `gone` digests and of other translation
/// versions, and the manifests that name them.
fn prune(directory: &Path, index: &Index, gone: &[String]) {
    let kept = |name: &str| {
        let Some((digest, rest)) = name.split_once('-') else { return true };
        let current = rest == format!("{}.dylib", crate::TRANSLATION_VERSION);
        let known = index.values().any(|entry| entry.digest == digest);
        !(rest.ends_with(".dylib") && (known && !current || !known && gone.iter().any(|g| g == digest)))
    };
    let names = || {
        let entries = fs::read_dir(directory).into_iter().flatten().flatten();
        entries.filter_map(|entry| entry.file_name().into_string().ok()).collect::<Vec<_>>()
    };
    let removed: Vec<_> = names().into_iter().filter(|name| !kept(name)).collect();
    for name in &removed {
        _ = fs::remove_file(directory.join(name));
    }
    if removed.is_empty() {
        return;
    }
    for name in names().iter().filter(|name| name.starts_with("manifest-")) {
        let text = fs::read_to_string(directory.join(name)).unwrap_or_default();
        if removed.iter().any(|dylib| text.contains(dylib.as_str())) {
            _ = fs::remove_file(directory.join(name));
        }
    }
}

extern "C" {
    fn geteuid() -> u32;
}

/// The game runs what is in the cache, and an ad hoc signature says only that a file is whole: nobody else may put one
/// there.
fn private(directory: &Path) -> Result<(), Error> {
    let m = with(directory, fs::metadata(directory))?;
    // SAFETY: it takes nothing and cannot fail.
    if m.uid() != unsafe { geteuid() } || m.mode() & 0o022 != 0 {
        return Err(Error(format!("{}: another user can write there", directory.display())));
    }
    Ok(())
}

/// Translates what is missing and returns the path of the manifest that names every module given.
pub fn prepare(directory: &Path, elves: &[PathBuf]) -> Result<PathBuf, Error> {
    with(directory, fs::DirBuilder::new().recursive(true).mode(0o700).create(directory))?;
    let directory = with(directory, std::path::absolute(directory))?;
    private(&directory)?;
    manifest::text(&directory)?;
    // One prepare at a time: a second one finds the work of the first.
    let lock = directory.join(".lock");
    let guard = with(&lock, OpenOptions::new().write(true).create(true).truncate(false).mode(0o600).open(&lock))?;
    with(&lock, File::lock(&guard))?;

    let mut jobs = Vec::<Job>::new();
    for elf in elves {
        let elf = with(elf, std::path::absolute(elf))?;
        let name = manifest::text(&elf)?.to_owned();
        if !jobs.iter().any(|job| job.name == name) {
            jobs.push(Job { size: with(&elf, fs::metadata(&elf))?.len(), elf, name });
        }
    }
    let index_path = directory.join(INDEX);
    let mut index = read_index(&index_path);
    // The largest first, so that no long one is left for the end.
    let mut order: Vec<usize> = (0..jobs.len()).collect();
    order.sort_by_key(|&i| std::cmp::Reverse(jobs[i].size));
    let results: Vec<_> = jobs.iter().map(|_| Mutex::new(None)).collect();
    let next = AtomicUsize::new(0);
    std::thread::scope(|scope| {
        for _ in 0..THREADS.min(jobs.len()) {
            scope.spawn(|| {
                while let Some(&i) = order.get(next.fetch_add(1, Ordering::Relaxed)) {
                    *results[i].lock().unwrap() = Some(module(&jobs[i], &directory, &index));
                }
            });
        }
    });
    let (mut lines, mut failures, mut gone, mut changed) = (Vec::new(), Vec::new(), Vec::new(), false);
    for (job, result) in jobs.iter().zip(results) {
        match result.into_inner().unwrap().unwrap() {
            Ok((line, entry)) => {
                lines.push(line);
                if let Some(entry) = entry {
                    changed = true;
                    if let Some(old) = index.insert(job.name.clone(), entry) {
                        gone.push(old.digest);
                    }
                }
            }
            Err(error) => failures.push(error.0),
        }
    }
    if changed {
        let mut text = format!("{INDEX_FIRST}\n");
        for (name, entry) in &index {
            text += &format!("{name}\t{}\t{}\t{}\n", entry.elf.0, entry.digest, entry.dylib.0);
        }
        publish(&index_path, text.as_bytes(), false)?;
        for entry in fs::read_dir(&directory).into_iter().flatten().flatten() {
            if entry.file_name().to_string_lossy().starts_with(TEMPORARY) {
                _ = fs::remove_file(entry.path()); // of a prepare that was ended
            }
        }
        prune(&directory, &index, &gone);
    }
    if !failures.is_empty() {
        return Err(Error(failures.join("\n")));
    }
    let (name, text) = manifest::write(&lines)?;
    let path = directory.join(name);
    if fs::read_to_string(&path).is_ok_and(|there| there == text) {
        return Ok(path);
    }
    publish(&path, text.as_bytes(), false)?;
    Ok(path)
}
