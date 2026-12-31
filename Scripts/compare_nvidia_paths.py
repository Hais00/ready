#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Time the in-process driver path against isolated clients on one NVIDIA card.

The directory comes from test_nvidia_lkl.py. The same benchmark runs in the
owner, in an isolated client and in the owner again, within one claim.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import subprocess

import test_nvidia_lkl as native


def rows(text, name):
    for line in text.splitlines():
        if line.startswith(name + ' '):
            yield {k: int(v) if v.lstrip('-').isdigit() else v for k, v in (w.split('=', 1) for w in line.split()[1:])}


def run(work, args, mode, pools):
    files = native.inputs(work, args.engine_build)
    native.require(native.check(work, files, args.engine_build) == json.loads((work / 'receipt.json').read_text()),
                   'The prepared artifacts have changed')
    endpoint, info = native.geometry()
    native.validate_dma(args.dma_results, info)
    before = native.availability(args.query, info['device'])
    env = native.environment(work, files, args.engine_build)
    env.update(READY_LINUX_GPU_PCI_ID=str(endpoint), READY_PATH_BENCH=mode)
    if args.fair:
        env['READY_ELF_FAIR_MUTEX'] = '1'
    if pools:
        del env['READY_NVIDIA_PARAMETERS']
    log = work / f'private-bench-{args.name}.log'
    with log.open('xb') as f:
        status = subprocess.Popen(['/usr/bin/sandbox-exec', '-p', native.NO_NETWORK, files['owner'], '--device',
                                   files['loader'], files['backend']], cwd=work, env=env, stdin=subprocess.DEVNULL,
                                  stdout=f, stderr=subprocess.STDOUT, start_new_session=True).wait()
    text = log.read_text(errors='replace')
    result = dict(schema=1, name=args.name, driver_pools=pools, fair_in_process=args.fair, exit=status, gpu=info,
                  released=text.count('READY_LINUX_GPU openpci_released=1'),
                  generation_changed=before != native.availability(args.query, info['device']),
                  bench=list(rows(text, 'PATH_BENCH')), storm=list(rows(text, 'PATH_STORM')),
                  failed=list(rows(text, 'PATH_BENCH_FAILED')), done=list(rows(text, 'PATH_DONE')))
    native.write_json(work / f'bench-{args.name}.json', result)
    print('exit', status, 'released', result['released'], 'rows', len(result['bench']), 'failed', result['failed'], flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--engine-build', type=Path, required=True)
    parser.add_argument('--query', type=Path, required=True)
    parser.add_argument('--dma-results', type=Path, required=True)
    parser.add_argument('--name', required=True, help='suffix of the result, one per run')
    parser.add_argument('--old-only', action='store_true', help='in process only, with the driver page pools it normally has')
    parser.add_argument('--fair', action='store_true', help='fair driver mutexes in the in-process path too')
    args = parser.parse_args()
    args.engine_build = args.engine_build.resolve(strict=True)
    run(args.work.resolve(strict=True), args, 'old' if args.old_only else 'both', args.old_only)


if __name__ == '__main__':
    main()
