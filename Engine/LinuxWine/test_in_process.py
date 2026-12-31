#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the offline Win64 callback in a disposable native Vulkan owner process."""

import argparse
import hashlib
import json
import os
import shlex
import shutil
import signal
import subprocess
import tempfile
from pathlib import Path

from build_host import git
from test_host import HERE, OFFLINE_PROFILE


def edit(path, old, new, count=1):
    source = path.read_text()
    if source.count(old) != count:
        raise SystemExit(f'Unexpected upstream code in {path.name}')
    path.write_text(source.replace(old, new, 1))


def build_guest_module(tree, work, *, local=False):
    fex = tree / 'fex'
    core = tree / 'fexdarwin/build/fexcore'
    host = work / 'fexdarwin'
    shutil.copytree(tree / 'fexdarwin', host, ignore=shutil.ignore_patterns('build', '.git'))
    for file in (HERE / 'bridge').iterdir():
        if file.is_file():
            shutil.copyfile(file, host / 'src' / file.name)
    digest = hashlib.sha256(b'ready-probe:vkEnumerateInstanceVersion').digest()
    values = ','.join(map(hex, digest))
    (host / 'src/ReadyThunk.h').write_text(
        f'#define READY_VERSION_HASH {values}\n#define READY_VERSION_ASM "{values}"\n')
    if local:
        from build_resident import thunk_header
        thunk_header(host / 'src')
        data = hashlib.sha256(b'ready-local:completed-rgba:v1').digest()
        tag = ','.join(map(hex, data))
        (host / 'src/ReadyLocalFrameThunk.h').write_text(
            f'#define READY_LOCAL_FRAME_HASH {tag}\n#define READY_LOCAL_FRAME_ASM "{tag}"\n')

    # LKD uses a nonzero guest base. Read the thunk identifier through G2H.
    # Link this one replacement object before the pinned static archive.
    target = 'FEXCore/Source/CMakeFiles/FEXCore_object.dir/Interface/Core/OpcodeDispatcher.cpp.o'
    command = shlex.split(subprocess.check_output(
        ['ninja', '-C', core, '-t', 'commands', target], text=True).splitlines()[-1])
    source = fex / 'FEXCore/Source/Interface/Core/OpcodeDispatcher.cpp'
    op = work / 'OpcodeDispatcher.cpp'
    shutil.copyfile(source, op)
    edit(op, '(uint8_t*)(Op->PC + 2);', 'static_cast<uint8_t*>(FEXCore::G2H(Op->PC + 2));')
    command[command.index('-o') + 1] = work / 'OpcodeDispatcher.o'
    command[command.index('-MF') + 1] = work / 'OpcodeDispatcher.d'
    command[command.index(str(source))] = op
    subprocess.run(command, cwd=core, check=True)

    main = host / 'src/main.cpp'
    guest = 'ReadyLocalGuest.inc' if local else 'ReadyLinuxGuest.inc'
    edit(main, 'namespace {\n', f'#include "{guest}"\nnamespace {{\n')
    hook = '  G->CTX->SetSyscallHandler(G->Syscalls.get());'
    edit(main, hook, hook + '\n  G->CTX->SetThunkHandler(&readyThunks);', count=2)
    edit(main, '  for (;;) pause();', '  guestStatus.wait(-1);\n  return guestStatus.load();')
    edit(main, 'int main(int argc, char** argv) {', 'static int run_guest(int argc, char** argv) {')
    glue = host / 'src/LkdGlue.cpp'
    edit(glue, 'namespace {\n', 'extern "C" bool ready_guest_complete(int);\nnamespace {\n')
    edit(glue, '    ExitProcess(Status);',
         '    if (ready_guest_complete(Status)) pthread_exit(nullptr);\n    ExitProcess(Status);')
    crash = host / 'src/CrashReport.cpp'
    edit(crash, 'extern "C" const struct mach_header_64 _mh_execute_header;', '#include <mach-o/dyld.h>')
    edit(crash, 'const auto* H = &_mh_execute_header;',
         'const auto* H = reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(0));')
    edit(host / 'CMakeLists.txt', 'add_executable(fexdarwin-run',
         'add_library(fexdarwin-run SHARED\n  "' + str(work / 'OpcodeDispatcher.o') + '"')
    output = work / 'build'
    subprocess.run(['cmake', '-G', 'Ninja', '-S', host, '-B', output, '-DCMAKE_BUILD_TYPE=Release',
                    f'-DFEX_SOURCE_DIR={fex}', f'-DFEX_BUILD_DIR={core}', f'-DLKD_DIR={tree / "lkd"}',
                    '-DCMAKE_C_COMPILER=/usr/bin/clang', '-DCMAKE_CXX_COMPILER=/usr/bin/clang++'], check=True)
    subprocess.run(['ninja', '-C', output, '-j', '4'], check=True)
    return host


