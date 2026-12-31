#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Win64 clients of one NVIDIA card, each in its own Wine process.

Every client is an x86-64 program under FEX in a private Wine Darwin prefix. Its
Vulkan calls end in a local NVIDIA ICD inside that same process, which talks to
the isolated LKL owner of test_nvidia_lkl.py. No display, network, store or game.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

import test_nvidia_lkl as native
from test_multiprocess import BACKEND, ENGINE, TESTS, Suite, counters, digest, write_json
from test_shared_lkl import LAB, LINUX, SHARED

ARM = '-DREADY_LOCAL_WINE_ARM'
ROLES = ('0', '1', '2')


def host(app):
    require = native.require
    require(app.name == 'ReadyEngine.app' and not app.is_relative_to('/Applications') and
            not app.is_relative_to(Path.home() / 'Applications'), 'Give an isolated development ReadyEngine.app')
    binary, wine = app / 'Contents/MacOS/ReadyEngine', app / 'Contents/Resources/Engine/wine'
    unix = Path('lib/wine/aarch64-unix')
    for item in (binary, wine / 'bin/wineserver', wine / unix / 'win32u.so'):
        require(item.resolve(strict=True).is_relative_to(app), 'Wine must be bundled inside the test host')
    names = set(re.findall(rb'\x00(libvulkan\.1(?:\.[0-9]+)*\.dylib)\x00', (wine / unix / 'win32u.so').read_bytes()))
    require(len(names) == 1, 'Expected a single Vulkan loader name in win32u')
    return binary, wine, unix, names.pop().decode('ascii')


def policy(wine):
    """No network and nothing of the user's files, except reading this one app."""
    app = next(p for p in wine.parents if p.name == 'ReadyEngine.app')
    rules = native.NO_NETWORK + ' (deny file-write* (subpath ' + json.dumps(str(app)) + '))'
    for parent in app.parents:
        rules += ' (allow file-read-metadata (literal ' + json.dumps(str(parent)) + '))'
    return rules + ' (allow file-read* (subpath ' + json.dumps(str(app)) + '))'


def environment(work, home, wine):
    return dict(PATH='/usr/bin:/bin', HOME=str(home), TMPDIR=str(home) + '/', WINEARCH='win64', WINEDEBUG='-all',
                WINEPREFIX=str(home / 'prefix'), READY_WINE_DIR=str(wine), READY_WINE_GPU='0', READY_WINE_SCREEN='off',
                WINEDLLOVERRIDES='winemenubuilder.exe,mscoree,mshtml,winemac.drv,winevulkan=d')


def launch(work, home, wine, *args, timeout=240):
    return subprocess.run(['/usr/bin/sandbox-exec', '-p', policy(wine), *args], env=environment(work, home, wine),
                          cwd=work, stdin=subprocess.DEVNULL, capture_output=True, timeout=timeout, check=True).stdout


