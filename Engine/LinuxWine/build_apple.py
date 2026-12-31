#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the optional in-process Apple DXMT transport from the pinned Neptune sources."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile

HERE = Path(__file__).resolve().parent
LIBRARY = 'libReadyLinuxApple.dylib'
SOURCE = HERE / 'apple/ReadyNeptune.inc'


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def fetch(work, stage, key, source):
    archive = work / (key + '-' + source['sha256'])
    if not archive.exists():
        temporary = stage / f'{key}.download'
        subprocess.run(['curl', '--fail', '--location', '--silent', '--show-error', '--proto', '=https',
                        '--proto-redir', '=https', '--connect-timeout', '30', '--speed-limit', '1000', '--speed-time', '60',
                        '--retry', '6', '--output', temporary, source['url']], check=True)
        if digest(temporary) != source['sha256']:
            raise SystemExit('unexpected archive digest for ' + key)
        temporary.replace(archive)
    if archive.is_symlink() or digest(archive) != source['sha256']:
        raise SystemExit('unverified local archive for ' + key)
    with tarfile.open(archive) as source_file:
        expected = ('neptune-' if key == 'neptune' else 'libepoxy-') + source['ref']
        members = []
        for item in source_file.getmembers():
            path = Path(item.name)
            if not path.is_relative_to(expected) or '..' in path.parts:
                raise ValueError('unexpected source archive path')
            # Use only the host renderer. The existing pinned Windows DLLs
            # and DXMT binary come from the separate Voile graphics receipt.
            if key == 'neptune' and len(path.parts) > 1 and path.parts[1] not in ('virglrenderer', 'LICENSE', 'README.md'):
                continue
            members.append(item)
        source_file.extractall(stage, members=members, filter='data')
    return stage / expected


def python_modules(work):
    """What the renderer's code generators import, for these commands only."""
    modules = work / 'python'
    if not modules.is_dir():
        with tempfile.TemporaryDirectory(dir=work) as name:
            fresh = Path(name) / 'python'
            subprocess.run([sys.executable, '-m', 'pip', 'install', '--quiet', '--no-deps', '--no-compile', '--target', fresh,
                            '--require-hashes', '--requirement', HERE.parent / 'RADV/python-requirements.txt'], check=True)
            fresh.rename(modules)
    return dict(os.environ, PYTHONPATH=str(modules), PYTHONDONTWRITEBYTECODE='1')


def build(work, stage, jobs):
    lock = json.loads((HERE / 'source.json').read_text())['apple']
    neptune = fetch(work, stage, 'neptune', lock['neptune'])
    epoxy = fetch(work, stage, 'epoxy', lock['epoxy'])
    renderer = neptune / 'virglrenderer'
    for filename, expected in lock['patches'].items():
        patch = HERE / 'patches' / filename
        if digest(patch) != expected:
            raise SystemExit('unexpected source overlay for ' + filename)
        subprocess.run(['git', 'apply', '--no-index', patch], cwd=renderer, check=True)
    shutil.copyfile(SOURCE, renderer / 'vtest' / SOURCE.name)
    env = python_modules(work)
    prefix = stage / 'prefix'
    output = stage / 'build'
    flags = ['--prefix', prefix, '--buildtype', 'release', '--wrap-mode', 'nodownload', '-Ddefault_library=static']
    subprocess.run(['meson', 'setup', stage / 'epoxy', epoxy, *flags, '-Dtests=false', '-Dglx=no',
                    '-Degl=no', '-Dx11=false'], check=True)
    subprocess.run(['ninja', '-C', stage / 'epoxy', '-j', str(jobs), 'install'], check=True)
    subprocess.run(['meson', 'setup', output, renderer, *flags, '--pkg-config-path', prefix / 'lib/pkgconfig',
                    '-Dneptune=true', '-Dvenus=false', '-Dvtest=true', '-Drender-server-mode=thread',
                    '-Drender-server-worker=thread', '-Dtests=false', '-Dcheck-gl-errors=false'], check=True, env=env)
    libraries = ['src/libvirglrenderer.a', 'src/libvirgl.a', 'src/gallium/libgallium.a', 'src/mesa/libmesa.a']
    subprocess.run(['ninja', '-C', output, '-j', str(jobs), 'vtest/libvtest.a', *libraries], check=True, env=env)
    binary = stage / LIBRARY
    subprocess.run(['/usr/bin/clang', '-dynamiclib', '-arch', 'arm64', '-Wl,-dead_strip',
                    '-Wl,-install_name,@rpath/' + LIBRARY, '-Wl,-exported_symbol,_ready_neptune_start_v1',
                    '-Wl,-exported_symbol,_ready_neptune_stop_v1', '-Wl,-force_load,vtest/libvtest.a',
                    *libraries, prefix / 'lib/libepoxy.a', '-framework', 'Metal', '-framework', 'Foundation',
                    '-o', binary], cwd=output, check=True)
    linked = subprocess.check_output(['otool', '-L', binary], text=True).splitlines()[2:]
    if not linked or not all(line.strip().startswith(('/System/Library/', '/usr/lib/')) for line in linked):
        raise SystemExit('unpackaged Apple renderer dependency')
    notices = stage / 'apple-NOTICE'
    copyrights = set()
    for path in renderer.rglob('*'):
        if path.suffix in ('.h', '.c', '.m', '.cpp'):
            for line in path.read_text(errors='replace').splitlines()[:50]:
                if 'copyright' in line.lower() and any(ch.isdigit() for ch in line):
                    copyrights.add(line.strip(' \t/*'))
    with notices.open('w') as stream:
        stream.write('Ready Apple transport · GPL-3.0-only\n')
        stream.write(json.dumps(lock, indent=2) + '\n')
        stream.write('\n'.join(sorted(copyrights)) + '\n\n')
        for path in (neptune / 'README.md', renderer / 'COPYING', epoxy / 'COPYING', neptune / 'LICENSE'):
            stream.write(path.read_text() + '\n\n')
    receipt = {'apple': lock, 'sha256': digest(binary), 'noticeSHA256': digest(notices),
               'adapterSHA256': digest(SOURCE)}
    (stage / 'apple.json').write_text(json.dumps(receipt, indent=2) + '\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=4, choices=range(1, 17), metavar='1–16')
    args = parser.parse_args()
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=work, prefix='ready-apple-') as name:
        stage = Path(name)
        build(work, stage, args.jobs)
        for file in (LIBRARY, 'apple-NOTICE', 'apple.json'):
            with tempfile.NamedTemporaryFile(dir=output, delete=False) as copy:
                target = Path(copy.name)
            try:
                shutil.copy2(stage / file, target)
                os.replace(target, output / file)
            finally:
                target.unlink(missing_ok=True)
    print(output / LIBRARY)


if __name__ == '__main__':
    main()
