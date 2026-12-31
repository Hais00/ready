#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the patched vkd3d-proton submission and upload code with simulated watch pages and GPU memory.

usage: upload_ranges.py --tree VKD3D_SOURCE --work DIR
Uses the generated recipe tree. No Wine, adapter or Vulkan loader is needed.
"""
import argparse
import os
import platform
import subprocess
import tempfile
from pathlib import Path


def section(path, start, stop):
    source = path.read_text()
    begin = source.index(start)
    return source[begin:source.index(stop, begin)]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--tree', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(exist_ok=True, parents=True)
    tree = args.tree.resolve()
    lib = tree / 'libs/vkd3d'
    memory = lib / 'memory.c'
    private = lib / 'vkd3d_private.h'
    with tempfile.TemporaryDirectory(dir=args.work) as tmp:
        tmp = Path(tmp)
        # Keep the actual cache state, watch loop, transfer packing and multi-list
        # decision from the pinned tree. Replace OS calls and Vulkan submission.
        (tmp / 'state.h').write_text(
            section(private, 'struct vkd3d_upload_page\n{', 'void vkd3d_memory_transfer_queue_cleanup('))
        (tmp / 'upload.h').write_text(
            section(memory, '#if defined(__arm64ec__)', 'static bool vkd3d_memory_transfer_queue_wait_semaphore(')
            + section(memory, '#define VKD3D_UPLOAD_BYTES ', '\n#endif\n\nHRESULT vkd3d_memory_transfer_queue_flush(')
            + section(lib / 'command.c', 'static void d3d12_command_list_reset_state(',
                      'void d3d12_command_list_invalidate_all_state(')
            + section(lib / 'command.c', 'static inline struct d3d12_command_list *d3d12_command_list_untracked_reads(',
                      'static void STDMETHODCALLTYPE d3d12_command_list_DrawInstanced(')
            + section(lib / 'command.c', 'static void d3d12_command_list_track_upload_copy(',
                      'static void STDMETHODCALLTYPE d3d12_command_list_CopyBufferRegion(')
            + section(lib / 'command.c', 'static HRESULT d3d12_command_queue_flush_transfers(',
                      'VKD3D_METHODENTRY(void) d3d12_command_queue_ExecuteCommandLists('))
        flags = ['-std=c11', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                 '-fno-sanitize-recover=all', '-I', tmp, '-I', lib, '-I', tree / 'include/private',
                 '-I', tree / 'khronos/Vulkan-Headers/include']
        test = Path(__file__).with_suffix('.c')
        for variant in (['portable', 'neon'] if platform.machine() == 'arm64' else ['portable']):
            options = ['-DTEST_UPLOAD_NEON'] if variant == 'neon' else []
            subprocess.run([os.environ.get('CC', 'cc'), *flags, *options, test, '-o', tmp / variant], check=True)
            subprocess.run([tmp / variant], check=True, timeout=120)


if __name__ == '__main__':
    main()
