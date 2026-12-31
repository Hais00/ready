#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the WoW64 mappings on a Mac without launching Wine, Ready or a GPU."""

import argparse
from pathlib import Path
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
LINUX = HERE.parents[1] / "LinuxWine"


def run(*args):
    subprocess.run(args, check=True)


def darwin(build, out):
    src, obj = build / "wine", build / "obj"
    run("clang", "-std=gnu23", "-O2", "-fvisibility=hidden", "-fno-strict-aliasing", "-Wl,-dead_strip",
        "-D__WINESRC__", "-D_WIN32U_", "-DWINE_UNIX_LIB", "-DTARGET_OS_BRIDGE=0",
        "-I", obj / "include", "-I", obj / "dlls/win32u", "-I", src / "dlls/win32u", "-I", src / "include",
        HERE / "wow64-vulkan.c", "-o", out / "darwin")
    run(out / "darwin")


def linux(sdk, out):
    wire = LINUX / "vulkan"
    run(sys.executable, "-B", wire / "generate.py", sdk, out)
    flags = ["-O1", "-I", sdk / "include", "-I", LINUX / "bridge", "-I", out,
             "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers", "-Wno-unused-parameter"]
    run("clang", "-std=gnu11", *flags, "-DREADY_VULKAN_NATIVE", "-Dmprotect=guest_protect",
        "-Dmunmap=guest_unmap", "-c", wire / "guest.c", "-o", out / "guest.o")
    run("clang++", "-std=c++17", *flags, LINUX / "tests/placed_memory.cpp", out / "guest.o",
        wire / "ReadyLinuxVulkan.cpp", "-o", out / "linux")
    run(out / "linux")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--wine-build", type=Path, help="Darwin Wine revision directory containing wine/ and obj/")
    parser.add_argument("--vulkan", type=Path, help="pinned Vulkan SDK directory for the Linux bridge")
    args = parser.parse_args()
    if not (args.wine_build or args.vulkan):
        parser.error("select --wine-build, --vulkan or both")
    with tempfile.TemporaryDirectory(prefix="wow64-vulkan-") as work:
        if args.wine_build:
            darwin(args.wine_build, Path(work))
        if args.vulkan:
            linux(args.vulkan, Path(work))