def prepare(work, args):
    binary, wine, unix, soname = host(args.darwin)
    out = args.engine_build
    s = Suite(work, args)
    arm = work / 'arm'
    arm.mkdir(mode=0o700)
    hdr = work / 'uapi'
    control = native.control_flags(s, work, out, hdr)
    script = ('import runpy,sys; from pathlib import Path; sys.path.insert(0,sys.argv[1]); import build_probes; '
              'w=Path(sys.argv[2]); build_probes.write_triangle_header(w,local=True); '
              'runpy.run_path(str(Path(sys.argv[1])/"vulkan/generate.py"))["generate"](Path(sys.argv[3]),w/"ReadyVkGuest.inc")')
    s.shell([sys.executable, '-B', '-c', script, LINUX, arm, s.sdk])
    flags = ['-I', arm, '-I', LINUX / 'bridge', *s.vk, '-Wno-missing-field-initializers', '-DREADY_LOCAL_RENDER']
    s.compile('arm/client.o', [*s.c, *flags, '-c', LINUX / 'tests/local_vulkan.c'])
    s.compile('arm/decoder.o', [*s.cxx, *s.vk, '-c', LINUX / 'vulkan/ReadyLinuxVulkan.cpp'], True)
    objects = [arm / 'client.o', arm / 'decoder.o']
    options = s.icd_args(True)
    units = [v for v in options if isinstance(v, Path) and v.suffix in ('.S', '.c')]
    common = [v for v in options if v not in units and not str(v).startswith('-Wl,')]
    for unit in [*units, SHARED / 'Peer.c', SHARED / 'DriverClient.c', SHARED / 'RangeGrant.c',
                 TESTS / 'client_device.c', TESTS / 'path_bench.c', BACKEND / 'src/nvml_elf_probe.c']:
        name = f'arm/{unit.stem}.o'
        s.compile(name, [*common, LAB, *control, '-c', unit])
        objects.append(work / name)
    s.compile('arm/' + soname, [*s.cxx, '-Wall', '-Wextra', '-Werror', LAB, *control, ARM, *flags,
              '-Wno-unused-parameter', LINUX / 'tests/shared_vulkan.cpp', *objects, '-fvisibility=hidden', '-dynamiclib',
              '-DREADY_LOCAL_ELF_ICD', '-DLEGACY_X18', '-Wl,-dead_strip', '-Wl,-exported_symbol,_vkGetInstanceProcAddr',
              '-Wl,-exported_symbol,_vkGetDeviceProcAddr', '-Wl,-install_name,@rpath/' + soname], True)
    symbols = s.shell(['nm', arm / soname])
    for item in ('_opci_claim', '_ready_linux_gpu_start', '_lkl_start_kernel', '_ready_lkl_control_v1'):
        native.require(item not in symbols, 'Kernel ownership leaked into the Wine client')
    s.compile('arm/shared-owner', [*native.owner_arguments(s, work, out, hdr), ARM])
    s.shell(['codesign', '--force', '--sign', '-', '--timestamp=none', '--entitlements', work / 'owner.entitlements',
             arm / 'shared-owner'])
    s.shell([args.mingw / 'bin/x86_64-w64-mingw32-clang', '-O2', '-Wall', '-Wextra', '-Werror', *flags, ARM,
             LINUX / 'tests/triangle.c', '-o', arm / 'arm-triangle.exe'])
    # The usual Wine directory, with one more file: the Vulkan library that
    # win32u looks for. No bundled module is replaced.
    view = arm / 'wine'
    (view / unix).mkdir(parents=True, mode=0o700)
    for name in ('bin', 'share', 'lib/wine/aarch64-windows', 'lib/wine/i386-windows'):
        (view / name).symlink_to(wine / name, target_is_directory=True)
    for item in (wine / unix).iterdir():
        (view / unix / item.name).symlink_to(item)
    (view / unix / soname).symlink_to(arm / soname)
    layout = json.loads(launch(work, arm, wine, binary, '--windows-host-probe'))
    native.require(layout['profileBuild'] and layout['pageSize'] == 4096 and layout['sharedDataMapResult'] == 0 and
                   layout['fileOffset4KiBMapErrno'] == 0, 'A development host with verified 4 KiB pages is needed')
    # About 1 GB for the first prefix. The others are file system clones.
    native.require(shutil.disk_usage('/private/tmp').free > (5 << 29), 'Not enough private scratch space for a Wine prefix')
    homes = Path(tempfile.mkdtemp(dir='/private/tmp', prefix='rkwine-'))
    (arm / 'homes').symlink_to(homes, target_is_directory=True)
    try:
        prefixes(s, work, args, homes, binary, wine)
    except BaseException:
        shutil.rmtree(homes)
        raise
    write_json(arm / 'receipt.json', dict(
        host=digest(binary), loader=soname, files={n: digest(arm / n) for n in (soname, 'shared-owner', 'arm-triangle.exe')}))
    print('ok Wine module, Win64 program, owner and three prefixes, no physical access', flush=True)


def prefixes(s, work, args, homes, binary, wine):
    first = homes / ROLES[0]
    first.mkdir(mode=0o700)
    launch(work, first, wine, binary, '--wine', 'wineboot', '-u')
    launch(work, first, wine, wine / 'bin/wineserver', '-w')
    native.require((first / 'prefix/system.reg').is_file(), 'The Wine prefix was not created')
    for role in ROLES[1:]:  # three independent prefixes, sharing only unchanged disk blocks
        s.shell(['cp', '-cR', first, homes / role])
    s.shell(['codesign', '--verify', '--strict', args.darwin])


