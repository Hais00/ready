#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Fetch the AMD GPU firmware from linux-firmware at the pinned commit (amdgpu/ only, sparse).

amdgpu asks for its firmware by name while it initialises the card; Ready's backend answers
from this directory (linux-gpu-profile.conf: amd.firmware).
usage: build.py --work DIR --output DIR      output: amdgpu/, LICENSES/LICENSE.amdgpu, WHENCE
"""
import argparse, json, shutil, subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    entry = json.loads((HERE / 'source.json').read_text())['linux-firmware']
    tree = args.work.resolve() / 'linux-firmware'
    git = ['git', '-C', str(tree)]
    if not (tree / '.git').exists():
        tree.mkdir(parents=True, exist_ok=True)
        subprocess.run(git + ['init', '--quiet'], check=True)
        subprocess.run(git + ['remote', 'add', 'origin', entry['git']], check=True)
    subprocess.run(git + ['sparse-checkout', 'set', '--no-cone', *entry['paths']], check=True)
    head = subprocess.run(git + ['rev-parse', '--verify', '--quiet', 'HEAD'], capture_output=True, text=True).stdout.strip()
    if head != entry['commit']:
        subprocess.run(git + ['fetch', '--quiet', '--depth', '1', '--filter=blob:none', 'origin', entry['commit']], check=True)
        subprocess.run(git + ['checkout', '--quiet', '--detach', 'FETCH_HEAD'], check=True)
    output = args.output.resolve()
    if output.exists():
        shutil.rmtree(output)
    output.mkdir(parents=True)
    for path in entry['paths']:
        source = tree / path
        (output / path).parent.mkdir(parents=True, exist_ok=True)
        (shutil.copytree if source.is_dir() else shutil.copy2)(source, output / path)
    print(f'firmware: {output}')


if __name__ == '__main__':
    main()
