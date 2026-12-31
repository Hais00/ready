#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build the in-process Linux kernel library (liblkl.a) from source.

1. prepare: assemble the tree from the pinned archives (tools/prepare.py), once.
2. Kbuild: an in-tree ELF build for aarch64 (clang + ld.lld), which also builds the
   Module.symvers that the NVIDIA modules link against.
3. export-profile: capture the object list, configuration and generated headers.
4. darwin/build.py: recompile that profile as a Mach-O arm64 static library.

usage: build.py --sources DIR --work DIR --output DIR [--jobs N]
  --sources  holds the two archives named in source.json (downloaded if missing)
  --work     keeps the kernel tree (tree/) and the Darwin objects (darwin/) between builds
  --output   receives lib/liblkl.a, include/ and the profile/
"""
import argparse, json, os, shutil, subprocess, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from download import download  # noqa: E402


def tool(name, *candidates):
    for candidate in candidates:
        if candidate and Path(candidate).is_file():
            return candidate
    found = shutil.which(name)
    if not found:
        raise SystemExit(f'{name} not found: install Homebrew llvm@19 and lld')
    return found


def fetch(entry, directory):
    path = directory / entry['file']
    if not path.exists():
        download(entry['url'], path)
    return path


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--sources', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=os.cpu_count())
    args = parser.parse_args()
    lock = json.loads((HERE / 'source.json').read_text())
    llvm = Path(os.environ.get('READY_LLVM', '/opt/homebrew/opt/llvm@19/bin'))
    clang = tool('clang-19', str(llvm / 'clang-19'))
    llvm_ar = tool('llvm-ar', str(llvm / 'llvm-ar'))
    lld = tool('ld.lld', '/opt/homebrew/bin/ld.lld', str(llvm / 'ld.lld'))
    sdk = subprocess.run(['xcrun', '--show-sdk-path'], check=True, capture_output=True, text=True).stdout.strip()

    tree = (args.work / 'tree').resolve()
    stamp = tree / '.ready-prepared'
    if not stamp.exists():
        if tree.exists():
            shutil.rmtree(tree)
        subprocess.run([sys.executable, str(HERE / 'tools' / 'prepare.py'),
                        '--lkl-archive', str(fetch(lock['lkl'], args.sources)),
                        '--linux-archive', str(fetch(lock['linux'], args.sources)), str(tree)], check=True)
        stamp.write_text('ok\n')
    # Also update a prepared tree from before the host hotplug interface.
    event = tree / "drivers/gpu/drm/drm_client_event.c"
    if "ready_lkl_drm_hotplug_generation" not in event.read_text():
        subprocess.run(["git", "apply", "--unidiff-zero", str(HERE / "drm-hotplug.patch")],
                       cwd=tree, env=dict(os.environ, GIT_CEILING_DIRECTORIES=str(tree.parent)), check=True)
        if "ready_lkl_drm_hotplug_generation" not in event.read_text():
            raise SystemExit("Failed to install the LKL DRM hotplug observer")
    # Same for trees from before the exportable reserve.
    if not (tree / "arch/lkl/mm/export.c").exists():
        subprocess.run(["git", "apply", str(HERE / "export-reserve.patch")], cwd=tree,
                       env=dict(os.environ, GIT_CEILING_DIRECTORIES=str(tree.parent)), check=True)
    # And for trees from before the address spaces of client processes.
    if not (tree / "arch/lkl/mm/client_mm.c").exists():
        subprocess.run(["git", "apply", str(HERE / "client-mm.patch")], cwd=tree,
                       env=dict(os.environ, GIT_CEILING_DIRECTORIES=str(tree.parent)), check=True)
    # And for trees whose memory barriers were only the compiler's.
    if not (tree / "arch/lkl/include/asm/barrier.h").exists():
        subprocess.run(["git", "apply", str(HERE / "host-barriers.patch")], cwd=tree,
                       env=dict(os.environ, GIT_CEILING_DIRECTORIES=str(tree.parent)), check=True)
    for name in ('kernel.config',):  # keep the configuration in step with the checkout
        if (HERE / name).read_bytes() != (tree / '.config').read_bytes():
            shutil.copyfile(HERE / name, tree / '.config')

    env = dict(os.environ, PATH=f'{llvm}:{os.environ["PATH"]}')
    kbuild = ['gmake', f'-j{args.jobs}', '-C', str(tree), 'ARCH=lkl', f'CC={clang} --target=aarch64-linux-gnu',
              f'HOSTCC={clang} -isysroot {sdk}', f'HOSTCFLAGS=-I{HERE / "host-include"}', f'LD={lld}',
              f'AR={llvm_ar}', 'CLANG_TARGET_FLAGS_lkl=aarch64-linux-gnu', 'LLVM=1']
    subprocess.run(kbuild + ['olddefconfig'], check=True, env=env)
    subprocess.run(kbuild + ['all'], check=True, env=env)
    # LKL's own install target puts lkl.o and the exported headers under tools/lkl, where the profile export reads them.
    subprocess.run(kbuild + [f'INSTALL_PATH={tree / "tools/lkl"}', 'install'], check=True, env=env)

    output = args.output.resolve()
    profile = output / 'profile'
    if profile.exists():
        shutil.rmtree(profile)
    subprocess.run([sys.executable, str(tree / 'tools/lkl/darwin/export-profile.py'), '--prepared', str(tree),
                    '--llvm-ar', llvm_ar, '--output', str(profile)], check=True, env=env)
    subprocess.run([sys.executable, 'darwin/build.py', '--clang', clang, '--arch', 'arm64', '--jobs', str(args.jobs),
                    '--incremental', '--profile', str(profile), '--work', str((args.work / 'darwin').resolve()),
                    '--output', str(output / 'lkl')], check=True, cwd=tree / 'tools/lkl', env=env)
    print(f'kernel library: {output / "lkl"}')


if __name__ == '__main__':
    main()
