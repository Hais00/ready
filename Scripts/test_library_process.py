#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Offline external-library integration tests. Apple Metal client, CPU Vulkan owner, no OpenPCI."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

import build_cpu_icd
from build_display_library import qt_compile_flags
from build_color_backdrop import build as build_color_backdrop
from test_multiprocess import DIRECT, DISPLAY, LINUX, ROOT, counters, digest, offline, write_json

TESTS = DISPLAY / 'tests'


def invoke(work, argv, *, run=False, env=None, timeout=180):
    private = dict(HOME=str(work), CFFIXED_USER_HOME=str(work), QML_DISABLE_DISK_CACHE='1',
                   QSG_RHI_DISABLE_DISK_CACHE='1', **(env or {}))
    try:
        return offline(work, argv, launch=run, timeout=timeout, extra=private)
    except subprocess.CalledProcessError as e:
        # Test output and private paths must never be embedded in the report.
        print(e.stderr[-2400:], file=sys.stderr)
        raise


def assets(work, qt):
    dst = work / 'scene'
    dst.mkdir(mode=0o700)
    for path in [*DISPLAY.glob('*.qml'), DISPLAY / 'ReadyStrings.js']:
        shutil.copyfile(path, dst / path.name)
    for name in ('game-blur.vert', 'game-blur.frag', 'game-blur.comp'):
        args = ['--batchable'] if name.endswith('.vert') else []
        invoke(work, [qt / 'bin/qsb', *args, '-o', dst / (name + '.qsb'), DISPLAY / name])
    build_color_backdrop(dst, qt, download=False)
    return dst / 'ReadyLibrary.qml'


def compile_client(work, qt, sdk):
    client = work / 'ReadyLibraryClient'
    invoke(work, [sys.executable, '-B', '-c',
                  'import sys; from pathlib import Path; sys.path.insert(0,"Scripts"); '
                  'from build_display_library import build_library_client; '
                  'build_library_client(*map(Path,sys.argv[1:]),minimum_os="14.0")',
                  client, qt, sdk / 'include'])
    invoke(work, ['codesign', '--verify', '--strict', client])
    imports = invoke(work, ['otool', '-L', client]).stdout
    assert 'Metal.framework' in imports and 'QtQuick' in imports
    assert not any(lib in imports for lib in ('ReadyGPU', 'ReadyVulkan', 'liblkl', 'OpenPCI', 'libvulkan'))
    return client


def producers(work, sdk, icd):
    driver = build_cpu_icd.verify(icd, work)
    copy = work / driver.name
    shutil.copyfile(driver, copy)
    assert digest(copy) == digest(driver)
    invoke(work, ['codesign', '--verify', '--strict', copy])
    invoke(work, [sys.executable, '-B', '-c',
                  'import sys; from pathlib import Path; sys.path.insert(0,sys.argv[1]); '
                  'import build_probes; build_probes.write_triangle_header(Path(sys.argv[2]),local=True)',
                  LINUX, work])
    common = ['-O2', '-Wall', '-Wextra', '-Werror', '-I', sdk / 'include']
    invoke(work, ['clang', '-std=gnu11', *common, '-I', work, '-I', LINUX / 'bridge',
                  '-DREADY_TEST_SURFACE_STREAM', '-DREADY_LOCAL_DARWIN', '-DREADY_LOCAL_RENDER',
                  '-c', LINUX / 'tests/triangle.c', '-o', work / 'triangle.o'])
    binary = work / 'ReadySurfaceProducer'
    invoke(work, ['clang++', '-std=c++17', *common, '-framework', 'CoreFoundation', '-framework', 'Security',
                  DISPLAY / 'ReadyLibraryChannel.cpp', TESTS / 'library_surface.cpp', work / 'triangle.o',
                  '-o', binary])
    invoke(work, ['codesign', '--verify', '--strict', binary])
    imports = invoke(work, ['otool', '-L', binary]).stdout
    assert all(name not in imports for name in ('ReadyGPU', 'QtQuick', 'OpenPCI'))


def flags(qt, sdk):
    return ['-std=c++17', '-O2', '-mmacosx-version-min=14.0', '-fvisibility=hidden', *qt_compile_flags(qt),
            '-I', sdk / 'include', '-IEngine/Host', '-IEngine/Host/DirectVulkan', '-IEngine/Backend/src',
            '-ISources/ReadyHostedView/include', '-framework', 'Security', '-framework', 'CoreFoundation']


