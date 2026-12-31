#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise external-GPU lease loss through the real SessionManager lifecycle."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
WORK = Path("/Volumes/Dati APFS/Codex-ready-01a17e79")


def main() -> None:
    if not WORK.is_dir() or WORK.stat().st_dev == Path("/").stat().st_dev:
        raise RuntimeError("The approved external build volume is not mounted separately from the system volume.")
    for path in (Path("/"), WORK):
        if shutil.disk_usage(path).free < 640 * 1024 * 1024:
            raise RuntimeError(f"Refusing compiler work below the 640 MiB free-space guard at {path}.")
    os.environ["TMPDIR"] = str(WORK / "tmp") + "/"
    module_cache = WORK / "cache" / "external-gpu-session-manager-swift"
    clang_cache = WORK / "cache" / "external-gpu-session-manager-clang"
    scratch = WORK / "build" / "external-gpu-session-manager-swiftpm"
    Path(os.environ["TMPDIR"]).mkdir(parents=True, exist_ok=True)
    module_cache.mkdir(parents=True, exist_ok=True)
    clang_cache.mkdir(parents=True, exist_ok=True)
    scratch.mkdir(parents=True, exist_ok=True)
    os.environ["CLANG_MODULE_CACHE_PATH"] = str(clang_cache)
    subprocess.run(
        [
            "swift",
            "build",
            "--scratch-path",
            str(scratch),
            "--product",
            "LauncherCore",
            "--jobs",
            "1",
            "-Xswiftc",
            "-enable-testing",
            "-Xswiftc",
            "-module-cache-path",
            "-Xswiftc",
            str(module_cache),
        ],
        cwd=ROOT,
        check=True,
        stdout=subprocess.DEVNULL,
    )
    (WORK / "tests").mkdir(parents=True, exist_ok=True)
    helper = WORK / "build" / "ExternalGPU-Test-ReadySessionHost"
    helper.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [
            "xcrun", "clang", "-std=c11", "-D_DARWIN_C_SOURCE", "-Wall", "-Wextra",
            "-Werror", "-O2", "-g", "-arch", "arm64", "-mmacosx-version-min=14.0",
            str(ROOT / "SessionHost/ReadySessionHost.c"),
            str(ROOT / "SessionHost/InstallationLease.c"), "-o", str(helper),
        ],
        cwd=ROOT,
        check=True,
    )
    products = Path(subprocess.check_output(
        ["swift", "build", "--scratch-path", str(scratch), "--show-bin-path"],
        cwd=ROOT, text=True
    ).strip())
    modules = products if (products / "LauncherCore.swiftmodule").exists() else products / "Modules"
    archive = products / "libLauncherCore.a"
    if not archive.is_file():
        raise RuntimeError("LauncherCore static archive was not emitted.")

    probe = WORK / "build" / "ExternalGPUSessionManagerProbe"
    probe.parent.mkdir(parents=True, exist_ok=True)
    command = [
        "swiftc",
        "-swift-version",
        "5",
        "-enable-testing",
        "-parse-as-library",
        "-module-cache-path",
        str(module_cache),
        "-I",
        str(modules),
        str(ROOT / "Sources/ReadyLauncher/SessionScratchDirectory.swift"),
        str(ROOT / "Sources/ReadyLauncher/SessionManager.swift"),
        str(ROOT / "Synthetic/ExternalGPUSessionManagerProbe.swift"),
        str(archive),
        "-framework",
        "AppKit",
        "-o",
        str(probe),
    ]
    subprocess.run(command, cwd=ROOT, check=True)
    with tempfile.TemporaryDirectory(prefix="external-gpu-manager-", dir=WORK / "tests") as temp:
        result = subprocess.run(
            [
                str(probe),
                temp,
                str(helper),
                sys.executable,
            ],
            cwd=ROOT,
            capture_output=True,
            text=True,
            timeout=90,
        )
        if result.returncode:
            raise RuntimeError(result.stderr + "\n" + result.stdout)
        report = json.loads(result.stdout)
        if not report.get("passed"):
            raise RuntimeError("SessionManager lifecycle contract probe failed:\n" + result.stdout)
        report_path = WORK / "build" / "external-gpu-session-manager-report.json"
        report_path.write_text(json.dumps(report, indent=2) + "\n")
        print(json.dumps(report, indent=2))
        print(f"Report: {report_path}")


if __name__ == "__main__":
    main()
