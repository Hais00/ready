#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""DXVK's reusable descriptor sets: what the card finds at the offset of each draw is what the draw needs.

usage: descriptor_sets.py --tree DXVK_SOURCE --work DIR
The tree is DXVK with Ready's patches applied (source.json). Compiles its descriptor heap for this Mac, with
buffers that are plain memory, and runs descriptor_sets.cpp. No GPU and no Wine is used.
"""
import argparse, shutil, subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--tree', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True)
    # Next to the copies, the headers they include are the ones below and not DXVK's own.
    for name in ('dxvk_descriptor_heap.h', 'dxvk_descriptor_heap.cpp'):
        shutil.copyfile(args.tree / 'src/dxvk' / name, args.work / name)
    for name in ('dxvk_buffer.h', 'dxvk_descriptor_info.h', 'dxvk_device.h', 'dxvk_pipelayout.h'):
        (args.work / name).write_text('#include "test.h"\n')
    text = (HERE / 'descriptor_sets.cpp').read_text()
    header, test = text.split('// ==== test ====\n')
    (args.work / 'test.h').write_text('#pragma once\n' + header)
    (args.work / 'test.cpp').write_text(test)
    program = args.work / 'descriptor_sets'
    subprocess.run(['xcrun', 'clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-fsanitize=address,undefined',
                    '-o', program, args.work / 'test.cpp', args.work / 'dxvk_descriptor_heap.cpp'], check=True)
    raise SystemExit(subprocess.run([program], stdin=subprocess.DEVNULL, timeout=600).returncode)


if __name__ == '__main__':
    main()
