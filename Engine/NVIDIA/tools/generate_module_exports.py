#!/usr/bin/env python3
"""Generate the Mach-O kernel_symbol table for a set of Linux ELF modules
loaded together (e.g. nvidia.ko + nvidia-modeset.ko).

The table lists every kernel symbol the modules import. Symbols one module
defines for another (nvidia.ko's exports used by nvidia-modeset.ko) are left
out: Linux resolves those from the providing module's own __ksymtab."""
import argparse
import json
from pathlib import Path
import re
import subprocess

import os
LLVM = os.environ.get("READY_LLVM", "/opt/homebrew/opt/llvm@19/bin")
NM = f"{LLVM}/llvm-nm"
READELF = f"{LLVM}/llvm-readelf"


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("symvers", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("modules", type=Path, nargs="+")
    parser.add_argument("--branches", type=Path)
    args = parser.parse_args()
    undefined, defined = set(), set()
    for module in args.modules:
        out = subprocess.check_output([NM, "-u", str(module)], text=True)
        undefined |= {line.split()[-1] for line in out.splitlines() if line.strip()}
        out = subprocess.check_output([NM, "--defined-only", "-g", str(module)], text=True)
        defined |= {line.split()[-1] for line in out.splitlines() if line.strip()}
    names = sorted(undefined - defined)
    if not all(re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*", name) for name in names):
        raise ValueError("unsupported symbol name in module")
    symvers = {}
    for line in args.symvers.read_text().splitlines():
        fields = line.split("\t")
        if len(fields) >= 4:
            symvers[fields[1]] = (fields[3], fields[4] if len(fields) > 4 else "")
    groups = {False: [], True: []}
    for name in names:
        export, namespace = symvers.get(name, ("EXPORT_SYMBOL", ""))
        groups["GPL" in export].append((name, namespace))
    lines = ["// SPDX-License-Identifier: GPL-2.0",
             "// Generated from the modules' undefined ELF symbols and Module.symvers.",
             ".section __TEXT,__cstring,cstring_literals"]
    for gpl, entries in groups.items():
        for index, (name, namespace) in enumerate(entries):
            label = f"Lmo_{int(gpl)}_{index}"
            lines.extend([f"{label}_name: .asciz {json.dumps(name)}",
                          f"{label}_namespace: .asciz {json.dumps(namespace)}"])
    lines.extend([".section __DATA,__data", ".p2align 3"])
    for gpl, entries in groups.items():
        suffix = "_gpl" if gpl else ""
        lines.extend([f".globl ___start___ksymtab{suffix}", f"___start___ksymtab{suffix}:"])
        for index, (name, _) in enumerate(entries):
            label = f"Lmo_{int(gpl)}_{index}"
            lines.extend([f"    .quad _{name}", f"    .quad {label}_name", f"    .quad {label}_namespace"])
        lines.extend([f".globl ___stop___ksymtab{suffix}", f"___stop___ksymtab{suffix}:"])
    lines.extend([".p2align 3", ".globl ___start___kcrctab", ".globl ___start___kcrctab_gpl",
                  "___start___kcrctab:", "___start___kcrctab_gpl:", "    .long 0", ".p2align 3",
                  ".globl ___start_builtin_fw", ".globl ___end_builtin_fw", "___start_builtin_fw:",
                  "___end_builtin_fw:", "    .quad 0"])
    args.output.write_text("\n".join(lines) + "\n")
    if args.branches:
        branches = set()
        for module in args.modules:
            relocations = subprocess.check_output([READELF, "-r", str(module)], text=True)
            branches |= {parts[4] for line in relocations.splitlines()
                         if len(parts := line.split()) >= 5 and
                         parts[2] in ("R_AARCH64_CALL26", "R_AARCH64_JUMP26") and parts[4] in names}
        source = ["/* Generated from ELF branch relocations. */", "#include <stddef.h>",
                  "const char *const lkl_module_branch_symbols[] = {"]
        source.extend(f"    {json.dumps(name)}," for name in sorted(branches))
        source.extend(["};", f"const size_t lkl_module_branch_symbol_count = {len(branches)};"])
        args.branches.write_text("\n".join(source) + "\n")
    print(f"generated={args.output} symbols={len(names)} gpl={len(groups[True])} "
          f"non_gpl={len(groups[False])} extra={len(set(names) - symvers.keys())} "
          f"cross_module={len(undefined & defined)}")


if __name__ == "__main__":
    main()
