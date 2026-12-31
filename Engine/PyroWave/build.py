#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build PyroWave for the in-process engine, from source.

  libpyrowave-shared.1.dylib  encoder: Vulkan, runs on the external GPU inside Ready's process
  ReadyPyrowave.dylib         decoder: Metal, shows the frames in the Mac window
  pyrowave.h, ReadyPyrowaveDecoder.h

The revisions pinned below (PYROWAVE, GRANITE), with local MIT patches:
pyrowave-split-encode.patch (scaler and encoder recorded into separate command buffers, so the
presenter can overlap them), pyrowave-bounded-readback.patch (read back only this frame's
budget even after bitrate changes), pyrowave-prepared-metal.patch (decode directly from prepared
buffers), pyrowave-quant-scratch.patch (size the pre-rate-control buffers by block layout),
and granite-macos-timer.patch (Darwin has no clock_nanosleep).
usage: build.py --work DIR --output DIR [--jobs N]
"""
import argparse, hashlib, os, shutil, subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
PYROWAVE = ('https://github.com/Themaister/pyrowave.git', 'a32b05e03d70826b19d4d11ff74fe166ed74371b')
GRANITE = ('https://github.com/Themaister/Granite.git', '53090429539bf3404250d18fe58db971f0907c04')
GRANITE_SUBMODULES = ('third_party/volk', 'third_party/khronos/vulkan-headers')
PYROWAVE_PATCHES = ('pyrowave-split-encode.patch', 'pyrowave-bounded-readback.patch',
                    'pyrowave-prepared-metal.patch', 'pyrowave-quant-scratch.patch')
GRANITE_PATCHES = ('granite-macos-timer.patch',)
MINIMUM_MACOS = '14.0'


def checkout(path, remote, revision, patches, submodules=()):
    """Cache pinned trees, including the patches applied to each one."""
    stamp = path / '.ready-patched'
    git = ['git', '-C', str(path)]
    if not (path / '.git').is_dir():
        path.mkdir(parents=True, exist_ok=True)
        subprocess.run(git + ['init', '--quiet'], check=True)
    head = subprocess.run(git + ['rev-parse', '--verify', '--quiet', 'HEAD'],
                          capture_output=True, text=True, check=False).stdout.strip()
    if not head:
        subprocess.run(git + ['fetch', '--quiet', '--depth', '1', remote, revision], check=True)
        subprocess.run(git + ['checkout', '--quiet', '--detach', 'FETCH_HEAD'], check=True)
        head = subprocess.check_output(git + ['rev-parse', 'HEAD'], text=True).strip()
    if head != revision:
        raise SystemExit(f'Expected {revision} in {path}, got {head}. Use a fresh --work directory.')

    # Older recipes left an "ok" stamp regardless of the patches in the tree.
    # Accept that cache only if its diff matches the original, single patch.
    inputs = [HERE / patch for patch in patches]
    signature = revision + ''.join(' ' + hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs)
    cached = stamp.read_text().splitlines() if stamp.is_file() else []
    diff = subprocess.check_output(git + ['diff', '--binary', '--no-ext-diff', 'HEAD'])
    if cached == [signature, hashlib.sha256(diff).hexdigest()]:
        return
    if diff:
        if not ((cached == ['ok'] and diff == inputs[0].read_bytes()) or
                (len(cached) == 2 and cached[1] == hashlib.sha256(diff).hexdigest())):
            raise SystemExit(f'Unexpected changes in {path}. Use a fresh --work directory.')
        subprocess.run(git + ['apply', '--reverse'], input=diff, check=True)
    if submodules:
        subprocess.run(git + ['submodule', 'update', '--quiet', '--init', '--depth', '1',
                              '--', *submodules], check=True)
    subprocess.run(git + ['apply', *map(str, inputs)], check=True)
    diff = subprocess.check_output(git + ['diff', '--binary', '--no-ext-diff', 'HEAD'])
    stamp.write_text(signature + '\n' + hashlib.sha256(diff).hexdigest() + '\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=os.cpu_count())
    args = parser.parse_args()
    work, output = args.work.resolve(), args.output.resolve()
    source = work / 'pyrowave'
    checkout(source, *PYROWAVE, PYROWAVE_PATCHES)
    granite = source / 'Granite'
    checkout(granite, *GRANITE, GRANITE_PATCHES, GRANITE_SUBMODULES)

    build = work / 'build'
    subprocess.run(['cmake', '-S', str(source), '-B', str(build), '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
                    '-DCMAKE_OSX_ARCHITECTURES=arm64', f'-DCMAKE_OSX_DEPLOYMENT_TARGET={MINIMUM_MACOS}',
                    '-DPYROWAVE_DEVEL=OFF', '-DPYROWAVE_UTILS=OFF'], check=True)
    subprocess.run(['cmake', '--build', str(build), '--target', 'pyrowave-shared', '--parallel', str(args.jobs)], check=True)
    output.mkdir(parents=True, exist_ok=True)
    library = next(build.glob('libpyrowave-shared.*.dylib'))
    shutil.copy2(library, output / 'libpyrowave-shared.1.dylib')
    subprocess.run(['install_name_tool', '-id', '@rpath/libpyrowave-shared.1.dylib', str(output / 'libpyrowave-shared.1.dylib')],
                   check=True)
    shutil.copy2(source / 'pyrowave.h', output / 'pyrowave.h')
    shutil.copy2(ROOT / 'NativeEmbedding/ReadyPyrowaveDecoder.h', output / 'ReadyPyrowaveDecoder.h')
    subprocess.run(['xcrun', '--sdk', 'macosx', 'clang++', '-std=c++17', '-O3', '-fobjc-arc', '-fvisibility=hidden',
                    '-arch', 'arm64', f'-mmacosx-version-min={MINIMUM_MACOS}', '-dynamiclib',
                    '-Wl,-install_name,@rpath/ReadyPyrowave.dylib', f'-I{source / "metal"}',
                    str(ROOT / 'NativeEmbedding/ReadyPyrowaveDecoder.mm'), str(source / 'metal/pyrowave_common.mm'),
                    str(source / 'metal/pyrowave_decoder.mm'), str(source / 'metal/pyrowave_bitstream.cpp'),
                    '-framework', 'Foundation', '-framework', 'Metal', '-framework', 'IOSurface',
                    '-o', str(output / 'ReadyPyrowave.dylib')], check=True)
    for name, path in (('Pyrowave-LICENSE.txt', source / 'LICENSE'), ('Pyrowave-Granite-LICENSE.txt', granite / 'LICENSE'),
                       ('Pyrowave-volk-LICENSE.txt', granite / 'third_party/volk/LICENSE.md')):
        shutil.copy2(path, output / name)
    print(f'pyrowave: {output}')


if __name__ == '__main__':
    main()
