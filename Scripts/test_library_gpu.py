#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""One-shot headless library qualification. Offline by default. Never opens a monitor."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import plistlib
import subprocess
import sys

import test_library_process as ui
import test_nvidia_lkl as nv
from test_multiprocess import BACKEND, ENGINE, counters, digest, write_json
from test_shared_lkl import CPU_POLICY

require = nv.require


def paths(work, out):
    files = nv.inputs(work, out)
    files.update(owner=work / 'ReadyEngine', client=work / 'ReadyLibraryClient',
                 backend=work / 'backend/ReadyGPU.dylib', model=work / 'model.json',
                 producer=work / 'ReadySurfaceProducer', software=work / 'libvk_swiftshader.dylib')
    return files


def environment(work, files, out):
    env = nv.environment(work, files, out)
    env.update(CFFIXED_USER_HOME=str(work), QT_VULKAN_LIB=str(files['loader']),
               READY_DISPLAY_LIBRARY_BACKEND=str(files['backend']),
               READY_DISPLAY_LIBRARY_FRAME_STATS='1', READY_DISPLAY_LIBRARY_MODEL=str(files['model']),
               READY_DISPLAY_LIBRARY_SCENE=str(work / 'scene/ReadyLibrary.qml'),
               QSG_RHI_BACKEND='vulkan', QML_DISABLE_DISK_CACHE='1', QSG_RHI_DISABLE_DISK_CACHE='1')
    return env


def verify(work, out):
    files = paths(work, out)
    for name in ('loader', 'owner', 'client', 'backend', 'producer', 'software'):
        require(not files[name].is_symlink(), 'Unexpected symlink in owner inputs')
        ui.invoke(work, ['codesign', '--verify', '--strict', files[name]])
    for name, needed in [('owner', nv.OWNER_RIGHTS), ('client', {}), ('producer', {})]:
        entitlements = ui.invoke(work, ['codesign', '-d', '--entitlements', '-', '--xml', files[name]]).stdout
        require((plistlib.loads(entitlements.encode()) if entitlements.strip() else {}) == needed,
                'Unexpected owner or Qt client entitlements')
    env = environment(work, files, out)
    result = subprocess.run(['/usr/bin/sandbox-exec', '-p', CPU_POLICY, files['owner'], '--preflight'],
                            env=env, cwd=work, capture_output=True, text=True, timeout=30, check=True)
    layout, = counters(result.stdout, 'LIBRARY_PREFLIGHT')
    require(layout['cap'] == nv.LOCAL and layout['window'] == 128 * nv.MIB and layout['host_page'] in (4096, 16384),
            'Wrong DMA policy or layout')
    proof = json.loads((work / 'offline.json').read_text())
    ui.validate_streams(proof['streams'])
    require(proof['frames'] >= 7 and not proof['stale'] and proof['bands'] == 2 and
            proof['resets'] == 1 and not proof['hidden_upload_bytes'] and proof['client_cadence_records'],
            'Incomplete integration test')
    return dict(schema=1, nvidia=nv.VERSION, preflight=layout, files={k: digest(v) for k, v in files.items()},
                scene={p.name: digest(p) for p in (work / 'scene').iterdir() if p.suffix in ('.qml', '.qsb')},
                offline=proof)


def prepare(work, args):
    out, qt = args.engine_build, args.qt.resolve(strict=True)
    sdk = out / 'vulkan'
    require(not work.is_relative_to('/Users'), 'The sandbox prohibits user data')
    work.mkdir(mode=0o700)
    require(not work.stat().st_mode & 0o077, 'Use a private working directory')
    env = ui.vulkan(work, sdk, args.software_icd.resolve(strict=True))
    qml = ui.assets(work, qt)
    ui.compile_client(work, qt, sdk)
    ui.producers(work, sdk, args.software_icd.resolve(strict=True))
    engine = ui.compile_scene(work, qt, sdk, extra=('-DREADY_LIBRARY_GPU_TEST', '-Wl,-segalign,0x4000',
                  '-Wl,-pagezero_size,0x200000000', '-Wl,-x86_64_layout_emulation',
                  '-Wl,-platform_version,macos,11.0,11.0', '-Wl,-no_fixup_chains'))
    credentials = work / 'owner.entitlements'
    credentials.write_bytes(plistlib.dumps(nv.OWNER_RIGHTS))
    ui.invoke(work, ['codesign', '--force', '--sign', '-', '--timestamp=none', '--entitlements', credentials, engine])
    # Pass the same binary through the CPU-only mode before enabling its
    # one physical entry point. The GPU backend has not even been built yet.
    proof = ui.exercise(work, engine, env, qml, extra=('--cpu',))
    write_json(work / 'offline.json', proof)
    ui.invoke(work, [sys.executable, '-B', BACKEND / 'build.py', '--display-library',
                     '--kernel', out / 'kernel', '--nvidia-glue', out / 'nvidia/glue',
                     '--nvidia-source', out / 'nvidia/source', '--vulkan', sdk,
                     '--app-sources', ENGINE / 'Host', '--output', work / 'backend'])
    receipt = verify(work, out)
    write_json(work / 'receipt.json', receipt)
    print('ok offline Metal client and Vulkan CPU owner, signature, DMA policy and production backend', flush=True)


