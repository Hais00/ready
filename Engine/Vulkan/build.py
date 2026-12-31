#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build the Khronos Vulkan headers and loader (v1.4.366) for macOS arm64 from source.

Ready's process uses this loader for every Vulkan driver it runs: the external GPU's Linux
driver (through the backend) and, on the Apple GPU, the Metal-based drivers.
usage: build.py --sources DIR --work DIR --output DIR
output: include/ (vulkan, vk_video), lib/libvulkan.1.dylib (install name @rpath/libvulkan.1.dylib)
"""
import argparse, hashlib, json, os, shutil, subprocess, sys, tarfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from download import download  # noqa: E402
MINIMUM_MACOS = '14.0'


def fetch(entry, directory):
    path = directory / entry['file']
    if not path.exists():
        download(entry['url'], path)
    if hashlib.sha256(path.read_bytes()).hexdigest() != entry['sha256']:
        raise SystemExit(f'{path}: sha256 does not match source.json')
    return path


def unpack(archive, work):
    with tarfile.open(archive) as contents:
        top = contents.getnames()[0].split('/')[0]
        if not (work / top).exists():
            contents.extractall(work, filter='tar')
    return work / top


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--sources', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    lock = json.loads((HERE / 'source.json').read_text())
    work, output = args.work.resolve(), args.output.resolve()
    work.mkdir(parents=True, exist_ok=True)
    headers = unpack(fetch(lock['headers'], args.sources), work)
    loader = unpack(fetch(lock['loader'], args.sources), work)
    common = ['-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_OSX_ARCHITECTURES=arm64',
              f'-DCMAKE_OSX_DEPLOYMENT_TARGET={MINIMUM_MACOS}']
    subprocess.run(['cmake', '-S', str(headers), '-B', str(work / 'headers-build'), *common,
                    f'-DCMAKE_INSTALL_PREFIX={output}'], check=True)
    subprocess.run(['cmake', '--install', str(work / 'headers-build')], check=True)
    subprocess.run(['cmake', '-S', str(loader), '-B', str(work / 'loader-build'), *common,
                    f'-DVULKAN_HEADERS_INSTALL_DIR={output}', '-DBUILD_TESTS=OFF', '-DBUILD_WSI_XCB_SUPPORT=OFF',
                    '-DBUILD_WSI_XLIB_SUPPORT=OFF', '-DBUILD_WSI_WAYLAND_SUPPORT=OFF'], check=True)
    subprocess.run(['cmake', '--build', str(work / 'loader-build')], check=True)
    built = next((work / 'loader-build/loader').glob('libvulkan.1.*.dylib'))
    (output / 'lib').mkdir(parents=True, exist_ok=True)
    target = output / 'lib/libvulkan.1.dylib'
    shutil.copy2(built, target)
    subprocess.run(['install_name_tool', '-id', '@rpath/libvulkan.1.dylib', str(target)], check=True)
    (output / 'lib/libvulkan.dylib').unlink(missing_ok=True)
    (output / 'lib/libvulkan.dylib').symlink_to('libvulkan.1.dylib')  # for Wine's configure (-lvulkan)
    print(f'vulkan: {output}')


if __name__ == '__main__':
    main()
