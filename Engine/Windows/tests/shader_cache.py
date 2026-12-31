#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""DXVK's shader cache: looking up a shader does not wait for the thread that writes new ones.

usage: shader_cache.py --tree DXVK_SOURCE --build DXVK_BUILD --work DIR [--before DXVK_SOURCE] [--limit MS] -- WINE [ARGS...]
TREE is DXVK with Ready's patches applied and BUILD its x64 build directory (Engine/Windows/build.py keeps both).
Compiles the cache of TREE into a small program and runs it under the given Wine. No GPU is used; with Ready's engine
set READY_WINE_GPU=0 and READY_WINE_SCREEN=off. --before names DXVK without the patch: each must read what the other
wrote, and the files must be the same. {} in WINE's arguments stands for the program's folder.
"""
import argparse, json, os, re, shutil, subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
KNOWN, NEW = 256, 1024


def compile_program(tree, build, work):
    """The cache, its files and the test from the sources given, everything else from the build."""
    commands = json.loads((build / 'compile_commands.json').read_text())
    command = next(c for c in commands if c['file'].endswith('src/dxvk/dxvk_shader_cache.cpp'))
    parts = command['command'].split() if 'command' in command else command['arguments']
    parts = parts[:parts.index('-MD')] if '-MD' in parts else parts[:parts.index('-o')]
    base = Path(command['directory'])
    original = (base / command['file']).resolve().parents[2]
    flags = []
    for part in parts:
        part = part.strip("'\"") if part.startswith(('"-', "'-")) else part
        if part.startswith('-I'):
            path = (base / part[2:]).resolve()
            part = '-I' + str(tree / path.relative_to(original) if path.is_relative_to(original) else path)
        flags.append(part)
    program = work / 'program'
    program.mkdir(parents=True)
    # In the test's own folder, so that the private parts of the cache are open to it.
    subprocess.run([*flags, '-fno-access-control', '-I', tree / 'src/dxvk', '-o', program / 'shader_cache.exe', HERE / 'shader_cache.cpp',
                    tree / 'src/dxvk/dxvk_shader_cache.cpp', tree / 'src/util/util_file.cpp', '-Wl,--start-group',
                    *sorted(p for p in build.rglob('*.a') if not p.name.endswith('.dll.a')), '-Wl,--end-group',
                    '-static', '-lsetupapi', '-lgdi32', '-luser32', '-lole32', '-lwinmm'], cwd=base, check=True)
    return program


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--tree', type=lambda p: Path(p).resolve(strict=True), required=True)
    parser.add_argument('--build', type=lambda p: Path(p).resolve(strict=True), required=True)
    parser.add_argument('--before', type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--limit', type=float, default=30, help='longest lookup allowed, in ms')
    parser.add_argument('wine', nargs='+')
    args = parser.parse_args()
    work = args.work.resolve()
    if work.exists():
        raise SystemExit(f'{work} exists: name a new directory')
    programs = {'new': compile_program(args.tree, args.build, work / 'new')}
    if args.before:
        programs['before'] = compile_program(args.before, args.build, work / 'before')

    def run(which, cache, *arguments, expected=None):
        folder = programs[which]
        store = folder / cache
        store.mkdir(exist_ok=True)
        # The name of the cache file comes from the program's folder and name, the same for both.
        wine = [str(folder) if a == '{}' else a.replace('{}', str(folder)) for a in args.wine]
        done = subprocess.run([*wine, 'shader_cache.exe', *map(str, arguments)], cwd=folder, capture_output=True, text=True,
                              timeout=600, env=dict(os.environ, DXVK_SHADER_CACHE_PATH=cache))
        lines = re.findall(r'^SHADER_CACHE.*$', done.stdout, re.M)
        print(which, *arguments, *lines, flush=True)
        if expected:
            if done.returncode != 1 or expected not in done.stdout:
                raise SystemExit(f'{which} {arguments}: {done.returncode}, expected {expected}\n{done.stdout[-2000:]}')
            return lines
        if done.returncode:
            raise SystemExit(f'{which} {arguments}: {done.returncode}\n{done.stdout[-2000:]}\n{done.stderr[-2000:]}')
        return lines

    def files(which, cache):
        return {p.name: p.read_bytes() for p in sorted((programs[which] / cache).glob('*.dxvk.*'))}

    run('new', 'one', 'write', 0, KNOWN)
    run('new', 'one', 'check', 0, KNOWN)
    if args.before:
        run('before', 'one', 'write', 0, KNOWN)
        if files('new', 'one') != files('before', 'one'):
            raise SystemExit('The files are not the same as before')
        run('before', 'one', 'race', KNOWN, NEW)
        for name, data in files('before', 'one').items():
            (programs['new'] / 'other').mkdir(exist_ok=True)
            (programs['new'] / 'other' / name).write_bytes(data)
        run('new', 'other', 'check', 0, KNOWN + NEW)
    race, = run('new', 'one', 'race', KNOWN, NEW)
    run('new', 'one', 'check', 0, KNOWN + NEW)
    # Cut in the middle of a shader: the cache starts again instead of giving out something wrong.
    for path in (programs['new'] / 'one').glob('*.dxvk.bin'):
        os.truncate(path, path.stat().st_size // 2)
    run('new', 'one', 'check', 0, KNOWN + NEW, expected='missing: ')
    run('new', 'one', 'write', 0, 64)
    run('new', 'one', 'check', 0, 64)
    longest = float(re.search(r'longest=([\d.]+)', race)[1])
    if longest > args.limit:
        raise SystemExit(f'A lookup waited {longest} ms')


if __name__ == '__main__':
    main()