def qualify(work, args):
    out = args.engine_build
    require(work.is_dir() and not work.stat().st_mode & 0o077 and work.stat().st_uid == os.getuid()
            and not work.is_relative_to('/Users'), 'Expected a private preparation directory')
    receipt = verify(work, out)
    require(receipt == json.loads((work / 'receipt.json').read_text()), 'Preparation receipt changed')
    endpoint, info = nv.geometry()
    nv.validate_dma(args.dma_results, info)
    before = nv.availability(args.query, info['device'])
    print('ok ready, headless owner only', info, flush=True)
    if not args.run:
        return
    files = paths(work, out)
    env = environment(work, files, out)
    env['READY_LINUX_GPU_PCI_ID'] = str(endpoint)
    command = ['/usr/bin/sandbox-exec', '-p', nv.NO_NETWORK, files['owner'], '--offscreen-owner']
    log = work / 'private-device.log'
    # No automatic retry, timeout or Unix signal. Wait for the owner's
    # own device drain and final OpenPCI release before any other work.
    with log.open('xb') as f:
        task = subprocess.Popen(command, cwd=work, env=env, stdin=subprocess.DEVNULL,
                                stdout=f, stderr=subprocess.STDOUT, start_new_session=True)
        status = task.wait()
    data = log.read_text(errors='replace')
    record = dict(schema=1, gpu=info, nvidia=nv.VERSION, exit=status,
                  acquired=data.count('READY_LINUX_GPU openpci_claimed=1'),
                  released=data.count('READY_LINUX_GPU openpci_released=1'),
                  halt=data.count('READY_LINUX_GPU lkl_halt=0'),
                  bus_master_off=data.count('READY_LINUX_GPU bus_master_off=1'),
                  clients=data.count('READY_LIBRARY_PROCESS connected width='),
                  frames=data.count('READY_LIBRARY_PROCESS first-frame revision='),
                  cadence=data.count('READY_LIBRARY_CLIENT cadence target_millihz='),
                  monitor_flips=None, independent_device_submissions=False, after_available=False)
    for tag in ('READY_DMA', 'LIBRARY_OWNER', 'LIBRARY_DMA', 'LIBRARY_RELEASE', 'LIBRARY_SCENE', 'LIBRARY_STREAMS',
                'LIBRARY_STATIC'):
        record[tag.lower()] = counters(data, tag)
    write_json(work / 'device.json', record)
    after = nv.availability(args.query, info['device'])
    record.update(after_available=True, generation_changed=after != before)
    write_json(work / 'device.json', record)
    print('headless result', status, 'claim', record['acquired'], 'release', record['released'],
          'available', record['after_available'], 'DMA', record['ready_dma'], flush=True)
    require(not status and record['generation_changed'] and
            record['acquired'] == record['released'] == record['halt'] == record['bus_master_off'] == 1 and
            record['library_release'] == [{'owner_empty': 1}], 'Owner lifecycle incomplete')
    owner, = record['library_owner']
    require(owner['vendor'] == info['vendor'] and owner['device'] == info['device'], 'Wrong physical adapter')
    scene, = record['library_scene']
    streams, = record['library_streams']
    ui.validate_streams(streams)
    idle, = record['library_static']
    require(idle['idle_ms'] >= 350 and idle['frames'] == idle['bytes'] == 0, 'Redraw during static library')
    require(scene['frames'] >= 7 and scene['resets'] == 1 and scene['bands'] == 2 and
            not scene['stale'] and not scene['hidden_upload_bytes'] and record['cadence'] and
            record['clients'] == 2 and record['frames'] >= 4, 'Incomplete scene transitions')
    dma, = record['ready_dma']
    require(dma['limit'] <= nv.LOCAL and dma['peak'] + dma['reserve'] + dma['margin_min'] == dma['limit']
            and not dma['residual'] and not dma['uncertain'] and not dma['refusals']
            and [r['phase'] for r in record['library_dma']] == [0, 1, 2], 'DMA accounting failed')
    print('ok headless eGPU composition', scene, streams, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--engine-build', type=Path, required=True)
    parser.add_argument('--qt', type=Path)
    parser.add_argument('--software-icd', type=Path)
    parser.add_argument('--query', type=Path)
    parser.add_argument('--dma-results', type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--check', action='store_true', help='inspect eligibility, never claim')
    mode.add_argument('--run', action='store_true', help='one exclusive offscreen qualification, no modeset')
    args = parser.parse_args()
    if sys.platform != 'darwin' or os.uname().machine != 'arm64' or not __debug__:
        parser.error('Native Apple Silicon Python with assertions is required')
    args.engine_build = args.engine_build.resolve(strict=True)
    work = args.work.resolve()
    if not (args.check or args.run):
        if not (args.qt and args.software_icd):
            parser.error('Offline preparation needs --qt and --software-icd')
        prepare(work, args)
    else:
        if not (args.query and args.dma_results):
            parser.error('Readiness checks need --query and --dma-results')
        args.query = args.query.resolve(strict=True)
        qualify(work, args)


if __name__ == '__main__':
    main()
