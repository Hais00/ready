#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Export allowlisted measurements only. Never read or copy raw device logs."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
from collections import Counter

from report_multiprocess import metrics, summarize, validate
from test_multiprocess import darwin, write_json
from test_nvidia_lkl import client_result, validate_dma, VERSION


def numbers(row, names):
    result = {k: row[k] for k in names.split()}
    assert all(type(v) in (int, float, bool) for v in result.values())
    return result


def sha(value):
    assert re.fullmatch('[a-f0-9]{64}', value)
    return value


def cpu(record):
    assert not record['hardware'] and not record['gpu_claims'] and not record['incomplete']
    assert not record['pci_enabled'] and len(record['kernel_tasks']['tests']) == 4
    tasks = record['kernel_tasks']['tests']
    assert all(t['separate_files'] and t['separate_pid'] and t['transferred'] for t in tasks)
    tests = []
    for case in record['vulkan']:
        workers, vk, kernel = case['workers'], case['vk'], case['kernel']
        assert kernel == dict(starts=1, stops=1, physical=0, status=0)
        assert case['runtime'] in ('darwin-arm64', 'wine-darwin-arm64', 'wine-linux-x64')
        assert case['icd'] in ('linux', 'darwin') and case['mode'] in ('normal', 'restart')
        assert len(vk) == len(workers) == case['session']['participants']
        assert all(w['ok'] and w['closed'] and not w['during_render'] and not w['status'] for w in workers)
        assert all(v['type'] == 4 and v['validated_pixels'] == v['frames'] * 4096 and
                   v['submits'] == v['frames'] and not v['residual'] and not v['failures'] for v in vk)
        diag = case['diagnostics']
        dma = case['simulated_dma']
        assert dma['claims'] == dma['releases'] == 1 and not dma['residual'] and not dma['uncertain']
        tests.append(dict(runtime=case['runtime'], driver=case['icd'], mode=case['mode'], clients=case['clients'],
                 draws_per_submit=case['draws_per_submit'], participants=len(vk),
                 **{k: sum(row[k] for row in vk) for k in ('frames', 'draws', 'submits', 'validated_pixels',
                                                         'fill_copy_bytes', 'after_exit')},
                 **{k: sum(row[k] for row in workers) for k in ('requests', 'during_render', 'ioctls', 'copies')},
                 staged_bytes=sum(m['staged_bytes'] for m in diag['memory']),
                 shared_bytes=sum(m['shared_bytes'] for m in diag['memory']),
                 diagnostic= numbers(diag, 'preloader_reserve lkd_map_shared helper_vk_device_lost'),
                 overlap_ns=[p['overlap_ns'] for p in case['pairs']] if case['aligned_start'] else None))
    drm = record['libdrm']
    assert drm['version'] == 'libdrm-2.4.134' and len(drm['clients']) == 2
    assert len(tests) == 15
    wine, = (c for c in record['vulkan'] if c['runtime'] == 'wine-darwin-arm64')
    pages, = wine['diagnostics']['library_pages']
    assert (pages['owner'], pages['client']) == (4096, 16384) and pages['bytes'] == 1680 * 1053 * 4 * 5
    assert record['darwin_guest']['signed'] and record['guest']['page'] == 16384
    radv, = (c for c in record['discovery_only'] if c['name'] == 'libvulkan_radeon.so')
    assert all(x['status'] == 0 and not x['count'] for x in radv['adapter']) and len(radv['adapter']) == 2
    return dict(cpu_only=True, tests=tests, task_pairs=len(tasks),
                libdrm=drm['version'], drm_clients=[numbers(c, 'opens exports imports refused status') for c in drm['clients']],
                radv_offline_adapter_count=[c['count'] for c in radv['adapter']],
                cross_page=numbers(pages, 'owner client width height frames bytes'),
                liblkl_sha256=sha(record['liblkl_sha256']), config_sha256=sha(record['config_sha256']),
                totals={k: sum(t[k] for t in tests) for k in ('frames', 'draws', 'submits', 'validated_pixels',
                                                             'during_render', 'staged_bytes', 'shared_bytes')})


def physical(r):
    assert not r['exit'] and r['nvidia'] == VERSION
    assert r['acquired'] == r['released'] == r['bus_master_off'] == r['halt'] == 1
    assert r['after_available'] and r['generation_changed'] and not r['independent_device_submissions']
    dma, = r['ready_dma']
    assert not (dma['refusals'] or dma['residual'] or dma['uncertain'])
    assert dma['peak'] + dma['reserve'] + dma['margin_min'] == dma['limit'] <= 384 << 20
    return dict(**numbers(r, 'acquired released bus_master_off halt after_available generation_changed'),
                dma=numbers(dma, 'limit reserve peak margin_min refusals residual uncertain'),
                independent_device_submissions=False)


def streams(row):
    values = numbers(row, 'produced_a produced_b accepted_a accepted_b overlap_ns composed menu_a menu_b upload_bytes')
    assert values['overlap_ns'] and values['composed']
    for side in ('a', 'b'):
        n = values['produced_' + side]
        assert n == 120 and 0 < values['accepted_' + side] <= n and 0 < values['menu_' + side] < n
        values['superseded_' + side] = n - values['accepted_' + side]
    return values