def run_device(work, args):
    binary, wine, unix, soname = host(args.darwin)
    arm, out = work / 'arm', args.engine_build
    receipt = json.loads((arm / 'receipt.json').read_text())
    native.require(receipt == dict(host=digest(binary), loader=soname, files={
        n: digest(arm / n) for n in receipt['files']}), 'The prepared Wine artifacts have changed')
    files = native.inputs(work, out)
    homes = (arm / 'homes').resolve(strict=True)
    native.require(homes.parent == Path('/private/tmp') and homes.name.startswith('rkwine-'), 'Unexpected prefix directory')
    endpoint, info = native.geometry()
    native.validate_dma(args.dma_results, info)
    before = native.availability(args.query, info['device'])
    env = native.environment(work, files, out)
    env.update(READY_LINUX_GPU_PCI_ID=str(endpoint), READY_LAB_ARM_HOME=str(homes),
               READY_LAB_ARM_HOST=str(binary.resolve()), READY_LAB_ARM_WINE=str(arm / 'wine'),
               READY_LAB_ARM_TEST=str(arm / 'arm-triangle.exe'))
    log = arm / 'private-device.log'
    with log.open('xb') as f:
        print('device start', info['vendor'], info['device'], 'local cap', info['max_charge'], flush=True)
        status = subprocess.Popen(['/usr/bin/sandbox-exec', '-p', policy(wine), arm / 'shared-owner', '--device',
                                   files['loader'], files['backend']], cwd=arm, env=env, stdin=subprocess.DEVNULL,
                                  stdout=f, stderr=subprocess.STDOUT, start_new_session=True).wait()
    for role in ROLES:
        launch(work, homes / role, wine, wine / 'bin/wineserver', '-w')
    shutil.rmtree(homes)
    results = native.collect(log, info, status)
    results.update(runtime='wine-darwin-arm64', program='x86-64', host_page=4096)
    results['generation_changed'] = before != native.availability(args.query, info['device'])
    frames = {(f['role'], f['phase']): f for f in results['client_frames'] if f['frames'] == 120 and f['pixels'] == 491520}
    ends = results['rk_vulkan']
    good = (set(frames) == {(0, 0), (1, 0), (1, 1), (1, 2), (2, 2)} and len(ends) == 3 and
            all(v['type'] == 2 and v['wine'] == 1 and not v['failures'] and not v['residual'] for v in ends) and
            all(not t['errors'] for t in results['ready_local_triangle']))
    if good:
        together = lambda a, b: min(frames[a]['ended'], frames[b]['ended']) - max(frames[a]['began'], frames[b]['began'])
        results['overlap_ns'] = [together((0, 0), (1, 0)), together((1, 2), (2, 2))]
        good = frames[1, 1]['began'] > frames[0, 0]['ended'] and min(results['overlap_ns']) > 0
    results['client_result'] = 'wine_native_multiprocess' if good else 'incomplete'
    write_json(arm / 'device.json', results)
    print('device exit', status, 'released', results['released'], 'result', results['client_result'],
          'overlap_ns', results.get('overlap_ns'), flush=True)
    native.require(good and not status and results['released'] == 1 and results['generation_changed'], 'Wine clients')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--work', type=Path, required=True, help='a directory prepared by test_nvidia_lkl.py')
    parser.add_argument('--engine-build', type=Path, required=True)
    parser.add_argument('--darwin', type=Path, required=True, help='signed development ReadyEngine.app, 4 KiB pages')
    parser.add_argument('--mingw', type=Path)
    parser.add_argument('--query', type=Path)
    parser.add_argument('--dma-results', type=Path)
    parser.add_argument('--hardware', action='store_true', help='announce the run first, and leave it in the background')
    args = parser.parse_args()
    work = args.work.resolve(strict=True)
    args.engine_build = args.engine_build.resolve(strict=True)
    args.darwin = args.darwin.resolve(strict=True)
    args.sdk, args.qt = args.engine_build / 'vulkan', None
    native.require(work.stat().st_uid == os.geteuid() and not work.stat().st_mode & 0o077, 'Use the private output directory')
    if args.hardware:
        args.query = args.query.resolve(strict=True)
        run_device(work, args)
    else:
        prepare(work, args)


if __name__ == '__main__':
    main()
