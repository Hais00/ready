#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build KosmicKrisp, Mesa's Vulkan driver on Metal 4, for games that run on the Apple GPU.

DXVK and vkd3d-proton need what upstream's driver does not have yet: geometry shaders, transform feedback and
texel buffers that start at any texel. The patch beside this file adds them (README.md). The result uses system
libraries only. Homebrew's packages are build tools: llvm, spirv-llvm-translator, spirv-tools, meson, ninja,
bison, flex.

usage: build.py --output DIR [--work DIR] [--sources DIR] [--jobs N]
output: libvulkan_kosmickrisp.dylib, kosmickrisp_icd.json (its place in the app: ICD_LIBRARY), mesa-license.rst
  --work:    kept between builds: a changed patch recompiles only what it touches
  --sources: directory with mesa-26.3.1.tar.xz; a missing one is downloaded, and checked against its sha256
"""
import argparse, hashlib, json, os, shutil, subprocess, sys, tarfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(HERE.parent / 'RADV'))
from download import download  # noqa: E402
import mesa_license  # noqa: E402
LIBRARY = 'libvulkan_kosmickrisp.dylib'
ICD_LIBRARY = f'../../../Frameworks/{LIBRARY}'  # from Contents/Resources/Engine/apple
MINIMUM_MACOS = '26.0'  # Metal 4
OPTIONS = ('-Dbuildtype=release', '-Dplatforms=macos', '-Dvulkan-drivers=kosmickrisp', '-Dgallium-drivers=', '-Dopengl=false',
           '-Dglx=disabled', '-Degl=disabled', '-Dgbm=disabled', '-Dzstd=disabled', '-Dllvm=enabled', '-Dshared-llvm=enabled',
           '-Dbuild-tests=false')


def run(*command, **options):
    subprocess.run([str(part) for part in command], check=True, **options)


def brew(name):
    for prefix in ('/opt/homebrew/opt', '/usr/local/opt'):
        if (Path(prefix) / name).is_dir():
            return Path(prefix) / name
    raise SystemExit(f'{name} not found (brew install {name})')


def archive(record, folder):
    path = folder / record['file']
    if not path.exists():
        download(record['url'], path)
    if hashlib.sha256(path.read_bytes()).hexdigest() != record['sha256']:
        raise SystemExit(f'{path}: sha256 does not match source.json')
    return path


def source(work, record, sources, patches):
    """The patched tree. A changed patch rewrites only the files that differ, so Ninja compiles only those."""
    tree, stamp = work / 'mesa', work / 'mesa.stamp'
    wanted = '\n'.join([record['sha256'], *(hashlib.sha256(p.read_bytes()).hexdigest() for p in patches)])
    if stamp.exists() and stamp.read_text() == wanted and tree.is_dir():
        return tree
    fresh = work / 'mesa.new'
    shutil.rmtree(fresh, ignore_errors=True)
    fresh.mkdir(parents=True)
    with tarfile.open(archive(record, sources)) as contents:
        contents.extractall(fresh, filter='tar')
    top, = fresh.iterdir()
    for patch in patches:
        run('/usr/bin/patch', '-p1', '--batch', '--forward', '--quiet', '-i', patch, cwd=top)
    if tree.is_dir():
        run('/usr/bin/rsync', '-a', '--delete', '--checksum', '--no-times', f'{top}/', f'{tree}/')
        shutil.rmtree(fresh)
    else:
        top.rename(tree)
        fresh.rmdir()
    stamp.write_text(wanted)
    return tree


def native_file(path):
    flags = f"['-mmacosx-version-min={MINIMUM_MACOS}']"
    lines = ['[binaries]', *(f"{name} = '/usr/bin/{tool}'" for name, tool in
             (('c', 'clang'), ('cpp', 'clang++'), ('objc', 'clang'), ('objcpp', 'clang++'))),
             f"llvm-config = '{brew('llvm')}/bin/llvm-config'", f"bison = '{brew('bison')}/bin/bison'",
             f"flex = '{brew('flex')}/bin/flex'", '[built-in options]',
             *(f'{language}_args = {flags}' for language in ('c', 'cpp', 'objc')),
             *(f"{language}_link_args = ['-mmacosx-version-min={MINIMUM_MACOS}', '-Wl,-dead_strip_dylibs']"
               for language in ('c', 'cpp', 'objc'))]
    text = '\n'.join(lines) + '\n'
    if not path.exists() or path.read_text() != text:
        path.write_text(text)
    return path


def check(library):
    """Nothing outside the system may be needed on the player's Mac."""
    needed = subprocess.check_output(['/usr/bin/otool', '-L', str(library)], text=True).splitlines()[1:]
    foreign = [line.split()[0] for line in needed
               if not line.strip().startswith(('/usr/lib/', '/System/Library/', f'@rpath/{LIBRARY}'))]
    if foreign:
        raise SystemExit(f'{library} needs {", ".join(foreign)}')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--work', type=Path, help='default: OUTPUT-work')
    parser.add_argument('--sources', type=Path, help='default: WORK')
    parser.add_argument('--jobs', type=int, default=os.cpu_count())
    args = parser.parse_args()
    output = args.output.resolve()
    work = (args.work or output.with_name(output.name + '-work')).resolve()
    work.mkdir(parents=True, exist_ok=True)
    lock = json.loads((HERE / 'source.json').read_text())
    tree = source(work, lock['mesa'], (args.sources or work).resolve(), [HERE / name for name in lock['patches']])
    # Mesa's code generators, the versions the RADV recipe pins.
    if not (work / 'python/mako').is_dir():
        run(sys.executable, '-m', 'pip', 'install', '--quiet', '--no-deps', '--no-compile', '--target', work / 'python',
            '--require-hashes', '--requirement', HERE.parent / 'RADV/python-requirements.txt')
    env = dict(os.environ, PYTHONPATH=str(work / 'python'), PYTHONDONTWRITEBYTECODE='1',
               PKG_CONFIG_PATH=':'.join(f'{brew(name)}/lib/pkgconfig' for name in ('spirv-tools', 'spirv-llvm-translator')))
    build = work / 'build'
    if not (build / 'build.ninja').exists():
        run('meson', 'setup', build, tree, '--native-file', native_file(work / 'native.ini'), *OPTIONS, env=env)
    run('ninja', '-C', build, f'-j{args.jobs}', f'src/kosmickrisp/vulkan/{LIBRARY}', env=env)
    output.mkdir(parents=True, exist_ok=True)
    fresh = output / (LIBRARY + '.new')
    shutil.copy2(build / 'src/kosmickrisp/vulkan' / LIBRARY, fresh)
    run('/usr/bin/strip', '-x', fresh, stderr=subprocess.DEVNULL)
    run('/usr/bin/codesign', '--force', '--sign', '-', fresh, stderr=subprocess.DEVNULL)
    check(fresh)
    fresh.replace(output / LIBRARY)
    manifest = {'file_format_version': '1.0.1', 'ICD': {'library_path': ICD_LIBRARY, 'api_version': lock['api']}}
    (output / 'kosmickrisp_icd.json').write_text(json.dumps(manifest, indent=2) + '\n')
    mesa_license.write(tree, output / 'mesa-license.rst', build)
    print(f'kosmickrisp: {output / LIBRARY}')


if __name__ == '__main__':
    main()
