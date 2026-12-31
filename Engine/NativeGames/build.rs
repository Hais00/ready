// SPDX-License-Identifier: GPL-3.0-only
use std::{env, path::PathBuf, process::Command};

fn main() {
    let out = PathBuf::from(env::var_os("OUT_DIR").unwrap());
    for (name, source) in [
        ("Probe", "tests/Probe.metal"),
        ("DirtyPages", "DirtyPages.metal"),
    ] {
        println!("cargo:rerun-if-changed={source}");
        let air = out.join(format!("{name}.air"));
        assert!(Command::new("xcrun")
            .args(["metal", "-std=metal3.0", "-O2", "-c", source, "-o"])
            .arg(&air)
            .status()
            .unwrap()
            .success());
        assert!(Command::new("xcrun")
            .arg("metallib")
            .arg(&air)
            .arg("-o")
            .arg(out.join(format!("{name}.metallib")))
            .status()
            .unwrap()
            .success());
    }
}
