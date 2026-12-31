#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the guest-side Wine rendering child handoff."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
SOURCES = {"ready-child": "resident_child.c", "ready-filter.exe": "resident_filter.c"}


def receipt(directory):
    def digest(path):
        return hashlib.sha256(path.read_bytes()).hexdigest()
    return {"version": 2, "files": {name: digest(directory / name) for name in SOURCES},
            "sources": {name: digest(HERE / "bridge" / name) for name in SOURCES.values()}}


def build_child(output, zig, mingw):
    output.mkdir(parents=True, exist_ok=True)
    compilers = {
        "ready-child": [zig, "cc", "-target", "x86_64-linux-gnu.2.36"],
        "ready-filter.exe": [mingw / "bin/x86_64-w64-mingw32-clang"],
    }
    with tempfile.TemporaryDirectory(dir=output) as tmp:
        stage = Path(tmp)
        for name, source in SOURCES.items():
            libs = ["-ladvapi32"] if name.endswith(".exe") else []
            subprocess.run([*compilers[name], "-O2", "-Wall", "-Wextra", "-Werror",
                            HERE / "bridge" / source, *libs, "-o", stage / name], check=True)
        (stage / "resident-child.json").write_text(json.dumps(receipt(stage), indent=2) + "\n")
        for name in [*SOURCES, "resident-child.json"]:
            (stage / name).replace(output / name)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("zig", "mingw", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    build_child(args.output, args.zig, args.mingw)