def compile_scene(work, qt, sdk, *, extra=()):
    invoke(work, ['clang', '-O2', '-mmacosx-version-min=14.0', '-I', sdk / 'include',
                  '-c', DIRECT / 'ReadyDirectVulkan.c', '-o', work / 'direct.o'])
    engine = work / 'ReadyEngine'
    invoke(work, ['clang++', *flags(qt, sdk), *extra, '-Wl,-dead_strip', TESTS / 'library_process.cpp',
                  DISPLAY / 'ReadyLibraryChannel.cpp', LINUX / 'vulkan/ReadyLinuxVulkan.cpp', DIRECT / 'ReadyVulkanUploads.cpp', work / 'direct.o',
                  '-o', engine])
    invoke(work, ['codesign', '--verify', '--strict', engine])
    return engine


def vulkan(work, sdk, icd):
    path = build_cpu_icd.verify(icd, work)
    manifest = work / 'cpu.json'
    write_json(manifest, {'file_format_version': '1.0.0', 'ICD': {'library_path': str(path), 'api_version': '1.3.0'}})
    return dict(VK_DRIVER_FILES=str(manifest), VK_ICD_FILENAMES=str(manifest),
                VK_LOADER_LAYERS_DISABLE='~implicit~', QT_VULKAN_LIB=str(sdk / 'lib/libvulkan.1.dylib'),
                QSG_RHI_BACKEND='vulkan')


def exercise(work, engine, env, qml, *, extra=()):
    cards = [dict(id=name, title=name, installed=True, windows=True) for name in ('first', 'second')]
    items = [dict(id='game.' + card['id'], gameIndex=index, title=card['title'],
                  installed=True, primary='Play', initials=card['title'][0].upper())
             for index, card in enumerate(cards)]
    write_json(work / 'model.json', dict(schema=1, page='library', cards=cards, libraryItems=items, hubIndex=0))
    out = invoke(work, [engine, *extra], run=True, timeout=55, env=dict(env,
                 READY_DISPLAY_LIBRARY_FRAME_STATS='1', READY_DISPLAY_LIBRARY_SCENE=str(qml), READY_COLOR_BACKDROP_PHASE='0',
                 READY_DISPLAY_LIBRARY_MODEL=str(work / 'model.json')))
    record, = counters(out.stdout, 'LIBRARY_SCENE')
    idle, = counters(out.stdout, 'LIBRARY_STATIC')
    assert idle['idle_ms'] >= 350 and idle['frames'] == idle['bytes'] == 0
    record['idle'] = idle
    assert record['frames'] >= 6 and record['resets'] == 1 and record['hidden_upload_bytes'] == record['stale'] == 0
    assert record['bands'] == 2 and record['cadence'] == 60000
    streams, = counters(out.stdout, 'LIBRARY_STREAMS')
    validate_streams(streams)
    record['streams'] = streams
    assert 'action {"name":"hub-primary","value":"game.second"}' in out.stdout
    assert out.stderr.count('READY_LIBRARY_PROCESS unavailable=1 reason=client exited') == 1
    assert 'QSocketNotifier: Invalid socket' not in out.stderr and 'QThread: Destroyed' not in out.stderr
    record['client_cadence_records'] = out.stderr.count('READY_LIBRARY_CLIENT cadence target_millihz=')
    assert record['client_cadence_records'] >= 1
    print('ok owner, library, two Vulkan producers, overlay, return, restart', record, flush=True)
    return record


def validate_streams(s):
    assert s['overlap_ns'] > 0 and s['composed'] >= 3 and s['upload_bytes'] > 0
    for role in ('a', 'b'):
        assert 1 < s['accepted_' + role] <= s['produced_' + role] == 120
        assert 7 < s['menu_' + role] < 120


