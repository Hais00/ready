#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise Wine's Core Audio output and spatial client without opening a device."""

import argparse
from pathlib import Path
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent


def test(build, work):
    src, obj = build / "wine", build / "obj"
    for test, module, flags in [("darwin-audio", "winecoreaudio.drv", []),
                                ("darwin-audio", "winecoreaudio.drv", ["-DSTANDALONE_WINE"]),
                                ("darwin-audio-events", "winecoreaudio.drv", []),
                                ("spatial-audio", "mmdevapi", [])]:
        subprocess.run(["clang", "-std=gnu23", "-O2", "-fvisibility=hidden", "-fno-strict-aliasing",
                        "-Wl,-dead_strip", "-D__WINESRC__", "-DWINE_UNIX_LIB", "-DTARGET_OS_BRIDGE=0",
                        "-I", obj / "include", "-I", obj / "dlls" / module,
                        "-I", src / "dlls" / module, "-I", src / "include",
                        *flags, HERE / (test + ".c"), "-o", work / test], check=True)
        subprocess.run([work / test], check=True, timeout=15)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--wine-build", type=Path, required=True,
                        help="configured Darwin Wine revision directory containing wine/ and obj/")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="wine-audio-") as work:
        test(args.wine_build, Path(work))
