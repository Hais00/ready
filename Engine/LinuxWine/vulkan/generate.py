#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Generate the private Linux Vulkan call stubs using Ready's pinned headers."""

import hashlib
from pathlib import Path
import re
import xml.etree.ElementTree as ET


HERE = Path(__file__).resolve().parent
# Vulkan-Headers v1.4.366, pinned in Engine/Vulkan/source.json.
REGISTRY = 'b6444639bee1102c9af8356299cefd09985b5bf8505f1d5dbe93d5c656fd8be1'


def generate(sdk, destination):
    xml = (sdk / 'share/vulkan/registry/vk.xml').read_bytes()
    if hashlib.sha256(xml).hexdigest() != REGISTRY:
        raise ValueError('the Vulkan registry must match Engine/Vulkan/source.json')
    commands = {entry.findtext('proto/name'): entry for entry in ET.fromstring(xml).findall('./commands/command')
                if 'vulkan' in entry.get('api', 'vulkan').split(',') and entry.find('proto') is not None}
    names = re.findall(r'^\s*X\((\w+)\)', (HERE / 'ReadyVkCommands.h').read_text(), re.M)
    if len(set(names)) != len(names) or not names:
        raise ValueError('duplicate or empty Vulkan command list')
    lines = ['// Generated from Vulkan-Headers v1.4.366. Copyright 2015-2026 The Khronos Group Inc.',
             '// SPDX-License-Identifier: Apache-2.0 OR MIT']
    table = []
    aliases = {entry.get('name'): entry.get('alias') for entry in ET.fromstring(xml).findall('./commands/command')
               if entry.get('name', '').endswith('KHR') and entry.get('alias')}
    for short in names:
        name = 'vk' + short
        command = commands[name]
        params = [p for p in command.findall('param') if 'vulkan' in p.get('api', 'vulkan').split(',')]
        first = params[0].findtext('type')
        scope = 2 if first in ('VkQueue', 'VkCommandBuffer', 'VkDevice') else (
            1 if first in ('VkInstance', 'VkPhysicalDevice') else 0)
        table.append(f'    if (minScope <= {scope} && maxScope >= {scope} && !strcmp(name, "{name}")) '
                     f'return (PFN_vkVoidFunction){name};')
        for alias, core in aliases.items():
            if core == name:
                table.append(f'    if (minScope <= {scope} && maxScope >= {scope} && !strcmp(name, "{alias}")) '
                             f'return (PFN_vkVoidFunction){name};')
        if short in ('AllocateMemory', 'MapMemory', 'UnmapMemory', 'FreeMemory'):
            continue
        ret = command.findtext('proto/type')
        scalar = ret in ('VkDeviceAddress', 'VkDeviceSize')
        if len(params) > 32 or not (scalar or ret in ('void', 'VkResult', 'VkBool32')):
            raise ValueError(f'Unsupported wire ABI for {name}')
        signature = ', '.join(''.join(p.itertext()).strip() for p in params)
        def pack(param):
            param_name = param.findtext('name')
            declaration = ''.join(param.itertext())
            if param.findtext('type') == 'float' and '*' not in declaration and '[' not in declaration:
                return f'float_bits({param_name})'
            return '(uint64_t)(uintptr_t)' + param_name
        values = ', '.join(pack(p) for p in params)
        result = 'return VK_SUCCESS == ' if scalar else {
            'VkResult': 'return (VkResult)', 'VkBool32': 'return 1 == ', 'void': '(void)'}[ret]
        suffix = ' ? call.args[0] : 0' if scalar else ''
        lines += [f'VKAPI_ATTR {ret} VKAPI_CALL {name}({signature})', '{',
                  f'    struct ReadyLinuxMessage call = {{.args = {{{values}}}}};',
                  f'    {result}invoke(&call, RVK_{short}){suffix};', '}']
    lines += ['static PFN_vkVoidFunction lookup(const char *name, int maxScope, int minScope)',
              '{', *table, '    return NULL;', '}']
    destination.write_text('\n'.join(lines) + '\n')


if __name__ == '__main__':
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sdk", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    generate(args.sdk, args.output / "ReadyVkGuest.inc")
