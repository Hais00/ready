#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Isolated Linux render clients. Offline test only, never opens a physical GPU."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile

from test_multiprocess import BACKEND, DISPLAY, ENGINE, LINUX, POLICY, TESTS, Suite, counters, digest, write_json
import build_cpu_icd
import build_linux_drm_probe
import build_linux_icd

SHARED = BACKEND / 'SharedLKL'
KERNEL = ENGINE / 'Kernel'
CPU_POLICY = (POLICY + ' (deny iokit-open) (deny file-read* file-write* (subpath "/Users"))')
LAB = '-DREADY_SHARED_LKL_LAB=1'


def take_sources(work, sources):
    """Use the matching 6.12 platform driver and 7.3.8 DRM infrastructure.

    The 7.3.8 driver initializer expects the newer faux bus, absent from
    the LKL core. Both original archives are already inputs of Ready.
    No symlinks, extraction by pathname, binary reuse or downloads.
    """
    required = {
        'lkl': ['drivers/gpu/drm/vgem/vgem_drv.c'],
        'linux': ['drivers/gpu/drm/vgem/vgem_drv.h', 'drivers/gpu/drm/vgem/vgem_fence.c',
                  'drivers/gpu/drm/drm_gem_shmem_helper.c', 'drivers/dma-buf/udmabuf.c'],
    }
    locks = json.loads((KERNEL / 'source.json').read_text())
    original = {}
    for vendor, paths in required.items():
        lock = locks[vendor]
        archive = sources / lock['file']
        if digest(archive) != lock['sha256']:
            raise ValueError(f'Bad source archive for {vendor}')
        pending = set(paths)
        with tarfile.open(archive, 'r|*') as tar:
            for member in tar:
                relative = member.name.partition('/')[2]
                if relative not in pending:
                    continue
                if not member.isfile() or not (1 <= member.size <= 1024 * 1024):
                    raise ValueError(relative)
                target = work / Path(relative).name
                target.write_bytes(tar.extractfile(member).read())
                original[target.name] = digest(target)
                pending.remove(relative)
                if not pending:
                    break
        if pending:
            raise ValueError(f'Missing kernel inputs {pending}')
    for name, dev in [('vgem_drv', '&pdev->dev'), ('udmabuf', 'udmabuf_misc.this_device')]:
        unit = work / (name + '.c')
        text = unit.read_text()
        if name == 'vgem_drv':
            # 7.3.8 drm_driver has no obsolete date field.
            date = '\t.date\t= DRIVER_DATE,\n'
            if text.count(date) != 1:
                raise ValueError('Unexpected DRM driver layout')
            text = text.replace(date, '')
        marker = 'dma_coerce_mask_and_coherent(' + dev + ','
        if text.count(marker) != 1:
            raise ValueError('Unexpected device initialization')
        start = text.rindex('\n', 0, text.index(marker)) + 1
        unit.write_text(text[:start] + '\trk_bind_software_dma(' + dev + ');\n' + text[start:])
    return original


