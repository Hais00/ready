#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Summarize Vulkan dispatch totals across all clients in a diagnostic log."""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import re

FIELDS = ('calls elapsed_ns contended lock_ns copies bytes copy_ns heap_blocks resolutions '
          'resolve_ns translations translate_ns driver_ns owner_wait_ns owner_work_ns').split()
ROW = re.compile(r'READY_LINUX_VK_COST op=(\w+)' + ''.join(rf' {key}=(\d+)' for key in FIELDS))


def category(op):
    if op.startswith('CmdDraw'):
        return 'draw'
    if op.startswith('Cmd') or op in ('BeginCommandBuffer', 'EndCommandBuffer', 'ResetCommandBuffer'):
        return 'record'
    if op.startswith('QueueSubmit'):
        return 'submit'
    if op == 'QueuePresentKHR':
        return 'present'
    if op.startswith('AcquireNextImage'):
        return 'acquire'
    if 'Fence' in op or op.startswith('Wait') or op.endswith('WaitIdle'):
        return 'sync'
    if 'Descriptor' in op:
        return 'descriptors'
    if 'Memory' in op:
        return 'memory'
    return 'other'


def summarize(lines):
    commands = defaultdict(Counter)
    groups = defaultdict(Counter)
    total = Counter()
    for line in lines:
        if 'READY_LINUX_VK_COST ' not in line:
            continue
        row = ROW.fullmatch(line[line.index('READY_LINUX_VK_COST '):].strip())
        if not row:
            raise ValueError('incomplete or unknown Vulkan profile row')
        op, *values = row.groups()
        data = dict(zip(FIELDS, map(int, values), strict=True))
        if not data['calls'] or data['contended'] > data['calls']:
            raise ValueError('invalid Vulkan call count')
        for bucket in commands[op], groups[category(op)], total:
            bucket.update(data)
    if not total:
        raise ValueError('missing profile, use READY_LINUX_VK_PROFILE=1 and wait for teardown')
    return {'total': total, 'classes': groups, 'commands': commands}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    with parser.parse_args().log.open(errors='replace') as source:
        print(json.dumps(summarize(source), indent=2, sort_keys=True))
