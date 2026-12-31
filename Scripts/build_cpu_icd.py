#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build a pristine SwiftShader CPU reference, outside Ready, with networking denied."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import sys

from test_multiprocess import digest, offline, write_json

REVISION = 'f004bd69ef474cdfebe9a61ebffab4d1d906de93'
ORIGIN = 'https://github.com/google/swiftshader.git'
DRIVER = 'libvk_swiftshader.dylib'


def verify(directory, work):
    manifest = json.loads((directory / 'cpu-icd.json').read_text())
    path = directory / 'build' / DRIVER
    if manifest != dict(project=ORIGIN, revision=REVISION, arch='arm64', sha256=digest(path),
                        build=digest(Path(__file__)), modified=False):
        raise ValueError('CPU ICD provenance mismatch')
    offline(work, ['codesign', '--verify', '--strict', path])
    offline(work, ['lipo', path, '-verify_arch', 'arm64'])
    return path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', required=True, type=Path, help='local pinned SwiftShader checkout')
    parser.add_argument('--work', required=True, type=Path, help='new private build directory')
    parser.add_argument('--jobs', type=int, default=4)
    options = parser.parse_args()
    if sys.platform != 'darwin' or os.uname().machine != 'arm64' or options.jobs < 1:
        parser.error('This lab requires Apple Silicon and a positive job count')
    source = options.source.resolve(strict=True)
    work = options.work.resolve()
    if work.is_relative_to(source) or work.is_relative_to('/Users'):
        parser.error('Choose an output outside /Users and the checkout')
    work.mkdir(mode=0o700)
    env = {'GIT_NO_LAZY_FETCH': '1', 'GIT_OPTIONAL_LOCKS': '0', 'HOME': str(work)}
    def git(*args):
        return offline(work, ['git', '-C', source, *args], extra=env).stdout.strip()

    def pristine():
        if git('rev-parse', 'HEAD') != REVISION or git('status', '--porcelain', '--untracked-files=all'):
            raise ValueError('A clean copy at the pinned revision is required')

    pristine()
    target = work / 'build'
    print('Building pristine CPU Vulkan driver', flush=True)
    offline(work, ['cmake', '-S', source, '-B', target, '-G', 'Ninja',
                          '-DCMAKE_POLICY_VERSION_MINIMUM=3.5', '-DCMAKE_BUILD_TYPE=Release',
                          '-DSWIFTSHADER_BUILD_TESTS=OFF', '-DSWIFTSHADER_BUILD_BENCHMARKS=OFF',
                          '-DSWIFTSHADER_WARNINGS_AS_ERRORS=OFF', '-DCMAKE_OSX_ARCHITECTURES=arm64',
                          '-DCMAKE_CXX_FLAGS_RELEASE=-O2 -DNDEBUG', '-DCMAKE_C_FLAGS_RELEASE=-O2 -DNDEBUG'],
                   extra=env)
    offline(work, ['cmake', '--build', target, '--target', 'vk_swiftshader', '--parallel', str(options.jobs)],
                   extra=env, timeout=3600)
    pristine()
    write_json(work / 'cpu-icd.json', dict(project=ORIGIN, revision=REVISION, arch='arm64',
               sha256=digest(target / DRIVER), build=digest(Path(__file__)), modified=False))
    verify(work, work)
    print('ok software ICD, signature and receipt', flush=True)


if __name__ == '__main__':
    main()
