#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build ReadyRecorder, the program that records the monitor of an external card.

    build.py --vulkan DIR --output DIR

--vulkan is the output of Engine/Vulkan (include/). The program goes into Contents/MacOS of an
app that has the shared owner of the card (Engine/Host/build.py --shared-gpu does it, and
Scripts/build_ready.py --recorder for an engine that is reused). It opens libvulkan.1.dylib and
ReadyGPUClient.dylib of that app by itself and links nothing but the system.

DIR receives ReadyRecorder and its receipt ReadyRecorder.json.
"""
import argparse, hashlib, json, subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
NAME = 'ReadyRecorder'
HEADERS = (HERE, HERE.parent / 'DirectVulkan', ROOT / 'Engine/Backend/SharedLKL')
SOURCES = ('ReadyRecorder.cpp', 'RecorderDevice.cpp', 'RecorderPicture.cpp', 'RecorderLimits.cpp', 'RecorderParameters.cpp',
           'RecorderVulkanVideo.cpp', 'RecorderVaApi.cpp')
# The card's Linux driver uses x18. macOS preserves that register only for programs linked as for macOS 11.
LINK = ('-Wl,-dead_strip', '-Wl,-platform_version,macos,11.0,11.0', '-Wl,-no_fixup_chains')
WARNINGS = ('-Wall', '-Wextra', '-Werror', '-Wno-missing-field-initializers', '-Wno-missing-designated-field-initializers')


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def sources():
    """What a receipt names: every file here that is part of the program."""
    return {path.name: digest(path) for path in sorted([*HERE.glob('*.cpp'), *HERE.glob('*.h')])}


def compile_program(output, headers, *, extra=(), more=(), system=()):
    """`more` are further sources (the tests' encoder), `system` further flags for all of them."""
    includes = [item for path in HEADERS for item in ('-I', str(path))]
    subprocess.run(['/usr/bin/xcrun', 'clang++', '-arch', 'arm64', '-std=c++20', '-O2', '-mmacosx-version-min=11.0',
                    '-fvisibility=hidden', *WARNINGS, *system, *includes, '-isystem', str(headers), *extra,
                    *[str(HERE / name) for name in SOURCES], *map(str, more), *LINK, '-o', str(output)], check=True)


def build(output, headers):
    """The program in the folder `output`, unsigned but for the linker's ad hoc signature."""
    output.mkdir(parents=True, exist_ok=True)
    program = output / NAME
    compile_program(program, headers)
    linked = subprocess.run(['/usr/bin/otool', '-L', str(program)], check=True, capture_output=True, text=True).stdout
    for line in linked.splitlines()[1:]:
        if not line.strip().startswith(('/usr/lib/', '/System/')):
            raise SystemExit(f'{NAME} links {line.strip()}')
    (output / (NAME + '.json')).write_text(json.dumps(
        {'schema': 1, 'sha256': digest(program), 'sources': sources()}, indent=2, sort_keys=True) + '\n')
    return program


def verify(folder):
    """The program of `folder`, if its receipt says it is this checkout's."""
    program, receipt = folder / NAME, folder / (NAME + '.json')
    if any(path.is_symlink() or not path.is_file() for path in (program, receipt)):
        raise ValueError(f'Expected {NAME} and its receipt in {folder}')
    if json.loads(receipt.read_text()) != {'schema': 1, 'sha256': digest(program), 'sources': sources()}:
        raise ValueError(f'{NAME} does not match its receipt or these sources. Run Engine/Host/Recording/build.py')
    return program, receipt


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--vulkan', type=Path, required=True, help='Engine/Vulkan output (include/)')
    parser.add_argument('--output', type=Path, required=True, help='folder that receives the program and its receipt')
    args = parser.parse_args()
    print(build(args.output.resolve(), args.vulkan.resolve() / 'include'))
