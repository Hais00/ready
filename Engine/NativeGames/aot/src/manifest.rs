// SPDX-License-Identifier: GPL-3.0-only
//! `ready-elf-aot 1`, then `<sha256>\t<absolute ELF path>\t<absolute dylib path>` for each module.
use crate::elf::Error;
use crate::sha256::{self, Digest};
use std::path::{Path, PathBuf};

pub const FIRST: &str = "ready-elf-aot 1";

pub struct Line {
    pub digest: Digest,
    pub elf: PathBuf,
    pub dylib: PathBuf,
}

/// A path that a line of text can hold.
pub fn text(path: &Path) -> Result<&str, Error> {
    match path.to_str() {
        Some(text) if !text.contains(['\t', '\n', '\r']) && !text.is_empty() => Ok(text),
        _ => Err(Error(format!("{}: the path has a tab, a line end or no UTF-8 form", path.display()))),
    }
}

/// The file name and the contents.
pub fn write(lines: &[Line]) -> Result<(String, String), Error> {
    let mut out = format!("{FIRST}\n");
    for line in lines {
        out += &format!("{}\t{}\t{}\n", sha256::hex(&line.digest), text(&line.elf)?, text(&line.dylib)?);
    }
    Ok((format!("manifest-{}.txt", sha256::hex(&sha256::digest(out.as_bytes()))), out))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn lines_and_name() {
        let line = Line { digest: [0xab; 32], elf: "/a b/x.so".into(), dylib: "/c/y.dylib".into() };
        let (name, contents) = write(&[line]).unwrap();
        assert_eq!(contents, format!("ready-elf-aot 1\n{}\t/a b/x.so\t/c/y.dylib\n", "ab".repeat(32)));
        assert_eq!(name, format!("manifest-{}.txt", sha256::hex(&sha256::digest(contents.as_bytes()))));
    }

    #[test]
    fn a_path_that_breaks_the_format_is_refused() {
        for path in ["/a\tb", "/a\nb", ""] {
            assert!(write(&[Line { digest: [0; 32], elf: path.into(), dylib: "/y".into() }]).is_err());
        }
    }
}
