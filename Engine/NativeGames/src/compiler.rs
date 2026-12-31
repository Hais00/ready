// SPDX-License-Identifier: GPL-3.0-only
// Compile optional runtime MSL using Apple's toolchain. Filenames, compiler
// arguments and output locations are owned by the renderer. No shell is used.
use super::*;
use std::fs;
use std::os::unix::fs::DirBuilderExt;
use std::path::PathBuf;
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::Instant;

struct Work(PathBuf);
impl Drop for Work {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}
impl Work {
    fn create() -> Result<Self> {
        static NEXT: AtomicU64 = AtomicU64::new(0);
        let root = std::env::temp_dir().canonicalize()?;
        for _ in 0..16 {
            let suffix = NEXT.fetch_add(1, Ordering::Relaxed);
            let dir = root.join(format!("ready-metal-{}-{suffix}", std::process::id()));
            match fs::DirBuilder::new().mode(0o700).create(&dir) {
                Ok(()) => return Ok(Self(dir)),
                Err(e) if e.kind() == std::io::ErrorKind::AlreadyExists => continue,
                Err(e) => return Err(e.into()),
            }
        }
        Err("private Metal compiler directory unavailable".into())
    }
    fn tool(&self, args: &[&str]) -> Result<()> {
        let mut child = Command::new("/usr/bin/xcrun")
            .current_dir(&self.0)
            .env_clear()
            .env("PATH", "/usr/bin:/bin")
            .env("TMPDIR", &self.0)
            .env("HOME", &self.0)
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .args(["--sdk", "macosx"])
            .args(args)
            .spawn()?;
        let limit = Instant::now() + Duration::from_secs(30);
        loop {
            if let Some(status) = child.try_wait()? {
                if status.success() {
                    return Ok(());
                }
                return Err("Apple Metal compilation failed. Check Xcode Metal Toolchain and shader language version".into());
            }
            if Instant::now() >= limit {
                let _ = child.kill();
                let _ = child.wait();
                return Err("Apple Metal compilation timed out".into());
            }
            std::thread::sleep(Duration::from_millis(5));
        }
    }
}

fn standard(version: u64) -> Result<Option<String>> {
    if version == 0 {
        return Ok(None);
    }
    let major = version >> 16;
    let minor = version & 65535;
    // Before Metal 3 the language standard was platform-specific. On
    // macOS, 1.0 is a deprecated alias of 1.1, not a distinct language.
    let dialect = match (major, minor) {
        (1, 1..=2) | (2, 0..=4) => "macos-metal",
        (3, 0..=2) | (4, 0..=1) => "metal",
        _ => return Err("unsupported Metal language version".into()),
    };
    Ok(Some(format!("-std={dialect}{major}.{minor}")))
}
pub fn compile(bytes: &[u8], version: u64, fast: u64) -> Result<Vec<u8>> {
    if bytes.is_empty() || bytes.len() > 8 << 20 || bytes.contains(&0) || fast > 1 {
        return Err("invalid runtime Metal shader".into());
    }
    let source = std::str::from_utf8(bytes)?;
    let language = standard(version)?;
    let work = Work::create()?;
    fs::write(work.0.join("program.metal"), source)?;
    let mut args = vec!["metal", "-O2", "-c", "program.metal", "-o", "program.air"];
    if let Some(flag) = language.as_deref() {
        args.push(flag);
    }
    args.push(if fast == 1 {
        "-ffast-math"
    } else {
        "-fno-fast-math"
    });
    work.tool(&args)?;
    work.tool(&["metallib", "program.air", "-o", "program.metallib"])?;
    let output = work.0.join("program.metallib");
    if !output.symlink_metadata()?.is_file() || output.metadata()?.len() > 256 << 20 {
        return Err("invalid compiler output".into());
    }
    Ok(fs::read(output)?)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn exact_macos_language_selection() {
        assert_eq!(standard(0).unwrap(), None);
        for (major, minors, dialect) in [
            (1, 1..=2, "macos-metal"),
            (2, 0..=4, "macos-metal"),
            (3, 0..=2, "metal"),
            (4, 0..=1, "metal"),
        ] {
            for minor in minors {
                assert_eq!(
                    standard((major << 16) | minor).unwrap(),
                    Some(format!("-std={dialect}{major}.{minor}"))
                );
            }
        }
        for invalid in [1, 0x10000, 0x10003, 0x20005, 0x30003, 0x40002, u64::MAX] {
            assert!(standard(invalid).is_err());
        }
    }

    #[test]
    fn legacy_source_keeps_the_requested_version() {
        for (version, expected) in [(0x10001, 110), (0x20004, 240)] {
            let code = format!(
                "#if __METAL_VERSION__ != {expected}\n#error wrong language\n#endif\n\
                 kernel void version_probe(device int *out [[buffer(0)]]) {{ out[0] = 1; }}"
            );
            let bytes = compile(code.as_bytes(), version, 0).unwrap();
            let library = rt::Library::from_metallib(&bytes).unwrap();
            assert!(library.function("version_probe").is_ok());
        }
    }

    #[test]
    fn bounded_compile() {
        assert!(standard(0x00040002).is_err());
        assert!(standard(0x00030002).is_ok());
        assert!(compile(b"\0", 0, 1).is_err());
        assert!(compile(b"program", 0, 9).is_err());
    }
    #[test]
    fn compiler_creates_real_apple_library() {
        let bytes = compile(include_bytes!("../tests/Probe.metal"), 0x00030000, 1).unwrap();
        let lib = rt::Library::from_metallib(&bytes).unwrap();
        assert!(lib.function("ready_transform").is_ok());
        assert!(lib.function("ready_quad").is_ok());
    }
}
