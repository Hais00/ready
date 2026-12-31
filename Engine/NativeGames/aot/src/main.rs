// SPDX-License-Identifier: GPL-3.0-only
//! ready-elf-aot prepare --cache DIR ELF...      translate what is missing, print the manifest path on stdout
//! ready-elf-aot inspect DYLIB                   print the metadata as JSON
//! ready-elf-aot verify ELF DYLIB                re-derive and compare every byte that is not a documented change
use ready_elf_aot::elf::Error;
use ready_elf_aot::macho::Reader;
use ready_elf_aot::{cache, image};
use std::path::{Path, PathBuf};
use std::process::ExitCode;

const USAGE: &str = "usage: ready-elf-aot prepare --cache DIR ELF...\n       ready-elf-aot inspect DYLIB\n       \
                     ready-elf-aot verify ELF DYLIB";

fn read(path: &Path) -> Result<Vec<u8>, Error> {
    std::fs::read(path).map_err(|e| Error(format!("{}: {e}", path.display())))
}

fn run(args: &[PathBuf]) -> Result<Option<String>, Error> {
    let command = args.first().and_then(|command| command.to_str()).unwrap_or_default();
    Ok(Some(match (command, &args[1.min(args.len())..]) {
        ("prepare", [option, directory, elves @ ..]) if option.as_os_str() == "--cache" && !elves.is_empty() => {
            cache::prepare(directory, elves)?.display().to_string()
        }
        ("inspect", [dylib]) => {
            let bytes = read(dylib)?;
            let reader = Reader::parse(&bytes, image::SYMBOL)?;
            let mut segments = String::new();
            for s in &reader.segments {
                segments += &format!(
                    "{}\n    {{ \"name\": \"{}\", \"address\": {}, \"size\": {}, \"offset\": {}, \"file_size\": {}, \"protection\": {} }}",
                    if segments.is_empty() { "" } else { "," }, s.name, s.vmaddr, s.vmsize, s.offset, s.filesize, s.protection.1
                );
            }
            let hash = reader.check_signature(4)?;
            image::metadata(&reader)?.json(&format!(",\n  \"cdhash\": \"{hash}\",\n  \"segments\": [{segments}\n  ]"))
        }
        ("verify", [elf, dylib]) => {
            let proof = image::verify(&read(elf)?, &read(dylib)?, 4)?;
            format!(
                "verified elf_bytes={} changed_words={} renamed={} to_sequences={} dead={} thread_pointers={} cdhash={}",
                proof.elf_bytes, proof.words, proof.renamed, proof.branches, proof.dead, proof.thread_pointers, proof.signature
            )
        }
        _ => return Ok(None),
    }))
}

fn main() -> ExitCode {
    let args: Vec<PathBuf> = std::env::args_os().skip(1).map(PathBuf::from).collect();
    match run(&args) {
        Ok(Some(text)) => {
            println!("{text}");
            ExitCode::SUCCESS
        }
        Ok(None) => {
            eprintln!("{USAGE}");
            ExitCode::from(2)
        }
        Err(error) => {
            eprintln!("ready-elf-aot: {error}");
            ExitCode::FAILURE
        }
    }
}
