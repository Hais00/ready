#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Ready's offline CPU lab. Never discovers, acquires or loads a physical GPU."""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
ENGINE = ROOT / 'Engine'
BACKEND = ENGINE / 'Backend'
SRC = BACKEND / 'src'
TESTS = BACKEND / 'tests'
DISPLAY = ENGINE / 'Host/DisplayLibrary'
DIRECT = ENGINE / 'Host/DirectVulkan'
LINUX = ENGINE / 'LinuxWine'
TELEMETRY = ROOT / 'Sources/ReadyTelemetry'
POLICY = '(version 1) (allow default) (deny network-outbound (remote ip)) (deny network-inbound (local ip))'


def offline(work, command, *, launch=False, timeout=180, extra=None):
    env = dict(PATH='/usr/bin:/bin:/usr/sbin:/sbin:/opt/homebrew/bin', TMPDIR=str(work) + '/')
    if extra:
        env.update(extra)
    return subprocess.run(['/usr/bin/sandbox-exec', '-p', POLICY, *command], env=env, cwd=work if launch else ROOT,
                          timeout=timeout, text=True, capture_output=True, check=True)


# Preserve only numeric counters and the stream's SHA. Never collect raw
# driver logging, memory addresses, command lines or private paths.
def counters(output, tag):
    result = []
    for line in output.splitlines():
        if line.startswith(tag + ' '):
            record = {}
            for field in line.split()[1:]:
                key, value = field.split('=', 1)
                if key == 'sha256' and re.fullmatch('[a-f0-9]{64}', value):
                    record[key] = value
                elif re.fullmatch('[a-z0-9_]+', key):
                    record[key] = float(value) if '.' in value else int(value)
            result.append(record)
    return result


def decoder_costs(stderr):
    rows = {}
    for line in stderr.splitlines():
        if not line.startswith('READY_LINUX_VK_COST '):
            continue
        fields = dict(pair.split('=', 1) for pair in line.split()[1:])
        name = fields.pop('op')
        assert re.fullmatch('[A-Za-z0-9_]+', name)
        values = rows.setdefault(name, {})
        for key, value in fields.items():
            assert value.isdecimal()
            values[key] = values.get(key, 0) + int(value)
    if not rows:
        raise ValueError('Missing decoder profile')
    return rows


def digest(path):
    with path.open('rb') as binary:
        return hashlib.file_digest(binary, 'sha256').hexdigest()


def write_json(path, value):
    pending = path.with_suffix('.tmp')
    pending.write_text(json.dumps(value, indent=2, sort_keys=True, allow_nan=False) + '\n')
    pending.replace(path)