def controls(work, qt, sdk, qml, client, env):
    tests = []
    def test(name, cmd, args=(), environment=None, tag=''):
        binary = work / name
        invoke(work, [*cmd, '-o', binary])
        invoke(work, ['codesign', '--verify', '--strict', binary])
        out = invoke(work, [binary, *args], run=True, timeout=50, env=environment)
        assert not tag or tag in out.stdout + out.stderr
        print('ok', name, flush=True)
        tests.append(name)
        return out

    channel = DISPLAY / 'ReadyLibraryChannel.cpp'
    for mode in ('release', 'sanitize'):
        check = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if mode == 'sanitize' else []
        build = ['clang++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror', '-framework', 'Security',
                 '-framework', 'CoreFoundation', *check, TESTS / 'library_channel.cpp', channel]
        name = 'channel-' + mode
        test(name, build, tag='mailbox')
        # A distinct text segment gives the second executable its own CDHash.
        helper = work / (name + '-child')
        invoke(work, [*build, '-Wl,-sectcreate,__TEXT,__fixture,' + str(TESTS / 'library_channel.cpp'), '-o', helper])
        invoke(work, ['codesign', '--verify', '--strict', helper])
        result = invoke(work, [work / name, helper], run=True, timeout=50)
        assert 'mailbox' in result.stdout
        tests.append(name + '-two-images')
    for test_name, tag in [('library_client_offscreen', 'Passed offscreen library'),
                           ('library_presenter', 'Library surface passed')]:
        owner = test_name == 'library_presenter'
        test(test_name, ['clang++', *flags(qt, sdk), TESTS / (test_name + '.cpp')],
             [] if owner else [qml], env if owner else {}, tag)
    test('backdrop-clock', ['clang++', *flags(qt, sdk), '-I' + str(DISPLAY), '-framework', 'Metal',
          '-framework', 'Foundation', TESTS / 'backdrop_clock.cpp', DISPLAY / 'ReadyLibraryClientScene.cpp',
          channel, DISPLAY / 'ReadyLibraryMetal.mm'], [qml], tag='suspended=0')
    child_dir = work / 'metal'
    child_dir.mkdir(mode=0o700)
    shutil.copyfile(client, child_dir / 'ReadyLibraryClient')
    (child_dir / 'ReadyLibraryClient').chmod(0o700)
    out = test('metal/ReadyEngine', ['clang++', '-std=c++17', '-O2', '-framework', 'Security',
               '-framework', 'CoreFoundation', TESTS / 'library_client_metal.cpp', channel],
               [child_dir / 'ReadyLibraryClient', qml, child_dir], tag='states=')
    summary = re.search(r'frames=(\d+) states=(\d+) actions=(\d+) stats=(\d+)', out.stdout)
    assert summary and all(int(value) > 0 for value in summary.groups())
    return tests


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sdk', type=Path, required=True, help='Ready Vulkan SDK')
    parser.add_argument('--qt', type=Path, required=True, help='Ready Qt directory with RHI headers and qsb')
    parser.add_argument('--software-icd', type=Path, required=True, help='Scripts/build_cpu_icd.py output')
    parser.add_argument('--work', type=Path, required=True, help='new private scratch directory outside /Users')
    parser.add_argument('--scene-only', action='store_true', help='skip standalone controls')
    args = parser.parse_args()
    if sys.platform != 'darwin' or os.uname().machine != 'arm64' or not __debug__:
        parser.error('Native Apple Silicon Python with assertions is required')
    work = args.work.resolve()
    if work.is_relative_to('/Users') or work.is_relative_to(ROOT):
        parser.error('Use a new private scratch directory outside /Users and the checkout')
    work.mkdir(mode=0o700)
    if work.stat().st_mode & 0o077:
        raise ValueError('Scratch directory is not private')
    qt, sdk, icd = (src.resolve(strict=True) for src in (args.qt, args.sdk, args.software_icd))
    env = vulkan(work, sdk, icd)
    qml = assets(work, qt)
    client = compile_client(work, qt, sdk)
    producers(work, sdk, icd)
    engine = compile_scene(work, qt, sdk)
    report = dict(schema=1, apple_metal=True, owner='SwiftShader', physical_egpu=False, monitor_flips=None,
                  client=digest(client), host=digest(engine), scene=exercise(work, engine, env, qml))
    if not args.scene_only:
        report['controls'] = controls(work, qt, sdk, qml, client, env)
    write_json(work / 'results.json', report)


if __name__ == '__main__':
    main()
