#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build a native Ready WebGL worker with pinned static shader tools."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tarfile
import tempfile

HERE = Path(__file__).resolve().parent


def tools(output):
    pins = json.loads((HERE / 'source.json').read_text())
    for name, spec in pins.items():
        archive = output / (name + '.tar.gz')
        src = output / (name + '-src')
        if not archive.is_file():
            url = spec['url'].replace('github.com/', 'codeload.github.com/') + '/tar.gz/' + spec['revision']
            with tempfile.TemporaryDirectory(dir=output) as temp:
                part = Path(temp) / 'archive'
                subprocess.run(['curl', '--fail', '--location', '--retry', '2', '--proto', '=https',
                                '--proto-redir', '=https', url, '-o', part], check=True)
                part.rename(archive)
        if hashlib.sha256(archive.read_bytes()).hexdigest() != spec['sha256']:
            raise ValueError(f'Unexpected digest for {archive}')
        if not src.is_dir():
            with tempfile.TemporaryDirectory(dir=output) as temp:
                with tarfile.open(archive, 'r:gz') as package:
                    package.extractall(temp, filter='data')
                tree, = Path(temp).iterdir()
                tree.rename(src)
        upstream = src / ('LICENSE.txt' if name == 'glslang' else 'LICENSE')
        if upstream.read_bytes().rstrip(b'\n') != (HERE / (name + '.txt')).read_bytes().rstrip(b'\n'):
            raise ValueError('Mismatched license for ' + name)
    for name, options, targets in [
        ('glslang', ['-DENABLE_OPT=OFF', '-DENABLE_HLSL=OFF', '-DGLSLANG_TESTS=OFF',
                     '-DENABLE_GLSLANG_BINARIES=OFF', '-DGLSLANG_ENABLE_INSTALL=OFF'],
         ['glslang', 'glslang-default-resource-limits']),
        ('spirv-tools', ['-DSPIRV_SKIP_TESTS=ON', '-DSPIRV_SKIP_EXECUTABLES=ON', '-DSPIRV_WERROR=OFF',
                         '-DSPIRV-Headers_SOURCE_DIR=' + str(output / 'spirv-headers-src')], ['SPIRV-Tools-static'])
    ]:
        tree = output / (name + '-build')
        subprocess.run(['cmake', '-S', output / (name + '-src'), '-B', tree, '-G', 'Ninja',
                        '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_OSX_DEPLOYMENT_TARGET=11.0', '-DBUILD_SHARED_LIBS=OFF',
                        *options], check=True)
        subprocess.run(['cmake', '--build', tree, '--target', *targets, '-j2'], check=True)


def build(output, headers):
    output = output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    tools(output)
    program = output / 'ReadyWebGL'
    includes = [headers, HERE.parents[1] / 'Host/DirectVulkan', output / 'glslang-src',
                output / 'glslang-build/include', output / 'spirv-tools-src/include', output / 'spirv-headers-src/include']
    libs = [output / 'glslang-build/glslang/libglslang.a',
            output / 'glslang-build/glslang/libglslang-default-resource-limits.a',
            output / 'spirv-tools-build/source/libSPIRV-Tools.a']
    subprocess.run(['xcrun', 'clang++', '-std=c++20', '-O2', '-arch', 'arm64', '-mmacosx-version-min=11.0',
                    '-Wall', '-Wextra', '-Werror', '-Wno-missing-field-initializers', '-fvisibility=hidden',
                    *(item for path in includes for item in ('-isystem', path)), HERE / 'ReadyWebGL.cpp', HERE / 'Program.cpp',
                    *libs, '-Wl,-dead_strip', '-Wl,-platform_version,macos,11.0,11.0', '-Wl,-no_fixup_chains', '-o', program], check=True)
    return program


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--vulkan', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    print(build(args.output, args.vulkan.resolve() / 'include'))