class Suite:
    def __init__(self, work, options):
        self.work = work
        self.args = options
        self.sdk = options.sdk
        self.qt = options.qt
        self.out = options.engine_build
        self.kernel_dir = self.out / 'kernel/lkl'
        self.vk = ['-I', self.sdk / 'include']  # before the Mac's own headers, which xcrun puts ahead of -isystem
        self.c = ['-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                  '-I' + str(SRC), '-I' + str(BACKEND / 'openpci'), '-I' + str(TELEMETRY / 'include')]
        self.lkl = [*self.c, '-fblocks', '-DLKL_HOST_CONFIG_POSIX', '-DLKL_MMU_HOST_ACCESS',
                    '-DLKL_USER_PAGE_SIZE=65536', '-I' + str(self.kernel_dir / 'include'),
                    '-I' + str(ENGINE / 'Kernel/host-include')]
        self.cxx = ['-std=c++17', '-O2']
        self.qtcore = ['-include', 'arm_acle.h', '-F' + str(self.qt / 'lib'),
                       '-Wl,-rpath,' + str(self.qt / 'lib'), '-framework', 'QtCore'] if self.qt else []
        self.iokit = ['-Wl,-dead_strip', '-framework', 'IOKit', '-framework', 'CoreFoundation']
        self.sdk11 = ['-Wl,-platform_version,macos,11.0,11.0', '-Wl,-no_fixup_chains']
        self.layout = ['-Wl,-segalign,0x4000,-pagezero_size,0x200000000',
                       '-Wl,-x86_64_layout_emulation', *self.sdk11]
        self.results = dict(schema=1, gpu_claims=0, hardware=False, controls=[], receipts={}, incomplete=[])

    def shell(self, args, *, test=False, timeout=180, env=None):
        return offline(self.work, args, launch=test, timeout=timeout, extra=env).stdout

    def compile(self, name, args, cxx=False):
        self.shell(['clang++' if cxx else 'clang', *args, '-o', self.work / name])

    def verify(self, name):
        binary = self.work / name
        before = digest(binary)
        self.shell(['codesign', '--verify', '--strict', binary])
        assert before == digest(binary)
        self.results['receipts'][name] = dict(sha256=before, verified=True)

    def execute(self, name, *args, env=None):
        output = self.shell([self.work / name, *args], test=True, env=env)
        label = name + ''.join(' ' + arg for arg in args if isinstance(arg, str) and arg.startswith('--'))
        self.results['controls'].append(label)
        print('ok', label, flush=True)
        return output

    def controls(self):
        for name, file in [('window', 'dma_window_test.c'), ('placement', 'module_placement_test.c')]:
            self.compile(name, [*self.c, TESTS / file])
            self.execute(name)
        self.compile('child_transport.o', [*self.c, '-DREADY_LAB_NATIVE_CHILD', '-IEngine/LinuxWine/bridge',
                     '-Wno-missing-field-initializers', '-c', LINUX / 'tests/child_transport.c'])
        self.compile('child_transport', [*self.cxx, LINUX / 'tests/native_child_transport.cpp',
                                        self.work / 'child_transport.o'], True)
        self.results['linux_child'] = counters(self.execute('child_transport'), 'CHILD')
        for name, source, extras in [
            ('workers', LINUX / 'tests/dynamic_workers.cpp', ['-fno-exceptions']),
            ('wire', LINUX / 'tests/vulkan_wire.cpp', [*self.vk, LINUX / 'vulkan/ReadyLinuxVulkan.cpp']),
            ('heap', LINUX / 'tests/descriptor_heap.cpp', [*self.vk, LINUX / 'vulkan/ReadyLinuxVulkan.cpp']),
            ('devices', LINUX / 'tests/guest_devices.cpp', [*self.vk, LINUX / 'vulkan/ReadyLinuxVulkan.cpp']),
            ('pipelines', LINUX / 'tests/pipeline_build.cpp', [*self.vk, LINUX / 'vulkan/ReadyLinuxVulkan.cpp']),
            ('import', LINUX / 'tests/vulkan_import.cpp', [*self.vk, LINUX / 'vulkan/ReadyLinuxVulkan.cpp']),
            ('immediate', DIRECT / 'tests/kms-immediate.cpp', self.vk),
            ('mailbox', DIRECT / 'tests/linux-mailbox.cpp', self.vk),
            ('output-queue', DIRECT / 'tests/linux-output-queue.cpp', self.vk),
            ('frame-clock', DISPLAY / 'tests/frame_clock.cpp', []),
            ('pointer', DISPLAY / 'tests/pointer_timeline.cpp', []),
            ('render-target', DISPLAY / 'tests/linux_render_target.cpp', self.qtcore),
            ('linux-graphics', DISPLAY / 'tests/linux_graphics.cpp', self.qtcore),
        ]:
            self.compile(name, [*self.cxx, *extras, source], True)
            self.execute(name)
            if name == 'wire':
                for mode in ('--immediate', '--mailbox', '--triple', '--low-latency'):
                    self.execute(name, mode)
                profile = offline(self.work, [self.work / 'wire'], launch=True,
                                         extra={'READY_LINUX_VK_PROFILE': '1'})
                self.results['wire_costs'] = decoder_costs(profile.stderr)
        self.compile('frame-wait', [*self.c, '-I' + str(DIRECT), DIRECT / 'tests/frame-wait.c'])
        self.execute('frame-wait')
        self.compile('removal', [*self.lkl, TESTS / 'openpci_removal_test.c', *self.iokit])
        self.execute('removal')
        self.compile('memory', [*self.lkl, TESTS / 'driver_memory_test.c', '-Wl,-dead_strip'])
        self.execute('memory')
        self.compile('sensors', [*self.c, TESTS / 'gpu_sensors_test.c', SRC / 'ready_gpu_sensors.c',
                                 TELEMETRY / 'ReadyTelemetry.c'])
        self.execute('sensors')
        self.compile('tuning', [*self.c, TESTS / 'gpu_tuning_test.c', SRC / 'ready_gpu_tuning.c',
                                SRC / 'ready_gpu_led.c', TELEMETRY / 'ReadyTelemetry.c'])
        self.execute('tuning')
        for fixture in ('darwin-queue', 'framebuffer-copy'):
            self.compile(fixture, ['-O1', '-fobjc-arc', '-ffunction-sections', '-fvisibility=hidden',
                                   *self.vk, '-I' + str(TELEMETRY / 'include'), '-Wl,-dead_strip',
                                   '-framework', 'Metal', '-framework', 'AppKit', '-framework', 'QuartzCore',
                                   '-framework', 'IOSurface', DIRECT / 'tests' / (fixture + '.m')])
            self.execute(fixture)

    def dma(self):
        self.compile('sim-session', [*self.lkl, TESTS / 'simulated_session.c', *self.iokit])
        sessions = []
        for profile in ('polaris10', 'navi10', 'navi21', 'tu102'):
            sessions.extend(counters(self.execute('sim-session', profile), 'SESSION'))
        assert len(sessions) == 4 and all(s['claims'] == s['releases'] == 1 for s in sessions)
        src = TESTS / 'dma_budget_test.c'
        self.compile('dma-budget', [*self.lkl, src, *self.iokit])
        output = self.execute('dma-budget', self.work / 'dma.csv')
        report = {tag.lower(): counters(output, tag) for tag in
                  ('BOUNDARY', 'FAULT', 'RANDOM', 'CACHE', 'STREAM', 'SPARSE')}
        assert report['boundary'][0]['calls'] == 1 and not report['boundary'][0]['margin_min']
        report['simulated_sessions'] = sessions
        with (self.work / 'dma.csv').open() as source:
            report['timeline'] = [{k: int(v) for k, v in row.items()} for row in csv.DictReader(source)]
        for row in report['timeline']:
            assert row['charged'] + row['reserve'] + row['margin'] == row['limit']
            assert row['charged'] >= row['useful'] and row['margin'] >= 0
        assert report['random'][0]['residual'] == 0
        assert report['stream'][0]['logical_bytes'] == (8 << 30)
        assert report['stream'][0]['sha256'] == '08166e14b6b18051f50740ee3de5c98ef60b9c76cd64e26ac7409d0b9c4420f0'
        assert len(report['stream']) == 2 and report['stream'][0]['sha256'] == report['stream'][1]['sha256']
        assert report['stream'][0]['charged_peak'] == report['stream'][1]['charged_peak'] == report['sparse'][0]['charged_peak']
        self.results['dma'] = report
        if self.args.sanitize:
            self.compile('sanitized', [*self.lkl, '-O1', '-fsanitize=address,undefined',
                                       '-fno-sanitize-recover=all', src, *self.iokit])
            checked = self.execute('sanitized', self.work / 'sanitized.csv')
            def stable(rows):
                return [{k: v for k, v in row.items() if not k.endswith('_ns')} for row in rows]
            assert stable(counters(checked, 'STREAM')) == stable(report['stream'])
            assert counters(checked, 'SPARSE') == report['sparse']
            def transitions(name):
                with (self.work / name).open() as source:
                    return [{k: v for k, v in row.items() if k != 'ns'} for row in csv.DictReader(source)]
            assert transitions('sanitized.csv') == transitions('dma.csv')

    def kernel_link(self):
        support = [SRC / f'{name}.c' for name in ('lkl_darwin_exec', 'lkl_host_cpu', 'lkl_host_vmap',
                   'lkl_host_tls', 'lkl_linux_varargs', 'ready_driver_memory', 'ready_lkl_pages')]
        return [*self.lkl, *self.layout, '-Wno-missing-declarations', '-fno-stack-protector', *support,
                self.kernel_dir / 'liblkl.a', TESTS / 'lkl_no_modules.S', '-Wl,-dead_strip']

    def kernel(self):
        base = self.kernel_link()
        self.compile('lkl-scaling', [*base, TESTS / 'lkl_scaling.c'])
        self.compile('lab-owner', [*base, TESTS / 'lab_service.c', TESTS / 'lab_dma.c',
                                   '-framework', 'IOKit', '-framework', 'CoreFoundation'])
        self.results['layout'] = {}
        for name, flags in [('native', []), ('sdk11', self.sdk11), ('resident', self.layout)]:
            target = 'layout-' + name
            self.compile(target, [*self.c, '-mmacosx-version-min=26.5', '-DREADY_APPLE_WINDOWS_LAYOUT=1',
                                 '-IEngine/Host', ENGINE / 'Host/ReadyWindowsHost.c', TESTS / 'layout_probe.c', *flags])
            rows = []
            for _ in range(48):
                result = self.shell([self.work / target], test=True)
                rows.extend(counters(result, 'LAYOUT_VA'))
            for row in rows:
                if not row['reserve_kr']:
                    assert not row['release_kr']
            self.results['layout'][name] = {
                'page': counters(result, 'LAYOUT')[0]['page'],
                'trials': len(rows) // 2,
                'collisions_4': sum(r['collision'] for r in rows if r['extra_gib'] == 4),
                'collisions_64': sum(r['collision'] for r in rows if r['extra_gib'] == 64),
                'refusals': sum(bool(r['reserve_kr']) for r in rows),
            }
        self.verify('lkl-scaling')
        self.verify('lab-owner')
        full = self.args.full
        records = []
        for rep in range(3 if full else 1):
            for clients in (1, 2, 4, 8):
                for grouping in (rep % 2, 1 - rep % 2):
                    name = f'lkl-{rep}-{clients}-{grouping}'
                    output = self.shell([self.work / 'lkl-scaling', str(clients), str(grouping),
                                         '10000' if full else '100', '60000' if full else '300'],
                                        test=True, timeout=110)
                    item = {tag.lower(): counters(output, tag) for tag in ('LKL', 'HANDOFF', 'VA')}
                    assert 'PASS isolated LKL' in output and len(item['lkl']) == clients
                    assert len(item['handoff']) == 2 and item['va'][-1]['occupied'] == 0
                    item['repeat'] = rep
                    records.append(item)
                    print('ok', name, flush=True)
                    write_json(self.work / 'kernel.json', records)
        self.results['kernel'] = records

    def icd_args(self, legacy):
        return [*self.lkl, '-Wno-missing-declarations', '-fno-stack-protector', '-DNVML_EMBEDDED',
                  '-DVULKAN_ELF_PROBE', '-DREADY_ICD_BACKEND', '-DREADY_ISOLATED_ICD_LAB',
                  '-IEngine/Host/DirectVulkan', '-IEngine/Host', *self.vk,
                  TESTS / 'lab_icd.c', SRC / 'ready_driver_memory.c', SRC / 'lkl_linux_varargs.c',
                  *[SRC / f'{name}.S' for name in ('nvml_unresolved', 'nvml_varargs_thunks', 'varargs_thunks',
                                                   'elf_setjmp', 'elf_host_veneer', 'elf_tlsdesc_veneer')],
                  '-Wl,-dead_strip', *(['-DLEGACY_X18', *self.sdk11] if legacy else [])]

    def isolation(self):
        common = self.icd_args(True)
        self.compile('lab-peer', [*common, SRC / 'nvml_elf_probe.c', TESTS / 'lab_peer.c'])
        self.verify('lab-peer')
        symbols = self.shell(['nm', '-g', self.work / 'lab-peer'])
        for name in ('_ready_linux_gpu_start', '_lkl_init', '_opci_claim', '_lkl_start_kernel'):
            assert name not in symbols
        fixture = self.work / 'lab-tls.so'
        self.shell(['clang', '-target', 'aarch64-linux-gnu', '-std=c11', '-O1', '-fPIC', '-ffreestanding',
                    '-c', TESTS / 'lab_tls_payload.c', '-o', self.work / 'lab-tls.o'])
        self.shell(['ld.lld', '-m', 'aarch64elf', '-shared', '--hash-style=both', self.work / 'lab-tls.o', '-o', fixture])
        self.compile('lab-tls', [*common, TESTS / 'lab_tls.c'])
        self.results['tls'] = counters(self.execute('lab-tls', fixture), 'TLS')
        assert self.results['tls'][0]['independent_threads'] == 3
        dropped = self.execute('lab-owner', '--drop-test')
        self.results['lost_peer'] = counters(dropped, 'CLIENT')
        assert len(self.results['lost_peer']) == 2 and all(not x['residual'] for x in self.results['lost_peer'])
        self.results['driver_service'] = []
        for icd in [None, *self.args.icd]:
            if icd and icd.name not in ('libEGL_nvidia.so.620.85.02', 'libvulkan_radeon.so'):
                raise ValueError('Provide only an explicit pinned Ready build input')
            # Extra isolation for the optional proprietary loader. No task
            # access, device open, system installation or user profile.
            policy = (POLICY + ' (deny iokit-open) (deny file-read* file-write* (subpath "/Users"))'
                      + ' (allow file-read* file-write* (subpath ' + json.dumps(str(self.work)) + '))')
            if icd:
                policy += ' (allow file-read* (subpath ' + json.dumps(str(icd.resolve().parent)) + '))'
            command = ['/usr/bin/sandbox-exec', '-p', policy, self.work / 'lab-owner']
            if icd:
                command.append(icd.absolute())
            r = subprocess.run(command, cwd=self.work, timeout=60, capture_output=True, text=True,
                               env={'PATH': '/usr/bin:/bin', 'TMPDIR': str(self.work) + '/'})
            if r.returncode or 'PASS single offline LKL owner' not in r.stdout:
                raise RuntimeError(f'Owner/client fixture failed ({r.returncode})')
            keys = ('CLIENT', 'SERVICE', 'PEER', 'ICD', 'NODE', 'NEGOTIATE', 'INSTANCE', 'ADAPTER', 'PROBE', 'BOUNDARY')
            report = {key.lower(): counters(r.stdout, key) for key in keys}
            report['simulated_dma'], = counters(r.stderr, 'LAB_DMA')
            assert report['simulated_dma']['slots'] == 1 and not report['simulated_dma']['residual']
            assert len(report['client']) == 2 and all(not x['residual'] for x in report['client'])
            report['library'] = icd.name if icd else None
            if icd:
                report['sha256'] = digest(icd)
                assert len(report['boundary']) == 2
            self.results['driver_service'].append(report)
            print('ok isolated peers', report['library'], flush=True)
        self.results['incomplete'].append('No driver nodes in CPU LKL. No device or GPU submission attempted.')

    def modules(self):
        # Build individual CPU-testable artifacts, no bundle, profile or
        # keychain. Use the same sources and ABI flags as Engine/Host/build.py.
        qt = self.qt
        version = plistlib.loads((qt / 'lib/QtCore.framework/Resources/Info.plist').read_bytes())['CFBundleVersion']
        rhi = qt / 'include/QtGui' / version / 'QtGui'
        if not (rhi / 'rhi/qrhi.h').is_file():
            raise ValueError(f'Qt {version} RHI headers required')
        self.shell([sys.executable, '-B', BACKEND / 'build.py', '--display-library',
                    '--kernel', self.out / 'kernel', '--nvidia-glue', self.out / 'nvidia/glue',
                    '--nvidia-source', self.out / 'nvidia/source', '--vulkan', self.sdk,
                    '--app-sources', ENGINE / 'Host', '--output', self.work / 'backend'])
        self.verify('backend/ReadyGPU.dylib')
        api = self.shell(['nm', '-gU', self.work / 'backend/ReadyGPU.dylib'])
        assert '_ready_linux_gpu_dma_status_v1' in api and '_ready_direct_vulkan_acquire_backend_v1' in api
        assert '_ready_lkl_control_v1' not in api
        self.compile('direct.o', ['-O2', '-mmacosx-version-min=11.0', *self.vk,
                                  '-c', DIRECT / 'ReadyDirectVulkan.c'])
        qtflags = [*self.qtcore, '-framework', 'QtGui', '-framework', 'QtQml', '-framework', 'QtQuick',
                   '-I' + str(qt / 'include'), '-I' + str(rhi), '-IEngine/Host',
                   '-I' + str(DIRECT), '-I' + str(SRC), '-ISources/ReadyHostedView/include']
        self.compile('libReadyResidentDisplay.dylib', [*self.cxx, *self.vk, *qtflags, '-mmacosx-version-min=11.0',
                     '-dynamiclib', '-DREADY_RESIDENT_DISPLAY_MODULE', '-fvisibility=hidden',
                     '-Wl,-install_name,@rpath/libReadyResidentDisplay.dylib', DISPLAY / 'DisplayLibrary.cpp',
                     DISPLAY / 'ReadyLibraryChannel.cpp', '-framework', 'Security', '-framework', 'CoreFoundation',
                     LINUX / 'vulkan/ReadyLinuxVulkan.cpp', DIRECT / 'ReadyVulkanUploads.cpp', self.work / 'direct.o'], True)
        self.verify('libReadyResidentDisplay.dylib')
        api = self.shell(['nm', '-gU', self.work / 'libReadyResidentDisplay.dylib'])
        assert '_ready_resident_linux_stats_v1' in api
        pyro = self.out / 'pyrowave'
        objc = ['-mmacosx-version-min=26.5', '-O2', '-fobjc-arc', '-fvisibility=hidden', *self.vk,
                '-I' + str(TELEMETRY / 'include')]
        self.compile('pyro.o', [*objc, '-x', 'objective-c++', '-std=c++17', '-I' + str(pyro), '-c',
                                 DIRECT / 'ReadyVulkanPresentPyroWave.mm'], True)
        objects = ['ReadyPresentPainter', 'ReadyNativePresentLayers', 'ReadyKmsSwapchain', 'ReadyVulkanUploads']
        for name in objects:
            self.compile(name + '.o', [*self.cxx, '-mmacosx-version-min=26.5', '-fvisibility=hidden', *self.vk,
                                       '-c', DIRECT / (name + '.cpp')], True)
        # This test library exports only the stats interface. No test can
        # acquire a GPU or start the PyroWave encoder through this handle.
        self.compile('ReadyVulkanPresent.dylib', [*objc, '-dynamiclib',
            '-Wl,-install_name,@rpath/ReadyVulkanPresent.dylib', '-Wl,-rpath,' + str(pyro),
            '-Wl,-exported_symbol,_ready_linux_stats_api_v1', '-Wl,-exported_symbol,_ready_linux_gpu_clock_v1',
            DIRECT / 'ReadyVulkanPresent.m', TELEMETRY / 'ReadyTelemetry.c', self.work / 'pyro.o',
            *[self.work / (n + '.o') for n in objects], pyro / 'ReadyPyrowave.dylib', '-lc++',
            '-framework', 'Metal', '-framework', 'QuartzCore', '-framework', 'AppKit', '-framework', 'IOSurface'])
        self.verify('ReadyVulkanPresent.dylib')
        self.compile('telemetry.o', [*self.c, '-c', TELEMETRY / 'ReadyTelemetry.c'])
        common = [*self.cxx, *self.vk, '-I' + str(TELEMETRY / 'include'), self.work / 'telemetry.o']
        self.compile('linux-counters', [*common, DIRECT / 'tests/linux-counters.cpp'], True)
        cost = self.execute('linux-counters', self.work / 'ReadyVulkanPresent.dylib', self.work / 'stats.bin')
        self.results['counter_fixture'] = counters(cost, 'READY_STATS_COST')

    def thunks(self):
        # Optional diagnostic v1 build from test_in_process.build. It has
        # no device API or dependency on the v2 resident module.
        source = self.args.fex_v1
        if not source:
            raise ValueError('Provide the staged v1 directory containing fexdarwin/src and build')
        source = source.resolve(strict=True)
        library = source / 'build/libfexdarwin-run.dylib'
        include = source / 'fexdarwin/src'
        for header in ['ReadyLinuxGuest.h', 'ReadyLinuxGuest.inc']:
            if digest(include / header) != digest(LINUX / 'bridge' / header):
                raise ValueError('Diagnostic ABI does not match the repository')
        self.shell(['codesign', '--verify', '--strict', library])
        values = ','.join(map(hex, hashlib.sha256(b'ready-probe:vkEnumerateInstanceVersion').digest()))
        header = f'#define READY_VERSION_HASH {values}\n#define READY_VERSION_ASM "{values}"\n'
        if (include / 'ReadyThunk.h').read_text() != header:
            raise ValueError('Unexpected thunk identifier')
        (self.work / 'ReadyThunk.h').write_text(header)
        root = self.work / 'root'
        for path in (root, root / 'game', root / 'home', root / 'tmp'):
            path.mkdir(mode=0o700)
        self.shell(['clang', '-target', 'x86_64-linux-gnu', '-I', self.work, '-c',
                    LINUX / 'tests/isolated_thunk.S', '-o', self.work / 'thunk.o'])
        self.shell(['ld.lld', '-m', 'elf_x86_64', '-static', '-z', 'max-page-size=16384', '-e', '_start',
                    self.work / 'thunk.o', '-o', root / 'game/ready-thunk'])
        self.compile('fex.o', [*self.c, '-DREADY_LAB_FEX', '-c', TESTS / 'lab_peer.c'])
        objects = []
        for path in (LINUX / 'tests/isolated_thunk.cpp', LINUX / 'vulkan/ReadyLinuxVulkan.cpp'):
            self.compile(path.stem + '.o', [*self.cxx, *self.vk, '-c', path], True)
            objects.append(self.work / (path.stem + '.o'))
        self.compile('lab-fex', [*objects, self.work / 'fex.o'], True)
        self.verify('lab-fex')
        self.results['local_icd_thunks'] = []
        eligible = []
        for candidate in self.args.icd:
            report = next(item for item in self.results['driver_service'] if item['library'] == candidate.name)
            if digest(candidate) != report['sha256']:
                raise ValueError('ELF changed since discovery')
            if (len(report['negotiate']) == 2 and all(r['status'] == 0 for r in report['negotiate'])
                    and all(not row['mode_lost'] for row in report['boundary'])):
                eligible.append(candidate.absolute())
            else:
                self.results['local_icd_thunks'].append(dict(library=candidate.name, skipped='negotiation failed'))
        if eligible:
            self.compile('lab-fex-icd', [*self.icd_args(False), '-DREADY_LAB_FEX', SRC / 'nvml_elf_probe.c',
                                        TESTS / 'lab_peer.c', *objects, '-lc++'])
            self.verify('lab-fex-icd')
        policy = (POLICY + ' (deny iokit-open) (deny file-read* file-write* (subpath "/Users"))'
                  + ' (allow file-read* (literal ' + json.dumps(str(library)) + '))'
                  + ' (allow file-read* file-write* (subpath ' + json.dumps(str(self.work)) + '))')
        env = dict(PATH='/usr/bin:/bin', TMPDIR=str(self.work)+'/', HOME=str(root / 'home'),
                   FEXDARWIN_ROOT=str(root), FEXDARWIN_ROOT_RO='1', FEXDARWIN_LKD='1')
        self.results['v1_input_sha256'] = digest(library)
        for win64 in ([False, True] if self.args.linux and self.args.mingw else [False]):
            if win64:
                sys.path.insert(0, str(LINUX))
                from wine_layout import verify_wine
                runtime = self.args.linux
                guest_root = (runtime / 'rootfs').resolve(strict=True)
                wine = (runtime / 'wine').resolve(strict=True)
                verify_wine(wine, guest_root, vulkan=True)
                pe = self.work / 'thunk-pe'
                pe.mkdir(mode=0o700)
                self.shell([self.args.mingw / 'bin/x86_64-w64-mingw32-clang', '-O2', '-Werror',
                            '-I', LINUX / 'bridge', '-I', self.work, LINUX / 'tests/in_process_win64.c',
                            '-o', pe / 'test.exe'])
                env.update(FEXDARWIN_ROOT=str(guest_root), READY_LAB_WINE=str(wine), READY_LAB_TEST=str(pe))
                for directory in (wine, guest_root):
                    policy += ' (allow file-read* (subpath ' + json.dumps(str(directory)) + '))'
            for vendor in [None, *eligible]:
                sandbox = policy
                command = ['--fex', library]
                if vendor:
                    command = ['--fex-icd', library, vendor]
                    sandbox += ' (allow file-read* (subpath ' + json.dumps(str(vendor.resolve().parent)) + '))'
                with tempfile.TemporaryDirectory(dir=self.work, prefix='th-') as name:
                    for role in ('0', '1'):
                        (Path(name) / role).mkdir(mode=0o700)
                    if win64:
                        env['READY_LAB_HOME'] = name
                    proc = subprocess.run(['/usr/bin/sandbox-exec', '-p', sandbox, self.work / 'lab-owner',
                                           *command], cwd=self.work, env=env, text=True,
                                          capture_output=True, timeout=220)
                    rows = counters(proc.stdout, 'THUNK')
                    ok = (not proc.returncode and len(rows) == 2 and all(
                            r['status'] == 37 and r['same_pid'] and r['calls'] == (1 if win64 else 8) for r in rows))
                    versions = [int(value) for value in re.findall(r'READY_WIN64_VERSION=([0-9]+)', proc.stdout)]
                    limits = {
                        'shared_layout_refusals': sum('MAP_SHARED' in line and 'EINVAL' in line
                                                      for line in proc.stderr.splitlines()),
                        'preloader_reserve_warnings': proc.stderr.count('Warning: failed to reserve range'),
                        'decoded_versions': len(versions),
                    }
                    if vendor:
                        queries = counters(proc.stdout, 'LOCAL_QUERY')
                        successful = ok and len(queries) == 2 and all(
                            r['driver_status'] == 0 and r['version'] > 0 for r in queries)
                        if win64:
                            successful &= sorted(versions) == sorted(q['version'] for q in queries)
                        self.results['local_icd_thunks'].append(dict(
                            library=vendor.name, win64=win64, complete=successful, exit=proc.returncode,
                            queries=queries, limits=limits, results=rows, peers=counters(proc.stdout, 'PEER'),
                            simulated_dma=counters(proc.stderr, 'LAB_DMA'),
                            boundary=counters(proc.stdout, 'BOUNDARY')))
                        if not successful:
                            self.results['incomplete'].append('An isolated ICD query did not complete. See local_icd_thunks.')
                            print('incomplete local query', vendor.name, flush=True)
                            continue
                    else:
                        if not ok or (win64 and versions != [4194304, 4194304]):
                            raise RuntimeError(f'Isolated FEX check failed ({proc.returncode})')
                        self.results['win64_thunk' if win64 else 'elf_thunk'] = rows
                        self.results['win64_limits' if win64 else 'elf_limits'] = limits
                    print('ok thunk', 'Win64' if win64 else 'ELF', vendor.name if vendor else 'control', flush=True)

    def wine(self):
        sys.path.insert(0, str(LINUX))
        import test_process_pair
        if not self.args.mingw:
            raise ValueError('--mingw must point to a local LLVM MinGW build')
        probes = self.work / 'pe'
        test_process_pair.build(probes, self.args.mingw, self.sdk)
        self.results['win64'] = {p.name: digest(p) for p in sorted(probes.glob('*.exe'))}
        for profile in ('linux', 'darwin'):
            runtime = getattr(self.args, profile)
            if runtime:
                with tempfile.TemporaryDirectory(dir=self.work, prefix='w-') as name:
                    self.results[profile + '_wine'] = test_process_pair.run(
                        Path(name), probes, **{profile: runtime})
        self.results['incomplete'].append('Win64 graphics fixtures compiled only. Process tests use CPU children.')

    def swift(self):
        home, packages = self.work / 'home-swift', self.work / 'swift'
        home.mkdir(mode=0o700)
        env = dict(HOME=str(home), CFFIXED_USER_HOME=str(home), LC_ALL='C')
        # sandbox-exec already denies all IP traffic. SwiftPM cannot apply
        # a nested manifest sandbox on this host.
        info = json.loads(self.shell(['swift', 'package', '--disable-sandbox', 'dump-package'], env=env))
        products = {p['name']: p['targets'] for p in info['products']}
        assert info['name'] == 'ReadyLauncher'
        assert products['ReadyLauncher'] == ['ReadyLauncherBootstrap']
        assert products['ReadyLauncherUI'] == ['ReadyLauncher']
        flags = ['--scratch-path', packages, '--disable-sandbox', '--jobs', '3']
        for config, product, artifact in [('debug', 'ReadyLauncher', 'ReadyLauncher'),
                                         ('release', 'ReadyLauncherUI', 'libReadyLauncherUI.dylib'),
                                         ('release', 'ReadyLauncher', 'ReadyLauncher')]:
            self.shell(['swift', 'build', '-c', config, '--product', product, *flags], env=env, timeout=900)
            self.verify(f'swift/{config}/{artifact}')
            print('ok swift', config, product, flush=True)
        selection = ('FrameWindowTests/test(ExpiryAndSessionAreIndependent|LiveTailUsesElapsedTimeAndRoundsUp|'
                     'LiveLowMatchesFullSortAtWindowAndHeapBoundaries|GraphHasOneClockAndPreservesPeakAndLatest|'
                     'MetalOrderingAndIndependentGPUClock)|GPUCounterTests/test(MissingMetalFeedbackCannotManufacture'
                     'AnOutputRate|TemporaryFailureAndZeroHaveDifferentMeanings|MasksAndLegacyWriterForBothWineProfiles|'
                     'InventoryDoesNotSurviveAnotherOwner)|ResidentCountersTests/')
        tests = offline(self.work, ['swift', 'test', *flags, '--filter', selection], extra=env, timeout=900)
        passed = [int(x) for x in re.findall(r'Executed (\d+) tests?, with 0 failures', tests.stdout + tests.stderr)]
        if not passed or max(passed) < 15:
            raise RuntimeError('Incomplete selected telemetry test suite')
        # The snapshot fixture writes its own Evidence file. Keep that in
        # the private lab, away from the worktree and any published app.
        fixture = self.work / 'snapshot-check'
        (fixture / 'Scripts').mkdir(mode=0o700, parents=True)
        (fixture / 'Evidence').mkdir(mode=0o700)
        for name in ('frontend_snapshot.py', 'test_frontend_snapshot.py', 'build_app.sh'):
            shutil.copyfile(ROOT / 'Scripts' / name, fixture / 'Scripts' / name)
        env.update(READY_BUILD_PYTHON=sys.executable, READY_NO_APP_REGISTER='1')
        tested = json.loads(self.shell([sys.executable, '-B', fixture / 'Scripts/test_frontend_snapshot.py'],
                                      test=True, env=env))
        assert tested['passed'] and not tested['realV2AssemblyExecuted']
        self.results['frontend'] = dict(product=info['name'], tests=max(passed), snapshots=len(tested['checks']))
        print('ok frontend tests', self.results['frontend'], flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--engine-build', type=Path, required=True, help='local prepared compiler inputs')
    parser.add_argument('--sdk', type=Path, default=os.environ.get('VKSDK'))
    parser.add_argument('--qt', type=Path, default=Path('/opt/homebrew/opt/qt'))
    parser.add_argument('--work', type=Path, required=True, help='new private directory')
    parser.add_argument('--full', action='store_true', help='three 10 s + 60 s runs per CPU scaling configuration')
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--swift', action='store_true', help='also build ReadyLauncher and verify the UI and counters')
    parser.add_argument('--icd', type=Path, action='append', default=[], help='optional local ELF, discovery only')
    parser.add_argument('--mingw', type=Path)
    parser.add_argument('--linux', type=Path)
    parser.add_argument('--darwin', type=Path)
    parser.add_argument('--fex-v1', type=Path, help='optional original one-shot FEX host staging directory')
    parser.add_argument('--only', choices=('controls', 'dma', 'kernel', 'isolation', 'modules', 'wine', 'thunks', 'swift'))
    options = parser.parse_args()
    if sys.platform != 'darwin' or os.uname().machine != 'arm64' or not __debug__:
        parser.error('Use native Apple Silicon Python with assertions enabled')
    options.engine_build = options.engine_build.resolve(strict=True)
    options.sdk = (options.sdk or options.engine_build / 'vulkan').resolve(strict=True)
    options.qt = options.qt.resolve(strict=True)
    if options.mingw:
        options.mingw = options.mingw.resolve(strict=True)
    work = options.work.absolute()
    work.mkdir(mode=0o700)
    if work.is_symlink() or work.stat().st_mode & 0o077:
        parser.error('Use a private working directory')
    full = Suite(work, options)
    full.results['machine'] = {
        'arch': os.uname().machine,
        'host_page': os.sysconf('SC_PAGE_SIZE'),
        'lkl_page': 65536,
        'ram_bytes': int(full.shell(['sysctl', '-n', 'hw.memsize'])),
        'chip': full.shell(['sysctl', '-n', 'machdep.cpu.brand_string']).strip(),
        'macos': full.shell(['sw_vers', '-productVersion']).strip(),
        'build': full.shell(['sw_vers', '-buildVersion']).strip(),
        'sdk': full.shell(['xcrun', '--show-sdk-version']).strip(),
    }
    steps = ['dma', 'controls', 'kernel', 'isolation', 'modules']
    if options.swift:
        steps.append('swift')
    if options.fex_v1:
        steps.append('thunks')
    if options.linux or options.darwin or options.mingw:
        steps.append('wine')
    if options.only:
        steps = ['kernel', options.only] if options.only in ('isolation', 'thunks') else [options.only]
        if options.only == 'thunks' and options.icd:
            steps.insert(1, 'isolation')
    for step in steps:
        try:
            print('start', step, flush=True)
            getattr(full, step)()
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as e:
            full.results['incomplete'].append(dict(step=step, exit=getattr(e, 'returncode', None),
                                                   timeout=getattr(e, 'timeout', None)))
            if isinstance(e, subprocess.CalledProcessError) and e.stderr and step != 'isolation':
                print(e.stderr[-1600:], file=sys.stderr)
            raise
        finally:
            write_json(work / 'results.json', full.results)
    print('CPU suite complete', flush=True)


if __name__ == '__main__':
    main()
