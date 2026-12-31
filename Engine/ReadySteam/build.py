#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build ReadySteam from these sources and say in a receipt which ones they were.

    build.py                          ReadySteam.framework and ReadySteamHost for macOS
    build.py --preset windows-x64     ReadySteamHost.exe for Wine
    build.py --check                  exit 1 when the build is of other sources

The product goes to Build/ReadySteam/PRESET, or for macOS to READY_STEAM_FRAMEWORK_DIR. The pinned
dependencies are built first where they are missing. A build of the same sources is not repeated.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
RECEIPT = "ready-steam.json"
# What the products are compiled from. The Swift binding is compiled with the launcher.
SOURCES = ("CMakeLists.txt", "CMakePresets.json", "source.json", "include", "src", "Platform", "Transport",
           "Tools/build_deps.py", "Tools/patches", "Tools/proto", "Tools/ReadySteamHost")
PRODUCTS = {"darwin-arm64": ("ReadySteam.framework", "ReadySteamHost"), "windows-x64": ("ReadySteamHost.exe",),
            "windows-x86": ("ReadySteamHost.exe",)}


def output(preset="darwin-arm64"):
    chosen = os.environ.get("READY_STEAM_FRAMEWORK_DIR") if preset == "darwin-arm64" else None
    return Path(chosen or ROOT / "Build/ReadySteam" / preset).resolve()


def dependencies(preset="darwin-arm64"):
    variable = {"darwin-arm64": "READY_STEAM_DEPS_DIR", "windows-x64": "READY_STEAM_WINDOWS_DEPS_DIR"}.get(preset, "")
    return Path(os.environ.get(variable) or ROOT / "Build/ReadySteamDeps" / preset).resolve()


def digest():
    """One SHA-256 of the names and the contents of the sources."""
    sources, total = HERE, hashlib.sha256()
    for name in SOURCES:
        place = sources / name
        files = sorted(path for path in place.rglob("*") if path.is_file()) if place.is_dir() else [place]
        for path in files:
            relative = path.relative_to(sources).as_posix()
            if "__pycache__" in relative or path.name == ".DS_Store" or not path.is_file():
                continue
            total.update(f"{relative}\0{hashlib.sha256(path.read_bytes()).hexdigest()}\n".encode())
    return total.hexdigest()


def is_current(folder):
    """Whether FOLDER holds a finished build of these sources."""
    try:
        receipt = json.loads((folder / RECEIPT).read_text())
    except (OSError, ValueError):
        return False
    products = PRODUCTS.get(receipt.get("preset"), ())
    return bool(products) and all((folder / name).exists() for name in products) and receipt.get("sources") == digest()


def publish(built, folder, preset, sources):
    """Put the products in place of the earlier ones. The receipt goes first and comes back last."""
    folder.mkdir(parents=True, exist_ok=True)
    (folder / RECEIPT).unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(dir=folder, prefix=".new-") as temporary:
        for name in PRODUCTS[preset]:
            new, old = Path(temporary) / name, folder / name
            if (built / name).is_dir():
                shutil.copytree(built / name, new, symlinks=True)
                if old.exists():
                    shutil.rmtree(old)
            else:
                shutil.copy2(built / name, new)
            new.rename(old)
    receipt = folder / (RECEIPT + ".new")
    receipt.write_text(json.dumps(dict(preset=preset, sources=sources), indent=2) + "\n")
    receipt.rename(folder / RECEIPT)


def build(preset="darwin-arm64", folder=None, work=None, jobs=4):
    folder = folder or output(preset)
    work = work or ROOT / "Build/ReadySteam/work" / preset
    libraries = dependencies(preset)
    if not (libraries / "lib/cmake").is_dir():
        subprocess.run([sys.executable, "-B", HERE / "Tools/build_deps.py", "--preset", preset,
                        "--output-dir", libraries, "--jobs", str(jobs)], check=True)
    sources = digest()
    subprocess.run(["cmake", "-S", HERE, "--preset", preset, "-B", work, f"-DREADY_STEAM_DEPS_DIR={libraries}",
                    "-DREADY_STEAM_BUILD_HOST=ON"], check=True)
    if preset == "darwin-arm64":
        subprocess.run(["cmake", "--build", work, "--parallel", str(jobs)], check=True)
        subprocess.run(["ctest", "--test-dir", work, "--output-on-failure"], check=True)
        subprocess.run([work / "ReadySteamHost", "--self-test"], check=True)
    else:
        subprocess.run(["cmake", "--build", work, "--target", "ReadySteamHost", "--parallel", str(jobs)], check=True)
    if digest() != sources:
        raise SystemExit("The ReadySteam sources changed during the build. Run it again.")
    publish(work, folder, preset, sources)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--preset", choices=PRODUCTS, default="darwin-arm64")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--work", type=Path, help="CMake's folder, kept between builds")
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--check", action="store_true")
    arguments = parser.parse_args()
    folder = (arguments.output or output(arguments.preset)).resolve()
    if is_current(folder):
        print(f"ReadySteam is current in {folder}")
    elif arguments.check:
        raise SystemExit(f"{folder} is not a build of these ReadySteam sources")
    else:
        build(arguments.preset, folder, arguments.work and arguments.work.resolve(), arguments.jobs)


if __name__ == "__main__":
    main()