class Shared(Suite):
    def kernel_units(self):
        tree = self.args.tree
        profile = self.out / 'kernel/profile'
        if digest(KERNEL / 'kernel.config') != digest(profile / 'kernel.config'):
            raise ValueError('Ready LKL build profile does not match kernel.config')
        clang = self.args.clang
        if 'clang version 19.' not in self.shell([clang, '--version']):
            raise ValueError('Use upstream LLVM clang 19 as for Engine/Kernel/build.py')
        self.results['upstream'] = take_sources(self.work, self.args.sources)
        self.results['liblkl_sha256'] = digest(self.kernel_dir / 'liblkl.a')
        self.results['config_sha256'] = digest(profile / 'kernel.config')
        units = json.loads((profile / 'objects.json').read_text())
        flags = next(i['flags'] for i in units if i['source'] == 'drivers/dma-buf/dma-buf.c')
        # Mirror tools/lkl/darwin/build.py. Only generated headers come from
        # the profile. Never evaluate commands or flags read from a build.
        required_includes = ['arch/lkl/include', 'arch/lkl/include/generated', 'include',
                             'arch/lkl/include/uapi', 'arch/lkl/include/generated/uapi',
                             'include/uapi', 'include/generated/uapi']
        if [f[2:].removeprefix('./') for f in flags if f.startswith('-I')] != required_includes:
            raise ValueError('Unexpected kernel include order')
        common = [clang, '--target=arm64-apple-macos15.4', '-mmacosx-version-min=15.4',
                  '-ffreestanding', '-nostdinc', '-I', profile / 'include', '-I', profile / 'lib',
                  '-I', tree / 'lib/raid6']
        for d in required_includes:
            common.extend(['-I', (profile if 'generated' in d else tree) / d])
        for h in ('compiler-version.h', 'kconfig.h', 'compiler_types.h'):
            common.extend(['-include', tree / 'include/linux' / h])
        common.extend(['-D__KERNEL__', '-include', tree / 'tools/lkl/darwin/macho_section_compat.h',
                       LAB, '-include', SHARED / 'LabDMA.h', '-D__DISABLE_EXPORTS',
                       '-std=gnu11', '-fshort-wchar', '-funsigned-char', '-fno-common',
                       '-fno-strict-aliasing', '-fno-builtin', '-fPIC', '-fno-stack-protector', '-O2', '-w'])
        objects = []
        for name in ('vgem_drv', 'vgem_fence', 'drm_gem_shmem_helper', 'udmabuf', 'LabDMA', 'LinuxDRM'):
            source = (SHARED if name[0].isupper() else self.work) / (name + '.c')
            obj = self.work / (name + '.o')
            self.shell([*common, f'-DKBUILD_MODFILE="drivers/{name}"', f'-DKBUILD_BASENAME="{name}"',
                        f'-DKBUILD_MODNAME="{name}"', f'-D__KBUILD_MODNAME=kmod_{name}', '-c', source, '-o', obj])
            objects.append(obj)
        self.shared_link = [*self.kernel_link(), LAB, '-I', SHARED, '-I', TESTS, '-Wno-missing-field-initializers',
                            *objects, SHARED / 'Render.c', TESTS / 'lab_dma.c', *self.iokit]

    def offline(self, name, *args, timeout=60, extra=None, policy=CPU_POLICY):
        env = dict(PATH='/usr/bin:/bin', TMPDIR=str(self.work) + '/', HOME=str(self.work))
        if extra:
            env.update(extra)
        command = ['/usr/bin/sandbox-exec', '-p', policy, self.work / name, *map(str, args)]
        # Peer.c authenticates ./shared-owner. A profile-specific owner
        # needs its own working directory as well as a private image.
        result = subprocess.run(command, cwd=(self.work / name).parent, env=env, text=True, capture_output=True,
                                errors='replace', timeout=timeout)
        if result.returncode:
            phases = (counters(result.stdout, 'RK_SESSION') + counters(result.stderr, 'RK_ARM_ADMIT') +
                      counters(result.stderr, 'RK_LIBRARY_PAGE_ERROR'))
            raise RuntimeError(f'{name}: exit {result.returncode}, session/admission {phases}')
        rows = counters(result.stderr, 'LAB_DMA')
        if len(rows) != 1:
            raise ValueError('Missing simulated DMA accounting')
        dma, = rows
        assert dma['claims'] == dma['releases'] == 1 and not dma['residual'] and not dma['uncertain']
        assert not dma['refused'] and dma['peak'] + dma['reserve'] + dma['margin'] == dma['limit'] == 512 << 20
        # Keep the diagnostics separate from the per-client pass/fail.
        self.diagnostics = {
            'preloader_reserve': result.stderr.count('Warning: failed to reserve'),
            'lkd_map_shared': result.stderr.count('lkd: mm: MAP_SHARED'),
            'helper_vk_device_lost': result.stderr.count('Failed to initialize instance extensions, res -4'),
            'memory': counters(result.stderr, 'READY_LINUX_MEMORY'),
            'darwin_admissions': counters(result.stderr, 'RK_ARM_ADMIT'),
            'library_pages': counters(result.stderr, 'RK_LIBRARY_PAGES'),
        }
        return result.stdout, dma

    def tasks(self):
        name = 'lkl-tasks'
        self.compile(name, [*self.shared_link, TESTS / 'lkl_render.c'])
        self.verify(name)
        output, dma = self.offline(name)
        runs = counters(output, 'LKL_TASK')
        assert len(runs) == 4 and 'PASS shared Linux' in output
        for i, row in enumerate(runs):
            assert row['round'] == i and row['cancel'] == i % 2
            assert row['separate_files'] == row['separate_pid'] == row['transferred'] == 1
            assert row['closed'] == 3 and row['copied'] == (0 if row['cancel'] else 32768)
        assert dma['slots'] == 3 and dma['retired'] == 9
        self.results['kernel_tasks'] = dict(simulated_dma=dma, tests=runs)
        print('ok 4 Linux task pairs, VGEM PRIME, sync_file, cancellation, release', flush=True)

    def clients(self):
        self.compile('shared-owner', [*self.shared_link, SHARED / 'Owner.c', SHARED / 'Driver.c',
                                      TESTS / 'shared_owner.c'])
        self.client_include = [LAB, '-I', self.kernel_dir / 'include', '-I', SHARED, '-I', TESTS]
        self.compile('peer.o', [*self.c, *self.client_include, '-c', SHARED / 'Peer.c'])
        self.compile('shared-peer', [*self.c, *self.client_include, self.work / 'peer.o', TESTS / 'shared_peer.c'])
        self.verify('shared-owner')
        self.verify_client('shared-peer')
        symbols = self.shell(['nm', self.work / 'shared-owner'])
        if '_vkCreateDevice' in symbols or 'QtQuick' in symbols:
            raise ValueError('The kernel owner must remain headless')
        self.results['processes'] = []
        for clients, mode in [(1, 'normal'), (2, 'normal'), (3, 'normal'), (4, 'normal'), (8, 'normal'),
                              (2, 'restart'), (2, 'drop')]:
            output, report = self.session(clients, mode, 'shared-peer')
            checks = counters(output, 'RK_CHECKED')
            assert len(checks) == clients + (mode == 'restart') - (mode == 'drop')
            for entry in checks:
                assert entry['sent'] == 64 * entry['packets'] and entry['received'] == 104 * entry['packets']
                assert entry['bytes'] == (0 if mode == 'drop' or entry['role'] == 0 else 16384)
            self.results['processes'].append(dict(**report, verified=checks))
        print('ok isolated exec clients (1, 2, 3, 4, 8), producer restart and abandoned write', flush=True)

    def verify_client(self, name):
        self.verify(name)
        symbols = self.shell(['nm', self.work / name])
        for item in ('_ready_linux_gpu_start', '_lkl_init', '_opci_claim', '_lkl_start_kernel', '_rk_kernel_ioctl'):
            if item in symbols:
                raise ValueError(f'Owner entry point linked into {name}')

    def build_elf(self):
        opts = self.icd_args(True)
        includes = [*self.client_include, '-Wno-missing-field-initializers']
        units = [v for v in opts if isinstance(v, Path) and v.suffix in ('.S', '.c')]
        common = [v for v in opts if v not in units and not str(v).startswith('-Wl,')]
        self.elf_link = [self.work / 'peer.o']
        for unit in [*units, SHARED / 'DriverClient.c']:
            name = 'elf-' + unit.stem + '.o'
            self.compile(name, [*common, *includes, '-c', unit])
            self.elf_link.append(self.work / name)
        self.compile('shared-elf', [*common, *includes, *self.sdk11, '-Wl,-dead_strip',
                     TESTS / 'shared_elf.c', *self.elf_link])
        self.verify_client('shared-elf')
        self.compile('elf-loader.o', [*common, *includes, '-c', BACKEND / 'src/nvml_elf_probe.c'])
        self.elf_link.append(self.work / 'elf-loader.o')
        if self.args.libdrm:
            path = build_linux_drm_probe.build(self, self.args.libdrm, self.args.zig)
            output, report = self.session(2, 'normal', 'shared-elf', 'libdrm', path)
            probes = counters(output, 'RK_LIBDRM')
            files = counters(output, 'RK_ELF')
            assert len(probes) == len(files) == 2 and all(r['status'] == 0 for r in probes)
            for f in files:
                assert f['versions'] == f['opens'] == 2 and f['caps'] == f['exports'] == 1
                assert f['imports'] == 3 and f['refused'] == 1 and not f['reclaimed'] and not f['status']
            self.results['libdrm'].update(session=report, clients=files)
            print('ok two clients using Linux ARM64 libdrm, round-trip PRIME and close', flush=True)
        for icd in self.args.vendor_icd:
            if icd.name not in ('libvulkan_radeon.so', 'libEGL_nvidia.so.620.85.02'):
                raise ValueError('Use a prepared Ready vendor ICD input')
            output, report = self.session(2, 'normal', 'shared-elf', 'icd', icd)
            report.update(name=icd.name, sha256=digest(icd))
            for tag in ('ICD', 'NEGOTIATE', 'INSTANCE', 'ADAPTER', 'BOUNDARY', 'RK_DISCOVERY', 'RK_MISSING'):
                report[tag.lower()] = counters(output, tag)
            assert len(report['icd']) == len(report['rk_discovery']) == len(report['boundary']) == 2
            assert all(i['loaded'] == 0 for i in report['icd'])
            self.results.setdefault('discovery_only', []).append(report)
            print('recorded offline vendor discovery', icd.name, report['rk_discovery'], flush=True)

    def session(self, clients, mode, binary, *args, extra=None, timeout=60):
        output, dma = self.offline('shared-owner', clients, mode, './' + binary, *args,
                                   extra=extra, timeout=timeout)
        return self.check_session(output, dma, clients, mode)

    @staticmethod
    def check_session(output, dma, clients, mode):
        workers = sorted(counters(output, 'RK_WORKER'), key=lambda w: w['index'])
        groups = counters(output, 'RK_PAIR')
        session, = counters(output, 'RK_SESSION')
        kernel, = counters(output, 'RK_KERNEL')
        expected = clients + (clients // 2 if mode == 'restart' else 0)
        assert kernel == dict(starts=1, stops=1, physical=0, status=0)
        assert session['participants'] == session['expected'] == expected == len(workers)
        assert session['relaunches'] == expected - clients and not session['status']
        assert len(groups) == clients // 2 and all(r['different_tasks'] == r['imports'] == 1 for r in groups)
        for w in workers:
            lost = mode == 'drop' and w['role'] == 0
            assert w['ok'] and not w['signal'] and not w['status'] and w['closed'] == int(not lost)
            assert w['exit'] == (42 if lost else 0) and w['rejected'] >= 14 and w['ioctls'] > 0
            assert not w['during_render'] and w['created'] + w['imports'] == w['retired']
            assert w['copies'] == (0 if mode == 'drop' else 16384 if w['role'] < 2 else 32768)
        assert dma['retired'] == 1 + sum(w['created'] for w in workers)
        return output, dict(mode=mode, clients=clients, kernel=kernel, workers=workers, pairs=groups,
                            simulated_dma=dma, session=session)

    def build_vulkan(self):
        self.drivers = {}
        if self.args.software_icd:
            self.drivers['darwin'] = build_cpu_icd.verify(self.args.software_icd, self.work)
        if self.args.linux_icd:
            self.drivers['linux'] = build_linux_icd.verify(self.args.linux_icd)
        self.results['software_icd'] = {key: dict(revision=build_cpu_icd.REVISION, sha256=digest(value))
                                        for key, value in self.drivers.items()}
        prepare = ('import runpy,sys; from pathlib import Path; '
                   'sys.path.insert(0,sys.argv[1]); import build_probes; '
                   'w=Path(sys.argv[2]); build_probes.write_triangle_header(w,local=True); '
                   'runpy.run_path(str(Path(sys.argv[1])/"vulkan/generate.py"))["generate"]('
                   'Path(sys.argv[3]),w/"ReadyVkGuest.inc")')
        self.shell([sys.executable, '-B', '-c', prepare, LINUX, self.work, self.sdk])
        self.vkflags = ['-I', self.work, '-I', LINUX / 'bridge', *self.vk,
                        '-Wno-missing-field-initializers', '-DREADY_LOCAL_RENDER']
        self.compile('triangle.o', [*self.c, *self.vkflags, '-DREADY_LOCAL_DARWIN',
                                    '-c', LINUX / 'tests/triangle.c'])
        self.compile('client.o', [*self.c, *self.vkflags, '-c', LINUX / 'tests/local_vulkan.c'])
        self.compile('decoder.o', [*self.cxx, *self.vk, '-c', LINUX / 'vulkan/ReadyLinuxVulkan.cpp'], True)
        objects = [self.work / (n + '.o') for n in ('client', 'triangle', 'decoder')]
        common = [*self.cxx, *self.client_include, '-Wall', '-Wextra', *self.vkflags,
                  '-Werror', '-Wno-unused-parameter', LINUX / 'tests/shared_vulkan.cpp', *objects]
        if 'darwin' in self.drivers:
            self.compile('shared-vulkan', [*common, self.work / 'peer.o'], True)
            self.verify_client('shared-vulkan')
        if 'linux' in self.drivers:
            self.compile('shared-linux-vk', [*common, '-DREADY_LOCAL_ELF_ICD', '-DLEGACY_X18',
                         '-Wl,-dead_strip', *self.layout, *self.elf_link], True)
            self.verify_client('shared-linux-vk')
        undefined = self.shell(['nm', '-u', self.work / 'client.o']).split()
        assert not set(undefined).intersection({'_connect', '_socket', '_send', '_sendmsg', '_recv', '_recvmsg'})
        self.results['vulkan'] = []

    def render(self, clients, mode, draws, guest=None, extra=None, aligned=False, driver='darwin'):
        args = [self.drivers[driver], draws]
        if guest:
            args.append(guest)
        env = dict(extra or {})
        if aligned:
            env['READY_TEST_ALIGN'] = '1'
        exe = 'shared-linux-vk' if driver == 'linux' else 'shared-vulkan'
        output, report = self.session(clients, mode, exe, *args, extra=env, timeout=300)
        self.check_render(output, report, draws, aligned, driver, 'wine-linux-x64' if guest else 'darwin-arm64')

    def check_render(self, output, report, draws, aligned, driver, runtime):
        vk = sorted(counters(output, 'RK_VULKAN'), key=lambda r: r['role'])
        assert len(vk) == report['session']['participants']
        triangles = counters(output, 'READY_LOCAL_TRIANGLE')
        assert len(triangles) == len(vk) and all(t['errors'] == 0 for t in triangles)
        for item in vk:
            reader = item['role'] == 1
            frames = 240 if reader else 120
            assert item['type'] == 4 and item['wine'] == int(runtime.startswith('wine-'))
            assert item['frames'] == frames == item['submits'] and item['draws'] == frames * draws
            assert item['first_120_ns'] > 0 and item['validated_pixels'] == frames * 4096
            assert item['after_exit'] == (120 if reader else 0)
            assert item['transferred'] == (0 if item['role'] == 0 else 16384)
            assert item['fill_copy_bytes'] == 16384 and not item['residual'] and not item['failures']
        if aligned:
            assert min(pair['overlap_ns'] for pair in report['pairs']) > 0
        if driver == 'linux':
            negotiations = counters(output, 'NEGOTIATE')
            assert len(negotiations) == len(vk) and all(r['status'] == 0 for r in negotiations)
            self.diagnostics['missing'] = counters(output, 'RK_MISSING')
        report.update(draws_per_submit=draws, aligned_start=aligned, diagnostics=self.diagnostics, vk=vk, icd=driver,
                      runtime=runtime)
        self.results['vulkan'].append(report)
        write_json(self.work / 'results.json', self.results)
        print('ok local Vulkan', driver, runtime, report['clients'], report['mode'], draws, flush=True)

    def darwin_wine(self):
        """Use only the signed development host, its untouched Wine tree and new private prefixes."""
        app = self.args.darwin
        if app.name != 'ReadyEngine.app' or app.is_relative_to('/Applications') or \
                app.is_relative_to(Path.home() / 'Applications'):
            raise ValueError('Provide an isolated ReadyEngine.app made for testing, outside Applications')
        binary = app / 'Contents/MacOS/ReadyEngine'
        wine = app / 'Contents/Resources/Engine/wine'
        unix = Path('lib/wine/aarch64-unix')
        for item in (binary, wine / 'bin/wineserver', wine / unix / 'win32u.so'):
            if not item.resolve(strict=True).is_relative_to(app):
                raise ValueError('Wine must be bundled inside the test host')
        self.shell(['codesign', '--verify', '--strict', app])
        names = set(re.findall(rb'\x00(libvulkan\.1(?:\.[0-9]+)*\.dylib)\x00',
                               (wine / unix / 'win32u.so').read_bytes()))
        if len(names) != 1:
            raise ValueError('Expected a single Vulkan loader SONAME in win32u')
        soname = names.pop().decode('ascii')
        fixture = self.work / 'arm'
        fixture.mkdir(mode=0o700)
        arm = '-DREADY_LOCAL_WINE_ARM'
        self.compile('arm/shared-owner', [*self.shared_link, arm, SHARED / 'Owner.c', SHARED / 'Driver.c',
                                          TESTS / 'shared_owner.c'])
        self.verify('arm/shared-owner')
        self.shell([self.args.mingw / 'bin/x86_64-w64-mingw32-clang', '-O2', '-Wall', '-Wextra', '-Werror',
                    *self.vkflags, arm, LINUX / 'tests/triangle.c', '-o', fixture / 'arm-triangle.exe'])
        channel = [DISPLAY / 'ReadyLibraryChannel.cpp', DISPLAY / 'tests/library_crosspage.cpp',
                   '-framework', 'Security', '-framework', 'CoreFoundation']
        self.compile('arm/library-page-client', [*self.cxx, '-Wall', '-Wextra', '-Werror', *channel], True)
        self.verify_client('arm/library-page-client')
        self.compile('arm/' + soname, [*self.cxx, *self.client_include, '-Wall', '-Wextra', *self.vkflags, arm,
                     '-DREADY_LIBRARY_WINE_TEST', *channel,
                     '-Werror', '-Wno-unused-parameter', LINUX / 'tests/shared_vulkan.cpp', self.work / 'client.o',
                     self.work / 'decoder.o', '-fvisibility=hidden', '-dynamiclib', '-DREADY_LOCAL_ELF_ICD',
                     '-DLEGACY_X18', *self.elf_link, '-Wl,-dead_strip', '-Wl,-exported_symbol,_vkGetInstanceProcAddr',
                     '-Wl,-exported_symbol,_vkGetDeviceProcAddr', '-Wl,-install_name,@rpath/' + soname], True)
        self.verify_client('arm/' + soname)
        # Use the normal Ready Wine search directory. The sole extra file in
        # this private view is the diagnostic Vulkan API, never a replaced DLL.
        view = fixture / 'wine'
        (view / unix).mkdir(parents=True, mode=0o700)
        for name in ('bin', 'share', 'lib/wine/aarch64-windows', 'lib/wine/i386-windows'):
            (view / name).symlink_to(wine / name, target_is_directory=True)
        for item in (wine / unix).iterdir():
            (view / unix / item.name).symlink_to(item)
        (view / unix / soname).symlink_to(fixture / soname)
        policy = CPU_POLICY + ' (deny file-write* (subpath ' + json.dumps(str(app)) + '))'
        for parent in app.parents:
            policy += ' (allow file-read-metadata (literal ' + json.dumps(str(parent)) + '))'
        policy += ' (allow file-read* (subpath ' + json.dumps(str(app)) + '))'
        sandbox = ['/usr/bin/sandbox-exec', '-p', policy]

        def boot_env(home):
            return dict(PATH='/usr/bin:/bin', HOME=str(home), TMPDIR=str(home) + '/', WINEARCH='win64',
                        WINEDEBUG='-all', WINEPREFIX=str(home / 'prefix'), READY_WINE_DIR=str(wine),
                        READY_WINE_GPU='0', READY_WINE_SCREEN='off',
                        WINEDLLOVERRIDES='winemenubuilder.exe,mscoree,mshtml,winemac.drv,winevulkan=d')

        def launch(home, *args, timeout=90):
            return subprocess.run([*sandbox, *args], env=boot_env(home), cwd=fixture, stdin=subprocess.DEVNULL,
                                  capture_output=True, timeout=timeout, check=True).stdout

        layout = json.loads(launch(fixture, binary, '--windows-host-probe'))
        if not (layout['profileBuild'] and layout['pageSize'] == 4096 and layout['sharedDataMapResult'] == 0
                and layout['fileOffset4KiBMapErrno'] == 0):
            raise ValueError('Ready development build with a verified 4 KiB cross-architecture layout required')
        self.results['darwin_guest'] = dict(page=4096, host=digest(binary), pe=digest(fixture / 'arm-triangle.exe'),
                                            loader=soname, signed=True)
        if shutil.disk_usage('/private/tmp').free < (4 << 30):
            raise ValueError('Insufficient private scratch space for three independent Wine prefixes')
        with tempfile.TemporaryDirectory(dir='/private/tmp', prefix='rkarm-') as name:
            root, homes = Path(name), []
            try:
                for key in ('0', '1', '3'):
                    home = root / key
                    home.mkdir(mode=0o700)
                    homes.append(home)
                    launch(home, binary, '--wine', 'wineboot', '-u', timeout=160)
                    launch(home, wine / 'bin/wineserver', '-w')
                    assert (home / 'prefix/system.reg').is_file()
                print('ok three independent Wine Darwin prefixes', flush=True)
                env = dict(READY_LAB_ARM_HOME=str(root), READY_LAB_ARM_HOST=str(binary), READY_LAB_ARM_WINE=str(view),
                           READY_LAB_ARM_DRIVER=str(self.drivers['linux']), READY_LAB_ARM_TEST=str(fixture / 'arm-triangle.exe'),
                           READY_TEST_ALIGN='1')
                out, dma = self.offline('arm/shared-owner', 2, 'restart', '--darwin-arm', extra=env,
                                        policy=policy, timeout=300)
            finally:
                for home in homes:
                    launch(home, wine / 'bin/wineserver', '-w')
                self.shell(['codesign', '--verify', '--strict', app])
        out, report = self.check_session(out, dma, 2, 'restart')
        admitted = self.diagnostics['darwin_admissions']
        assert sorted((r['role'], r['result'], r['page']) for r in admitted) == [(i, 0, 4096) for i in (0, 1, 3)]
        pages, = self.diagnostics['library_pages']
        assert pages == dict(owner=4096, client=16384, width=1680, height=1053, frames=5, bytes=1680*1053*4*5)
        self.check_render(out, report, 1, True, 'linux', 'wine-darwin-arm64')

    def wine(self):
        sys.path.insert(0, str(LINUX))
        from build_resident import VULKAN_SOURCES
        from wine_layout import verify_wine
        runtime = self.args.linux
        wine, root, host = [(runtime / name).resolve(strict=True) for name in ('wine', 'rootfs', 'host')]
        verify_wine(wine, root, vulkan=True)
        library = host / 'libvulkan.so.1'
        vulkan = json.loads((host / 'vulkan.json').read_text())
        if vulkan != dict(abi=2, target='x86_64-linux', sha256=digest(library),
                          sources={n: digest(LINUX / n) for n in VULKAN_SOURCES}):
            raise ValueError('The guest Vulkan ABI or receipt is stale')
        tree = self.args.lkd
        spec = json.loads((LINUX / 'source.json').read_text())['host']
        for checkout, rev in ((tree, spec['commit']), (tree / 'fex', spec['fexSubmodule'])):
            if self.shell(['git', '-C', checkout, 'rev-parse', 'HEAD']).strip() != rev or \
                    self.shell(['git', '-C', checkout, 'status', '--porcelain', '--untracked-files=no']):
                raise ValueError('LKD or FEX revision differs from the Ready source lock')
        fixture = self.work / 'guest'
        fixture.mkdir(mode=0o700)
        prepare = ('import sys; from pathlib import Path; sys.path.insert(0,sys.argv[1]); '
                   'import test_in_process as t; t.build_guest_module(Path(sys.argv[2]),Path(sys.argv[3]),local=True)')
        self.shell([sys.executable, '-B', '-c', prepare, LINUX, tree, fixture], timeout=600)
        module = fixture / 'build/libfexdarwin-run.dylib'
        self.verify(str(module.relative_to(self.work)))
        self.shell([self.args.mingw / 'bin/x86_64-w64-mingw32-clang', '-O2', '-Wall', '-Wextra',
                    '-Werror', *self.vkflags, '-I', fixture / 'fexdarwin/src', LINUX / 'tests/triangle.c',
                    '-o', fixture / 'local-triangle.exe'])
        self.results['guest'] = dict(abi=2, lkd=spec['commit'], fex=spec['fexSubmodule'], page=16384,
                                     pe=digest(fixture / 'local-triangle.exe'), vulkan=vulkan['sha256'])
        for driver in self.drivers:
            self.wine_run(driver, fixture, library, vulkan, module, root, wine)

    def wine_run(self, driver, fixture, library, vulkan, module, root, wine):
        if shutil.disk_usage('/private/tmp').free < (4 << 30):
            raise ValueError('Insufficient private scratch space for three independent Wine prefixes')
        with tempfile.TemporaryDirectory(dir='/private/tmp', prefix='rk-') as name:
            scratch = Path(name)
            for sub in ('home/0', 'home/1', 'home/3', 'pe', 'vk'):
                (scratch / sub).mkdir(parents=True, mode=0o700)
            shutil.copyfile(fixture / 'local-triangle.exe', scratch / 'pe/local-triangle.exe')
            shutil.copyfile(library, scratch / 'vk/libvulkan.so.1')
            assert digest(scratch / 'vk/libvulkan.so.1') == vulkan['sha256']
            # Match ReadyInProcess before spawning the host. A Darwin
            # nano region can split Wine's high syscall address range.
            env = dict(MallocNanoZone='0', FEXDARWIN_LKD='1', FEXDARWIN_ROOT=str(root), FEXDARWIN_ROOT_RO='1',
                       READY_LAB_HOME=str(scratch / 'home'), READY_LAB_WINE=str(wine),
                       READY_LAB_TEST=str(scratch / 'pe'), READY_LAB_VK=str(scratch / 'vk'))
            self.render(2, 'restart', 1, guest=module, extra=env, aligned=True, driver=driver)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--engine-build', type=Path, required=True)
    parser.add_argument('--tree', type=Path, required=True, help='Ready prepared kernel source tree')
    parser.add_argument('--sources', type=Path, required=True, help='directory of the two pinned Linux archives')
    parser.add_argument('--work', type=Path, required=True, help='new private scratch directory outside /Users')
    parser.add_argument('--clang', type=Path, default=Path('/opt/homebrew/opt/llvm@19/bin/clang-19'))
    parser.add_argument('--software-icd', type=Path, help='output of Scripts/build_cpu_icd.py')
    parser.add_argument('--linux-icd', type=Path, help='output of Scripts/build_linux_icd.py')
    parser.add_argument('--libdrm', type=Path, help='libdrm archive pinned by Engine/RADV/build-linux.sh')
    parser.add_argument('--zig', type=Path, help='the Zig compiler pinned by Linux Wine')
    parser.add_argument('--vendor-icd', type=Path, action='append', default=[], help='ELF discovery without PCI')
    parser.add_argument('--linux', type=Path, help='isolated prepared Linux runtime with Vulkan v2')
    parser.add_argument('--darwin', type=Path, help='isolated signed 4 KiB development ReadyEngine.app with Wine/FEX')
    parser.add_argument('--lkd', type=Path, help='pinned build_host.py source tree with FEX core built')
    parser.add_argument('--mingw', type=Path, help='LLVM MinGW compiler directory')
    args = parser.parse_args()
    if sys.platform != 'darwin' or os.uname().machine != 'arm64' or not __debug__:
        parser.error('Native Apple Silicon Python with assertions is required')
    for key in ('engine_build', 'tree', 'sources', 'clang'):
        setattr(args, key, getattr(args, key).resolve(strict=True))
    args.vendor_icd = [p.resolve(strict=True) for p in args.vendor_icd]
    if args.libdrm and not args.zig:
        parser.error('The libdrm test requires --zig')
    for key in ('software_icd', 'linux_icd', 'linux', 'darwin', 'lkd', 'mingw', 'libdrm', 'zig'):
        if getattr(args, key):
            setattr(args, key, getattr(args, key).resolve(strict=True))
    if (args.linux or args.lkd) and not all((args.linux_icd or args.software_icd, args.linux, args.lkd, args.mingw)):
        parser.error('Wine Linux checks require a software ICD, --linux, --lkd and --mingw')
    if args.darwin and not (args.linux_icd and args.mingw):
        parser.error('Wine Darwin checks require --linux-icd and --mingw')
    if args.mingw and not (args.linux or args.darwin):
        parser.error('--mingw requires --linux or --darwin')
    args.sdk = args.engine_build / 'vulkan'
    args.qt = None
    work = args.work.resolve()
    if work.is_relative_to('/Users'):
        parser.error('Use a new private scratch directory outside /Users')
    work.mkdir(mode=0o700)
    if work.stat().st_mode & 0o077:
        raise ValueError('Scratch directory is not private')
    lab = Shared(work, args)
    lab.results.update(schema=1, lab='shared_lkl', compositor=False, pci_enabled=False)
    lab.kernel_units()
    lab.tasks()
    lab.clients()
    write_json(work / 'results.json', lab.results)
    if args.linux_icd or args.vendor_icd or args.libdrm:
        lab.build_elf()
        write_json(work / 'results.json', lab.results)
    if args.software_icd or args.linux_icd:
        lab.build_vulkan()
        for driver in lab.drivers:
            for n in (1, 2, 4, 8):
                lab.render(n, 'normal', 1, driver=driver)
            lab.render(2, 'restart', 1, aligned=True, driver=driver)
            lab.render(2, 'normal', 128, aligned=True, driver=driver)
        if args.linux:
            lab.wine()
        if args.darwin:
            lab.darwin_wine()


if __name__ == '__main__':
    main()