def build(tree, work, mingw, headers):
    host = build_guest_module(tree, work)
    for cc, src, dest in [('clang++', 'in_process_host.cpp', 'owner'),
                          (mingw / 'bin/x86_64-w64-mingw32-clang', 'in_process_win64.c', 'guest/test.exe')]:
        flags = ['-std=c++17', '-I', headers] if dest == 'owner' else []
        subprocess.run([cc, *flags, '-Wall', '-Werror', '-I', host / 'src', HERE / 'tests' / src,
                        '-o', work / dest], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('work', 'root', 'wine', 'mingw', 'vulkan'):
        parser.add_argument('--' + name, type=lambda s: Path(s).resolve(strict=True), required=True)
    parser.add_argument('--headers', type=Path, default=Path('/opt/homebrew/include'))
    args = parser.parse_args()
    lock = json.loads((HERE / 'source.json').read_text())['host']
    tree = args.work / 'voile-lkd' / lock['commit']
    if (git(tree, 'rev-parse', 'HEAD') != lock['commit'] or git(tree, 'status', '--porcelain')
            or git(tree / 'fex', 'rev-parse', 'HEAD') != lock['fexSubmodule']):
        parser.error('run build_host.py first with clean pinned sources')
    if ';' in str(args.wine):
        parser.error('unrepresentable Wine mount')
    with tempfile.TemporaryDirectory(prefix='ready-guest-', dir='/tmp') as tmp:
        work = Path(tmp).resolve()
        for name in ('home', 'guest'):
            (work / name).mkdir(mode=0o700)
        build(tree, work, args.mingw, args.headers)
        mounts = f'/home={work}/home;/opt/wine={args.wine}:ro;/test={work}/guest:ro'
        env = {'PATH': '/usr/bin:/bin', 'FEXDARWIN_LKD': '1', 'FEXDARWIN_ROOT_RO': '1',
               'FEXDARWIN_ROOT': str(args.root), 'FEXDARWIN_SUPERVISOR_PID': str(os.getpid()),
               'FEXDARWIN_BIND': mounts}
        cmd = ['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE, work / 'owner', args.vulkan,
               work / 'build/libfexdarwin-run.dylib', '--env', 'HOME=/home', '--env', 'WINEPREFIX=/home/prefix',
               '--env', 'WINE_HOST_PAGE_SIZE=16384', '--env', 'WINEDEBUG=-all',
               '--env', 'WINEDLLOVERRIDES=mscoree,mshtml=d;winemenubuilder.exe=d',
               '/opt/wine/bin/wine', r'Z:\test\test.exe']
        task = subprocess.Popen(cmd, cwd=work, env=env, start_new_session=True,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            stdout, stderr = task.communicate(timeout=45)
        finally:
            if task.poll() is None:
                os.killpg(task.pid, signal.SIGKILL)
                task.wait()
        marker = f'READY_LINUX_RETURN pid={task.pid} '
        if task.returncode or marker not in stdout or 'READY_WIN64_VERSION=' not in stdout:
            raise SystemExit(f'guest test failed ({task.returncode})\n{stdout}{stderr[-2000:]}')
        version = stdout.split('READY_WIN64_VERSION=')[1].split()[0]
        if f'version={version}' not in stdout.split(marker)[1].split():
            raise SystemExit('Win64 and native versions differ')
        print(stdout.strip())


if __name__ == '__main__':
    main()
