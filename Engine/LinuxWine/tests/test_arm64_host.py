#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the Linux AArch64 ABI using clang + ld.lld and no target libraries."""

import argparse
import os
from pathlib import Path
import struct
import subprocess
import tempfile


def run(host, root, *args, expected=0, x86=False):
    with tempfile.TemporaryDirectory(prefix="lkd-test-") as work:
        env = dict(PATH="/usr/bin:/bin", TMPDIR=work, HOME=work,
                   LKD_HOST_TMP=work + "/tmp", LKD_HOST_SHM=work + "/shm")
        if x86:
            env.update(FEXDARWIN_LKD="1", FEXDARWIN_SUPERVISOR_PID=str(os.getpid()),
                       FEXDARWIN_ROOT=str(root), FEXDARWIN_ROOT_RO="1")
            command = [host, *args]
        else:
            command = [host, root, *args]
        result = subprocess.run(command, cwd=work, env=env, stdin=subprocess.DEVNULL,
                                capture_output=True, timeout=30, text=True)
        if result.returncode != expected:
            raise RuntimeError(f"{args[0]} returned {result.returncode}, expected {expected}\n"
                               f"{result.stdout}{result.stderr}")
        return result.stdout


def build(root, target, source, name):
    obj = root / (name + ".o")
    subprocess.run(["clang", "--target=" + target + "-linux-gnu", "-O2", "-Wall", "-Wextra",
                    "-Werror", "-fno-stack-protector", "-ffreestanding", "-fno-builtin",
                    "-c", source, "-o", obj], check=True)
    subprocess.run(["ld.lld", "-static", "-z", "max-page-size=65536", obj, "-o", root / name], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host", type=Path)
    parser.add_argument("--root", type=Path, help="optional ARM64 sysroot with sh, uname and echo")
    parser.add_argument("--fex", type=Path, help="also check the existing x86-64 Linux host")
    args = parser.parse_args()
    host = args.host.resolve()
    with tempfile.TemporaryDirectory(prefix="ready-abi-") as tmp:
        root = Path(tmp).resolve()
        build(root, "aarch64", Path(__file__).with_name("arm64_lkd_probe.c"), "probe")
        output = run(host, root, "/probe")
        print(output, end="")
        if output.count(" ok\n") != 4:
            raise RuntimeError("Not all ABI probes ran")

        # Wrong class, endianness, missing headers and bad load ranges.
        elf = (root / "probe").read_bytes()
        phoff = struct.unpack_from("<Q", elf, 32)[0]
        phnum = struct.unpack_from("<H", elf, 56)[0]
        first_load = next(phoff + 56 * i for i in range(phnum)
                          if struct.unpack_from("<I", elf, phoff + 56 * i)[0] == 1)
        invalid = root / "invalid"
        for offset, fmt, value in [(4, "B", 1), (5, "B", 2), (56, "H", 0), (24, "Q", 1),
                                   (first_load + 40, "Q", 0), (first_load + 48, "Q", 3),
                                   (first_load + 8, "Q", 1 << 32)]:
            data = bytearray(elf)
            struct.pack_into("<" + fmt, data, offset, value)
            invalid.write_bytes(data)
            invalid.chmod(0o755)
            run(host, root, "/invalid", expected=126)
        invalid.write_bytes(elf[:32])
        run(host, root, "/invalid", expected=126)
        invalid.write_bytes(elf)
        invalid.chmod(0o644)
        run(host, root, "/invalid", expected=126)
        print("invalid ELF rejected")

        source = root / "exit.S"
        source.write_text(".global _start\n_start: mov $60,%eax\nmov $42,%edi\nsyscall\n")
        build(root, "x86_64", source, "x86")
        run(host, root, "/x86", expected=126)
        if args.fex:
            run(args.fex.resolve(), root, "/x86", expected=42, x86=True)
            print("x86-64 guest accepted by FEX only")

    if args.root:
        root = args.root.resolve()
        if run(host, root, "/usr/bin/uname", "-m").strip() != "aarch64":
            raise RuntimeError("Unexpected guest architecture")
        out = run(host, root, "/usr/bin/sh", "-c", "/usr/bin/echo child; exec /usr/bin/echo parent")
        if out != "child\nparent\n":
            raise RuntimeError("Dynamic linker, fork, SIGCHLD or exec failure")
        print("dynamic ELF, shell, fork and exec ok")


if __name__ == "__main__":
    main()