def bridge(path):
    # The earlier campaign was paused. Retain every complete primary and
    # scaling group, and never turn incomplete groups into three repeats.
    rows = []
    for f in sorted(path.glob('*.json')):
        r = json.loads(f.read_text())
        if not r.get('complete'):
            continue
        assert r['variant'] in 'ABCQ' and r['variant'] and r['case'] in (
            'main', 'few', 'many', 'submit', 'small', 'large', 'profile', 'coherence')
        r['derived'] = metrics(r)
        rows.append(r)
    assert rows and len({r['build'] for r in rows}) == 1
    selected = [r for r in rows if r['case'] not in ('profile', 'coherence')]
    expected = [r for r in darwin.plan(True, 'all') if r[0] not in ('profile', 'coherence')]
    assert Counter((r['case'], r['repeat'], r['variant'], r['clients'], r['draws'], r['submits'], r['kib'],
                    r['profile'], r['full_copy']) for r in selected) == Counter(expected)
    def name(r):
        return f"{r['case']}_{r['variant']}_{r['clients']}" + ('_copy' if r['full_copy'] else '')
    complete = summarize(selected, name, 3)
    return dict(cpu_only=True, build=sha(rows[0]['build']), observed=len(rows), planned=len(list(darwin.plan(True, 'all'))),
                profiled_intervals_omitted=len(rows) - len(selected),
                dma_in_same_record=all('simulated_dma' in r for r in rows),
                warmup_seconds=10, measurement_seconds=60, repetitions=3, cycles=complete)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    keys = ('shared', 'nvidia', 'display', 'library', 'bundle', 'dma', 'swift', 'modules', 'controls')
    for key in (*keys, 'output'):
        parser.add_argument('--' + key, required=True, type=Path)
    parser.add_argument('--bridge', type=Path, help='optional directory of previously completed CPU samples')
    args = parser.parse_args()
    if not __debug__:
        parser.error('Run with assertions enabled')
    shared, nv, display, library, bundle, dma, swift, modules, controls = (
        json.loads(getattr(args, key).read_text()) for key in keys)
    for check in (swift, modules, controls):
        assert not check['hardware'] and not check['incomplete'] and check['machine'] == dma['machine']
    assert bundle['signed'] and bundle['adhoc'] and not bundle['provisioned'] and not bundle['windows_runtime']
    assert not library['physical_egpu'] and library['apple_metal'] and library['owner'] == 'SwiftShader'
    validate_dma(args.dma, display['gpu'])
    assert display['gpu'] == nv['gpu'] and not nv['incomplete']
    adapter = numbers(display['gpu'], 'page aperture device vendor max_charge measured_dart_usage')
    assert not adapter['measured_dart_usage']
    d = physical(display)
    assert len(display['library_dma']) == 3 and display['monitor_flips'] is None
    d['snapshots'] = [numbers(s, 'phase charged useful peak slots refused uncertain') for s in display['library_dma']]
    d['scene'] = numbers(display['library_scene'][0], 'width height frames resets hidden_upload_bytes stale upload_bytes')
    d['streams'] = streams(display['library_streams'][0])
    d['owner'] = numbers(display['library_owner'][0], 'api device driver vendor')
    d['client_cadence_records'] = display['cadence']
    device = physical(nv)
    device['boundary'] = client_result(nv)
    assert device['boundary'] == 'stopped_before_register_mapping'
    device['clients'] = [numbers(c, 'opened closed requests queries sessions retired objects freed private_va')
                         for c in nv['rk_control']]
    device['copies'] = [numbers(c, 'expected observed bytes phase') for c in nv['rk_device_copy']]
    device['map_bytes'] = [b['bytes'] for b in nv['rk_nv_blocked_map']]
    device['space_type'] = [b['type'] for b in nv['rk_nv_space']]
    device['negotiation'] = [b['status'] for b in nv['negotiate']]
    device['owner_class'] = nv['rk_owner_usermode'][0]['kind']
    result = dict(schema=1, nvidia=VERSION, adapter=adapter, headless_display=d, driver_discovery=device,
                  shared=cpu(shared), memory_simulation=numbers(dma['dma']['random'][0],
                      'checks charged_peak fake_peak limit margin_min reserve refusals residual hits misses realigns'),
                  offline_ui=dict(streams=streams(library['scene']['streams']), idle=numbers(library['scene']['idle'],
                      'idle_ms frames bytes'), package=numbers(bundle['relocated'], 'frames states actions stats'),
                      provisioned=bundle['provisioned'], controls=len(library['controls'])),
                  checks=dict(backend=len(controls['controls']), modules=len(modules['controls']),
                      **numbers(swift['frontend'], 'tests snapshots')),
                  absent=dict.fromkeys(('physical_flip', 'visible_fps', 'input_to_screen_ns', 'pcie_bytes',
                                        'absolute_dart_bytes', 'amd_physical', 'independent_physical_icds')))
    if args.bridge:
        result['prior_transport'] = bridge(args.bridge)
    validate(result)
    args.output.parent.mkdir(exist_ok=True, parents=True)
    write_json(args.output, result)


if __name__ == '__main__':
    main()
