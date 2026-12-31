#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Collect notices for the macOS ARM64 Cargo dependency graph."""
import json
from pathlib import Path
import subprocess

HERE = Path(__file__).resolve().parent


def collect():
    metadata = json.loads(subprocess.check_output(
        ['cargo', 'metadata', '--locked', '--format-version', '1', '--filter-platform', 'aarch64-apple-darwin'],
        cwd=HERE))
    blocks = {}
    manifest = ['ReadyWebGPU dependencies on macOS ARM64', '',
                'Sources and checksums are pinned in Cargo.lock. The numbered texts below come from the corresponding crates.',
                'Where an alternative is offered Ready uses the Apache-2.0 license. Other notices are preserved.', '']
    apache = next(Path(pkg['manifest_path']).parent / 'LICENSE.APACHE'
                  for pkg in metadata['packages'] if pkg['name'] == 'wgpu')
    for package in sorted(metadata['packages'], key=lambda p: (p['name'], p['version'])):
        if not package['source']:
            continue
        folder = Path(package['manifest_path']).parent
        files = sorted(p for p in folder.iterdir() if p.is_file()
                       and p.name.lower().startswith(('license', 'licence', 'notice', 'copyright', 'copying')))
        if not files and 'Apache-2.0' in package['license']:
            files = [apache]
        if not files and package['license'] != 'CC0-1.0':
            raise RuntimeError('No license text for ' + package['name'])
        labels = []
        for f in files:
            text = '\n'.join(line.rstrip() for line in f.read_text().strip().splitlines())
            index = blocks.setdefault(text, len(blocks) + 1)
            labels.append(f'{f.name} [{index}]')
        manifest += [f"{package['name']} {package['version']}  {package['license']}",
                     f"https://crates.io/crates/{package['name']}/{package['version']}",
                     ', '.join(labels) if labels else 'https://creativecommons.org/publicdomain/zero/1.0/legalcode', '']
    for text, i in blocks.items():
        manifest += [f'[{i}]', text, '']
    (HERE / 'notices.txt').write_text('\n'.join(manifest))


if __name__ == '__main__':
    collect()
