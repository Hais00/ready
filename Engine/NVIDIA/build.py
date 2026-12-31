#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build and stage the NVIDIA driver for the in-process engine.

From NVIDIA's AArch64 Linux package (source.json):
  - both kernel module flavours, open (default) and proprietary, compiled from the package's
    sources against the in-process kernel tree (Engine/Kernel);
  - the Mach-O glue the backend links: the kernel symbols the modules import
    (tools/generate_module_exports.py);
  - the user-space Vulkan/CUDA driver and the GSP firmware, copied unchanged (NVIDIA ships
    them as binaries; the licence is staged next to them).
From the x86-64 package of the same release: nvngx.dll and _nvngx.dll (DLSS under Wine).

usage: build.py --kernel-tree DIR --sources DIR --work DIR --output DIR [--jobs N]
output: modules/*.ko, glue/{module_glue_nvidia.S,module_branch_names_nvidia.c},
        lib/, firmware/nvidia/<version>/, ngx/, LICENSE, source/src (NVKMS API headers, for Engine/Backend)
"""
import argparse, hashlib, json, os, shutil, subprocess, sys, tarfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from download import download  # noqa: E402
FLAVOURS = {'kernel-open': '', 'kernel': '-prop'}
MODULES = ('nvidia', 'nvidia-modeset', 'nvidia-uvm', 'nvidia-drm')


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as handle:
        for block in iter(lambda: handle.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def fetch(entry, directory):
    path = directory / entry['file']
    if not path.exists():
        download(entry['url'], path)
    if 'sha256' in entry and sha256(path) != entry['sha256']:
        raise SystemExit(f'{path}: sha256 does not match source.json')
    return path


def extract(package, target):
    if (target / '.ready-extracted').exists():
        return target
    if target.exists():
        shutil.rmtree(target)
    subprocess.run(['sh', str(package), '--extract-only', '--target', str(target)], check=True,
                   stdout=subprocess.DEVNULL)
    (target / '.ready-extracted').write_text('ok\n')
    return target


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--kernel-tree', type=Path, required=True, help='built Engine/Kernel tree (work/tree)')
    parser.add_argument('--sources', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=os.cpu_count())
    args = parser.parse_args()
    lock = json.loads((HERE / 'source.json').read_text())
    work, output, tree = args.work.resolve(), args.output.resolve(), args.kernel_tree.resolve()
    version = lock['driver']['file'].split('-')[-1].removesuffix('.run')
    driver = extract(fetch(lock['driver'], args.sources), work / 'driver')

    llvm = Path(os.environ.get('READY_LLVM', '/opt/homebrew/opt/llvm@19/bin'))
    sdk = subprocess.run(['xcrun', '--show-sdk-path'], check=True, capture_output=True, text=True).stdout.strip()
    kbuild = ['gmake', f'-j{args.jobs}', '-C', str(tree), 'ARCH=lkl', f'CC={llvm}/clang-19 --target=aarch64-linux-gnu',
              f'HOSTCC={llvm}/clang-19 -isysroot {sdk}', f'HOSTCFLAGS=-I{HERE.parent / "Kernel/host-include"}',
              f'LD={shutil.which("ld.lld") or llvm / "ld.lld"}', f'AR={llvm}/llvm-ar', 'CLANG_TARGET_FLAGS_lkl=aarch64-linux-gnu',
              'LLVM=1', 'IGNORE_CC_MISMATCH=1', 'NV_SPECTRE_V2=0', 'KCFLAGS=-fno-pic', f'NV_KERNEL_SOURCES={tree}',
              f'NV_KERNEL_OUTPUT={tree}', f'NV_KERNEL_MODULES={" ".join(MODULES)}']
    env = dict(os.environ, PATH=f'{llvm}:{os.environ["PATH"]}')
    modules = output / 'modules'
    modules.mkdir(parents=True, exist_ok=True)
    built = []
    for flavour, tag in FLAVOURS.items():
        source = work / flavour
        if source.exists():
            shutil.rmtree(source)  # kernel-API probe results (conftest) belong to one kernel tree
        shutil.copytree(driver / flavour, source)
        for patch in lock.get('patches', []):  # Ready's local changes, recorded in source.json
            subprocess.run(['patch', '-p1', '--forward', '-d', str(source), '-i', str(HERE / patch)], check=True)
        subprocess.run(kbuild + [f'M={source}', 'modules'], check=True, env=env)
        for module in MODULES:
            target = modules / f'{module}-{version}{tag}.ko'
            shutil.copy2(source / f'{module}.ko', target)
            built.append(target)
    glue = output / 'glue'
    glue.mkdir(exist_ok=True)
    subprocess.run([sys.executable, str(HERE / 'tools/generate_module_exports.py'), str(tree / 'Module.symvers'),
                    str(glue / 'module_glue_nvidia.S'), *map(str, built),
                    '--branches', str(glue / 'module_branch_names_nvidia.c')], check=True, env=env)

    lib = output / 'lib'
    if lib.exists():
        shutil.rmtree(lib)
    lib.mkdir()
    for name in lock['libraries']:
        real = f'{name.split(".so")[0]}.so.{version}'
        shutil.copy2(driver / real, lib / real)
        if name != name.split('.so')[0]:  # soname link, as the user-space driver loads it
            (lib / name).symlink_to(real)
    firmware = output / 'firmware/nvidia' / version
    firmware.mkdir(parents=True, exist_ok=True)
    for name in lock['firmware']:
        shutil.copy2(driver / 'firmware' / name, firmware / name)
    # The driver's per-application settings, read by the user-space driver as on Linux
    # (/usr/share/nvidia in a Linux install): kept beside the libraries, read-only.
    share = output / 'share/nvidia'
    share.mkdir(parents=True, exist_ok=True)
    for name in lock.get('share', ()):
        shutil.copy2(driver / name, share / name)
    shutil.copy2(driver / 'LICENSE', output / 'LICENSE')

    headers = output / 'source'
    entry = lock['open-gpu-kernel-modules']
    if not all((headers / path).is_dir() for path in entry['paths']):
        with tarfile.open(fetch(entry, args.sources)) as contents:
            top = contents.getnames()[0].split('/')[0]
            members = [m for m in contents.getmembers()
                       if any(m.name.startswith(f'{top}/{path}/') for path in entry['paths'])]
            for member in members:
                member.name = member.name[len(top) + 1:]
            contents.extractall(headers, members=members, filter='tar')

    ngx = output / 'ngx'
    wanted = lock['ngx']['files']
    if not all((ngx / name).exists() and sha256(ngx / name) == digest for name, digest in wanted.items()):
        x86 = extract(fetch(lock['ngx'], args.sources), work / 'driver-x86_64')
        ngx.mkdir(exist_ok=True)
        for name, digest in wanted.items():
            shutil.copy2(x86 / name, ngx / name)
            if sha256(ngx / name) != digest:
                raise SystemExit(f'{name}: sha256 does not match source.json')
        shutil.rmtree(x86)  # 1 GB unpacked and 530 MB packed; only the two DLLs (hash-checked) are kept
        (args.sources / lock['ngx']['file']).unlink(missing_ok=True)
        (ngx / 'VERSION').write_text(f'NVIDIA NGX core for Wine, from {lock["ngx"]["file"]}\n')
    shutil.rmtree(driver)  # 1.1 GB unpacked: extracted again from the package when the modules are rebuilt
    print(f'nvidia: {output}')


if __name__ == '__main__':
    main()
