#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Fetch the pinned llvm-mingw toolchain (PE compilers for aarch64, ARM64EC, x86-64 and i686), used by
Engine/Wine, Engine/FEX and Engine/Windows.
usage: build.py --sources DIR --output DIR      (output/bin/<triple>-w64-mingw32-clang, ...)
"""
import argparse, hashlib, json, shutil, sys, tarfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from download import download  # noqa: E402


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--sources', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    entry = json.loads((HERE / 'source.json').read_text())['llvm-mingw']
    output = args.output.resolve()
    if (output / 'bin').is_dir() and (output / '.ready-sha256').read_text().strip() == entry['sha256']:
        return
    archive = args.sources.resolve() / entry['file']
    if not archive.exists():
        download(entry['url'], archive)
    digest = hashlib.sha256()
    with open(archive, 'rb') as handle:
        for block in iter(lambda: handle.read(1 << 20), b''):
            digest.update(block)
    if digest.hexdigest() != entry['sha256']:
        raise SystemExit(f'{archive}: sha256 does not match source.json')
    if output.exists():
        shutil.rmtree(output)
    output.parent.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive) as contents:
        top = contents.getnames()[0].split('/')[0]
        contents.extractall(output.parent, filter='tar')
    (output.parent / top).rename(output)
    (output / '.ready-sha256').write_text(entry['sha256'] + '\n')
    print(f'toolchain: {output}')


if __name__ == '__main__':
    main()
