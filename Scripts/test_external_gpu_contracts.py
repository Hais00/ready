#!/usr/bin/env python3
"""Compile and run the external GPU contract probe without XCTest/Xcode."""

from pathlib import Path
import os
import shutil
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
WORK = Path("/Volumes/Dati APFS/Codex-ready-01a17e79")
SCRATCH = WORK / "build"
PROBE_SOURCE = ROOT / "Synthetic" / "ExternalGPUContractProbe.swift"


def main() -> None:
    if not WORK.is_dir() or WORK.stat().st_dev == Path("/").stat().st_dev:
        raise RuntimeError("The approved external build volume is not mounted separately from the system volume.")
    for path in (Path("/"), WORK):
        if shutil.disk_usage(path).free < 640 * 1024 * 1024:
            raise RuntimeError(f"Refusing compiler work below the 640 MiB free-space guard at {path}.")
    scratch = SCRATCH / "external-gpu-contract-probe"
    temp = scratch / "tmp"
    scratch.mkdir(parents=True, exist_ok=True)
    temp.mkdir(parents=True, exist_ok=True)
    module_cache = scratch / "swift-module-cache"
    clang_cache = scratch / "clang-module-cache"
    module_cache.mkdir(parents=True, exist_ok=True)
    clang_cache.mkdir(parents=True, exist_ok=True)
    binary = scratch / "ExternalGPUContractProbe"
    sources = sorted((ROOT / "Sources" / "LauncherCore").glob("*.swift"))
    environment = os.environ.copy()
    environment["TMPDIR"] = str(temp)
    environment["CLANG_MODULE_CACHE_PATH"] = str(clang_cache)
    subprocess.run(
        [
            "swiftc",
            "-j",
            "1",
            "-module-cache-path",
            str(module_cache),
            "-parse-as-library",
            "-swift-version",
            "5",
            "-module-name",
            "ExternalGPUContractProbe",
            *(str(source) for source in sources),
            str(PROBE_SOURCE),
            "-o",
            str(binary),
        ],
        cwd=ROOT,
        env=environment,
        check=True,
    )
    result = subprocess.run(
        [str(binary)], cwd=ROOT, env=environment, check=True, capture_output=True, text=True
    )
    report = scratch / "report.txt"
    report.write_text(result.stdout)
    sys.stdout.write(result.stdout)
    print(f"Report: {report}")


if __name__ == "__main__":
    main()
