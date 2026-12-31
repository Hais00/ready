#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build a Vulkan-only wgpu client. Keep Rust build inputs beside WebKit."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess

HERE = Path(__file__).resolve().parent
ENGINE = HERE.parents[1]


def build(output, headers):
    output = output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    root = Path(os.environ.get("READY_WEBKIT_WORK", ENGINE.parents[1])).resolve()
    env = dict(os.environ, MACOSX_DEPLOYMENT_TARGET="11.0")
    env.setdefault("CARGO_HOME", str(root / "cargo-home"))
    env.setdefault("CARGO_TARGET_DIR", str(root / "cargo-target"))
    env.setdefault("CARGO_BUILD_JOBS", "5")
    toolchain = Path.home() / ".rustup/toolchains/stable-aarch64-apple-darwin/bin"
    if (toolchain / "rustc").is_file() and not os.getenv("RUSTC"):
        env["PATH"] = str(toolchain) + os.pathsep + env["PATH"]
    cargo = shutil.which("cargo", path=env["PATH"])
    if not cargo:
        raise RuntimeError("Install Rust with Cargo to build ReadyWebGPU")
    subprocess.run([cargo, "build", "--release", "--locked"], env=env, cwd=HERE, check=True)
    library = Path(env["CARGO_TARGET_DIR"]) / "release/libready_webgpu.a"
    program = output / "ReadyWebGPU"
    subprocess.run(["xcrun", "clang++", "-arch", "arm64", "-mmacosx-version-min=11.0",
        "-std=c++20", "-O2", "-fvisibility=hidden", "-Wall", "-Wextra", "-Werror",
        "-I", headers, "-I", ENGINE / "Host/DirectVulkan", "-I", ENGINE / "Backend/SharedLKL",
        HERE / "ReadyWebGPU.cpp", library, "-framework", "CoreFoundation", "-framework", "Security",
        "-framework", "SystemConfiguration", "-liconv", "-Wl,-dead_strip",
        "-Wl,-platform_version,macos,11.0,11.0", "-Wl,-no_fixup_chains", "-o", program], check=True)
    return program


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vulkan", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    print(build(args.output, args.vulkan.resolve() / "include"))
