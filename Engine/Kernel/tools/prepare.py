#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Assemble the in-process kernel source tree from the pinned archives.

Takes the files in files-lkl.txt from the Darwin LKL fork archive and those in
files-linux.txt from the Linux 7.3.8 archive (both checked against Engine/Kernel/source.json),
applies ready-lkl.patch and installs the build configuration as .config.
usage: prepare.py --lkl-archive A --linux-archive B DESTINATION
"""
import argparse, hashlib, json, shutil, subprocess, tarfile
from pathlib import Path

HERE = Path(__file__).resolve().parent.parent


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as handle:
        for block in iter(lambda: handle.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def extract(archive, names, destination):
    wanted = set(names)
    with tarfile.open(archive, 'r|*') as contents:
        prefix = None
        for member in contents:
            if prefix is None:
                prefix = member.name.split('/')[0] + '/'
            rel = member.name[len(prefix):]
            if rel not in wanted or not member.isfile():
                continue
            target = destination / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            with contents.extractfile(member) as source, open(target, 'wb') as out:
                shutil.copyfileobj(source, out)
            target.chmod(0o755 if member.mode & 0o111 else 0o644)
            wanted.discard(rel)
    if wanted:
        raise SystemExit(f'{archive}: {len(wanted)} listed files missing, e.g. {sorted(wanted)[:3]}')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--lkl-archive', type=Path, required=True)
    parser.add_argument('--linux-archive', type=Path, required=True)
    parser.add_argument('destination', type=Path)
    args = parser.parse_args()
    lock = json.loads((HERE / 'source.json').read_text())
    for key, archive in (('lkl', args.lkl_archive), ('linux', args.linux_archive)):
        if sha256(archive) != lock[key]['sha256']:
            raise SystemExit(f'{archive}: sha256 does not match source.json ({key})')
    destination = args.destination.resolve()
    if destination.exists() and any(destination.iterdir()):
        raise SystemExit(f'destination is not empty: {destination}')
    destination.mkdir(parents=True, exist_ok=True)
    extract(args.lkl_archive, (HERE / 'files-lkl.txt').read_text().split(), destination)
    extract(args.linux_archive, (HERE / 'files-linux.txt').read_text().split(), destination)
    subprocess.run(['patch', '-p1', '--quiet', '--forward', '-d', str(destination), '-i', str(HERE / 'ready-lkl.patch')],
                   check=True)
    shutil.copyfile(HERE / 'kernel.config', destination / '.config')
    print(f'prepared {destination}')


if __name__ == '__main__':
    main()
