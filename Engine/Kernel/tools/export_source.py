#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Describe a working in-process kernel tree as pinned upstream sources plus one patch.

The tree is the Darwin LKL fork (Linux 6.12 core) with the Linux 7.3.8 graphics stack on
top. Every source file is compared with both pinned archives:

  identical to the fork      -> listed in files-lkl.txt
  identical to Linux 7.3.8   -> listed in files-linux.txt
  changed or new             -> recorded in ready-lkl.patch, against the closer base

Build products, generated files and editor backups are ignored. prepare.py does the reverse.
usage: export_source.py TREE LKL_ARCHIVE LINUX_ARCHIVE OUTPUT_DIR
"""
import difflib, hashlib, os, re, subprocess, sys, tarfile, tempfile
from pathlib import Path

SKIP_DIRS = {'.git', '.tmp_versions', 'include/generated', 'include/config', 'arch/lkl/include/generated',
             'tools/lkl/include/lkl', 'tools/lkl/darwin/build'}
# Build products and backups by name.
SKIP_NAME = re.compile(r'\.(o|a|ko|mod|cmd|order|symvers|map|d|tmp|log|lds|so|dylib)$|\.mod\.c$|\.pre-[\w-]+$|\.orig$|'
                       r'\.rej$|~$|^\.|^(vmlinux|vmlinux\.[ao]|vmlinux\.symvers|lkl\.o|System\.map|Module\.symvers.*|modules\.builtin.*|built-in\.a)$|'
                       r'\.(7\.3\.8|lkl-6\.12\.0)$')
# Files Kbuild generates in the source tree.
GENERATED = {'init/utsversion-tmp.h', 'lib/crc32table.h', 'lib/raid6/tables.c', 'lib/raid6/int1.c', 'lib/raid6/int2.c',
             'lib/raid6/int4.c', 'lib/raid6/int8.c', 'scripts/kconfig/lexer.lex.c', 'scripts/kconfig/parser.tab.c',
             'scripts/kconfig/parser.tab.h', 'scripts/mod/devicetable-offsets.h', 'scripts/mod/elfconfig.h',
             'arch/lkl/kernel/asm-offsets.s', 'kernel/bounds.s', 'scripts/mod/devicetable-offsets.s'}


def tree_files(tree):
    """Source candidates, and the files the name rules skipped (checked against the archives later)."""
    files, skipped = {}, {}
    for root, dirs, names in os.walk(tree):
        rel_root = os.path.relpath(root, tree)
        dirs[:] = sorted(d for d in dirs if os.path.normpath(os.path.join(rel_root, d)) not in SKIP_DIRS and d not in ('.git', '.tmp_versions'))
        for name in names:
            path = os.path.join(root, name)
            rel = os.path.normpath(os.path.join(rel_root, name))
            if os.path.islink(path):
                continue
            with open(path, 'rb') as handle:
                data = handle.read()
            if SKIP_NAME.search(name) or rel in GENERATED:
                skipped[rel] = data
                continue
            if data[:4] in (b'\xcf\xfa\xed\xfe', b'\x7fELF'):  # host tools built in the tree
                continue
            files[rel] = data
    return files, skipped


def archive_files(archive, wanted):
    found = {}
    with tarfile.open(archive, 'r|*') as contents:
        prefix = None
        for member in contents:
            if prefix is None:
                prefix = member.name.split('/')[0] + '/'
            if member.isfile() and member.name.startswith(prefix) and member.name[len(prefix):] in wanted:
                found[member.name[len(prefix):]] = contents.extractfile(member).read()
    return found


def unified(rel, old, new):
    if b'\0' in old or b'\0' in new:
        raise SystemExit(f'binary file cannot go into the patch: {rel}')
    old_lines = old.decode('utf-8', 'surrogateescape').splitlines(keepends=True)
    new_lines = new.decode('utf-8', 'surrogateescape').splitlines(keepends=True)
    for lines in (old_lines, new_lines):
        if lines and not lines[-1].endswith('\n'):
            lines[-1] += '\n\\ No newline at end of file\n'
    head_old = f'a/{rel}' if old else '/dev/null'
    diff = list(difflib.unified_diff(old_lines, new_lines, head_old, f'b/{rel}', n=3))
    if not diff:
        return ''
    return f'diff --git a/{rel} b/{rel}\n' + ('new file mode 100644\n' if not old else '') + ''.join(diff)


def main():
    tree, lkl_archive, linux_archive, output = map(Path, sys.argv[1:5])
    files, skipped = tree_files(tree)
    lkl = archive_files(lkl_archive, set(files) | set(skipped))
    linux = archive_files(linux_archive, set(files) | set(skipped))
    # A skipped name that an archive ships unchanged is a source file after all.
    for rel, data in skipped.items():
        if lkl.get(rel) == data or linux.get(rel) == data:
            files[rel] = data
        elif rel in lkl or rel in linux:
            print(f'warning: {rel} is in an archive but differs (generated over a source file?)', file=sys.stderr)
    from_lkl, from_linux, patches = [], [], []
    for rel in sorted(files):
        data = files[rel]
        if lkl.get(rel) == data:
            from_lkl.append(rel)
        elif linux.get(rel) == data:
            from_linux.append(rel)
        else:
            bases = [(name, archive[rel]) for name, archive in (('lkl', lkl), ('linux', linux)) if rel in archive]
            if bases:
                # The closer base gives the smaller patch.
                name, base = min(bases, key=lambda b: sum(1 for _ in difflib.unified_diff(
                    b[1].decode('utf-8', 'surrogateescape').splitlines(), data.decode('utf-8', 'surrogateescape').splitlines(), n=0)))
                (from_lkl if name == 'lkl' else from_linux).append(rel)
                patches.append(unified(rel, base, data))
            else:
                patches.append(unified(rel, b'', data))
    output.mkdir(parents=True, exist_ok=True)
    (output / 'files-lkl.txt').write_text(''.join(rel + '\n' for rel in from_lkl))
    (output / 'files-linux.txt').write_text(''.join(rel + '\n' for rel in from_linux))
    (output / 'ready-lkl.patch').write_text(''.join(patches), encoding='utf-8', errors='surrogateescape')
    print(f'lkl={len(from_lkl)} linux={len(from_linux)} patched_or_new={len(patches)}')


if __name__ == '__main__':
    main()
