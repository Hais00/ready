#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""The notices that Mesa's licenses ask for beside a driver built from it.

usage: mesa_license.py MESA_TREE OUTPUT BUILD_DIRECTORY...

Mesa's docs/license.rst says which licenses there are, but holds neither their terms nor the names. This adds the MIT
text, the copyright lines of the files that these builds compiled (ninja's own list, headers included), and the whole
notice of each of those files that is not MIT."""
import re, subprocess, sys
from pathlib import Path

MIT = re.compile(r'Permission is hereby granted, free of charge|SPDX-License-Identifier:\s*MIT|MIT License', re.I)
NAME = re.compile(r'(?:\b(?:SPDX-File)?copyright(?:Text:)?|©).*(?:\d{4}|©|\(c\)).*', re.I)
TERMS = re.compile(r'licen[cs]e|redistribut|permission|public domain|copyright', re.I)


def used_files(tree, build):
    """The files of the tree behind the objects in the build directory."""
    listed = subprocess.run(['ninja', '-C', str(build), '-t', 'deps'], check=True, capture_output=True, text=True).stdout
    tree, found = tree.resolve(), set()
    for line in listed.splitlines():
        if not line.startswith('    '): continue
        path = (build / line.strip()).resolve()
        if path.is_relative_to(tree) and not path.is_relative_to(build.resolve()) and path.is_file(): found.add(path)
    return sorted(found)


def notice(text):
    """The first comment of a source file that speaks of a license, or its first one, without the markers. A guard or a
    shader's #version can come before it."""
    blocks, lines, inside = [], [], False
    for line in text.lstrip('\ufeff').splitlines()[:400]:
        bare = line.strip()
        if not bare and not inside: continue
        if inside or bare.startswith('/*'):
            inside = '*/' not in (bare[2:] if bare.startswith('/*') else bare)
            lines.append(re.sub(r'^\s*(?:/\*+!?|\*+/|\*(?!/))?', '', re.sub(r'\*+/.*$', '', line)).rstrip())
        elif bare.startswith(('//', '#!')) or re.match(r'#\s+\S.*', bare) and not re.match(r'#\s*(?:if|ifdef|ifndef|define|include|pragma)\b', bare):
            lines.append(re.sub(r'^\s*(?://+|#+)\s?', '', line).rstrip())
        elif lines:
            blocks.append('\n'.join(lines).strip('\n'))
            lines = []
            if TERMS.search(blocks[-1]): break
    blocks.append('\n'.join(lines).strip('\n'))
    return next((block for block in blocks if TERMS.search(block)), blocks[0])


def write(tree, output, *builds):
    files = set()
    for build in builds:
        used = used_files(tree, build)
        if not used: sys.exit(f'{build}: ninja knows no compiled file of {tree}')
        files.update(used)
    files = sorted(files)
    names, others = {}, {}
    for path in files:
        text = notice(path.read_text(errors='replace'))
        for line in text.splitlines():
            if NAME.search(line): names.setdefault(re.sub(r'\s+', ' ', NAME.search(line).group(0)).strip(' .*'), None)
        if text and not MIT.search(text) and TERMS.search(text): others.setdefault(text, []).append(path.relative_to(tree.resolve()).as_posix())
    license = (tree / 'licenses/MIT').read_text()
    terms = license[license.index('Permission is hereby granted'):].strip()
    parts = [(tree / 'docs/license.rst').read_text().rstrip(), '', '',
             'Notices of the files in this driver', '===================================', '',
             'MIT License', '-----------', '', *sorted(names, key=str.lower), '', terms, '']
    for text, paths in sorted(others.items(), key=lambda item: item[1][0]):
        parts += [title := ', '.join(paths[:3]) + (f' and {len(paths) - 3} more' if len(paths) > 3 else ''), '-' * len(title), '', text, '']
    output.write_text('\n'.join(parts) + '\n')
    print(f'{output}: {len(files)} files, {len(names)} copyright lines, {len(others)} other notices')


if __name__ == '__main__':
    if len(sys.argv) < 4: sys.exit(__doc__)
    write(*map(Path, sys.argv[1:]))
