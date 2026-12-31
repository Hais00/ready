#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the Windows-side graphics libraries from source with llvm-mingw (the toolchain of Engine/Wine):
DXVK (D3D8-11, DXGI), vkd3d-proton (D3D12) and dxvk-nvapi, for x86-64 and 32-bit x86 games. The 64-bit ones are
built twice: ARM64EC for Ready's own Wine, where they run without the translator, x86-64 for the Linux Wine.

usage: build.py --mingw DIR --work DIR --output DIR [--jobs N]
output: dxvk/{arm64ec,x64,x32}, vkd3d-proton/{arm64ec,x64,x32}, nvapi/{arm64ec,x64,x32} with each project's LICENSE
and VERSION,
amdxc64/x64 (Ready's own shim for AMD's Anti-Lag 2), ready-xinput/x64 (Ready's XInput for the Linux x86-64 Wine)
"""
import argparse, hashlib, json, os, shutil, subprocess, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ARCHES = {'arm64ec': ('arm64ec', 'aarch64'), 'x64': ('x86_64', 'x86_64'), 'x32': ('i686', 'x86')}
CPU = {'arm64ec': ['-mcpu=apple-m1']}  # every Mac that runs Ready


def cross_file(mingw, triple, family, path):
    tools = {'c': 'clang', 'cpp': 'clang++', 'ar': 'ar', 'strip': 'strip', 'windres': 'windres', 'widl': 'widl'}
    # The processor goes with the compiler: arguments of a project would take the place of any in this file.
    lines = ['[binaries]', *[f"{key} = {[f'{mingw}/bin/{triple}-w64-mingw32-{tool}', *(CPU.get(triple, []) if key in ('c', 'cpp') else [])]}"
                             for key, tool in tools.items()]]
    glslang = shutil.which('glslangValidator')
    if not glslang:
        raise SystemExit('glslangValidator not found (brew install glslang)')
    lines += [f"glslang = '{glslang}'", '', '[host_machine]', "system = 'windows'", f"cpu_family = '{family}'",
              f"cpu = '{triple}'", "endian = 'little'"]
    path.write_text('\n'.join(lines) + '\n')


def prepare_source(tree, entry):
    """Validate cached checkouts as well as fresh clones. Keep local edits intact."""
    git = ['git', '-C', str(tree)]
    head = subprocess.check_output(git + ['rev-parse', 'HEAD'], text=True).strip()
    if head != entry['commit']:
        raise SystemExit(f'{tree.name} {entry["tag"]} is {head}, source.json pins {entry["commit"]}')
    patches = [HERE / change['path'] for change in entry.get('patches', [])]
    for patch, change in zip(patches, entry.get('patches', [])):
        if hashlib.sha256(patch.read_bytes()).hexdigest() != change['sha256']:
            raise SystemExit(f'Checksum mismatch for {patch.name}')
    for patch in missing_patches(tree, patches):
        subprocess.run(git + ['apply', str(patch)], check=True)


def missing_patches(tree, patches):
    """A patch can change what an earlier one added: take them back from the last to the first, in an index of its own."""
    missing = []
    with tempfile.TemporaryDirectory() as folder:
        index = dict(os.environ, GIT_INDEX_FILE=str(Path(folder) / 'index'))
        git = lambda *command: subprocess.run(['git', '-C', str(tree), *command], env=index, capture_output=True)
        git('read-tree', 'HEAD').check_returncode()
        git('add', '--all').check_returncode()  # as the files are now, with any other edits
        for patch in reversed(patches):
            if git('apply', '--cached', '--reverse', str(patch)).returncode:
                missing.insert(0, patch)
    return missing


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mingw', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=os.cpu_count())
    args = parser.parse_args()
    work, output, mingw = args.work.resolve(), args.output.resolve(), args.mingw.resolve()
    work.mkdir(parents=True, exist_ok=True)
    for name, entry in json.loads((HERE / 'source.json').read_text()).items():
        # Another version is another folder: Meson keeps the options and the checks of the one it configured.
        tree = work / f'{name}-{entry["tag"]}'
        if not (tree / '.ready-fetched').exists():
            if tree.exists():
                shutil.rmtree(tree)
            subprocess.run(['git', 'clone', '--quiet', '--depth', '1', '--branch', entry['tag'], '--recurse-submodules',
                            '--shallow-submodules', '-c', 'advice.detachedHead=false', entry['git'], str(tree)], check=True)
        prepare_source(tree, entry)
        if not (tree / '.ready-fetched').exists():
            (tree / '.ready-fetched').write_text('ok\n')
        destination = output / name
        if destination.exists():
            shutil.rmtree(destination)
        for arch, (triple, family) in ARCHES.items():
            cross = work / f'cross-{triple}.txt'
            cross_file(mingw, triple, family, cross)
            build = work / f'{tree.name}-{arch}'
            if not (build / 'build.ninja').exists():
                subprocess.run(['meson', 'setup', '--cross-file', str(cross), '--buildtype', 'release', *entry['meson'],
                                str(build), str(tree)], check=True)
            elif entry['meson']:  # a kept build directory takes changed options too
                subprocess.run(['meson', 'configure', str(build), *entry['meson']], check=True, stdout=subprocess.DEVNULL)
            subprocess.run(['ninja', '-C', str(build), f'-j{args.jobs}'], check=True)
            (destination / arch).mkdir(parents=True)
            for dll in entry['dlls']:
                found = list(build.rglob(f'{dll}.dll'))
                if found:  # each project builds a subset per architecture (nvapi64 only for 64 bits)
                    shutil.copy2(found[0], destination / arch / f'{dll}.dll')
        shutil.copy2(next(p for p in (tree / 'LICENSE', tree / 'COPYING', tree / 'LICENSE.md') if p.exists()),
                     destination / 'LICENSE')
        changes = ''.join(f'{p["path"]} {p["sha256"]}\n' for p in entry.get('patches', []))
        (destination / 'VERSION').write_text(f'{name} {entry["tag"]} ({entry["commit"]}), built from source\n{changes}')
    # amdxc64.dll (64-bit only, like D3D12 on AMD): hands AMD's Anti-Lag 2 SDK vkd3d-proton's
    # IAmdExtAntiLagApi (amdxc64/amdxc64.c).
    destination = output / 'amdxc64'
    if destination.exists():
        shutil.rmtree(destination)
    (destination / 'x64').mkdir(parents=True)
    subprocess.run([str(mingw / 'bin/x86_64-w64-mingw32-clang'), '-O2', '-shared', '-Wall', '-o',
                    str(destination / 'x64/amdxc64.dll'), str(HERE / 'amdxc64/amdxc64.c')], check=True)
    (destination / 'VERSION').write_text('amdxc64 (Ready, Engine/Windows/amdxc64), built from source\n')
    # Ready's XInput for the Linux x86-64 Wine: the pads read straight from memory (Engine/LinuxWine/xinput).
    destination = output / 'ready-xinput'
    if destination.exists():
        shutil.rmtree(destination)
    (destination / 'x64').mkdir(parents=True)
    subprocess.run(['python3', '-B', str(HERE.parent / 'LinuxWine/xinput/build.py'), '--mingw', str(mingw), '--output',
                    str(destination / 'x64')], check=True)
    (destination / 'VERSION').write_text('ready-xinput (Ready, Engine/LinuxWine/xinput), built from source\n')
    print(f'windows libraries: {output}')


if __name__ == '__main__':
    main()
