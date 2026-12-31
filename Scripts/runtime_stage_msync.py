#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Derive a Ready installed layout using the rebuilt Wine 11.20 MSync pair.

Keep the template's renderers and native adapters. The rebuilt Wine server and
Unix ntdll are installed together because they share the new wire protocol.
"""

import argparse
import json
from pathlib import Path
import tempfile

import runtime_install_layout as layout
import runtime_prepare_msync as msync


BASE = Path('components/base/wine')
MODULES = ('bin/wineserver', 'lib/wine/x86_64-unix/ntdll.so')
MANIFEST = 'derivation-manifest.json'
RECEIPT = Path('share/ready/msync-build.json')


def stage_identity(template, wine):
    origin = layout.json_read(template / MANIFEST)['derivationID']
    return layout.fingerprint({'origin': origin, 'msync': layout.json_read(wine / RECEIPT)})


def stage(template, wine, destination):
    if destination.exists() or destination.is_symlink():
        raise ValueError('The derived runtime destination must be new')
    original = layout.json_read(template / MANIFEST)
    if original.get('schema') != 1 or original.get('kind') != 'derived-installed-runtime-layout':
        raise ValueError('Expected a verified installed Ready runtime template')
    files = layout.inventory(template, ignore=(layout.STAGE_MARKER,))
    if {name: record for name, record in files.items() if name != MANIFEST} != original['files']:
        raise ValueError('The template files differ from their installed manifest')
    config = layout.json_read(template / 'runtime.json')
    if (config['pathFormat'] != 'runtime-relative-v1' or config['wineVersion'] != 'wine-11.20'
            or Path(config['wineServer']) != BASE / MODULES[0]
            or original['runtimeConfigSHA256'] != layout.sha(template / 'runtime.json')):
        raise ValueError('Expected Ready’s unmodified Wine 11.20 base layout')
    receipt = layout.json_read(wine / RECEIPT)
    source = receipt['source']
    if (source['wineVersion'] != '11.20' or source['patchSHA256'] != msync.PATCH_SHA256
            or source['wireProtocol'] != 965 or set(receipt['modules']) != set(MODULES)):
        raise ValueError('The rebuilt Wine receipt has a different MSync source or protocol')

    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.ready-msync-runtime-', dir=destination.parent) as temp:
        staging = Path(temp) / 'runtime'
        layout.copy_view(template, staging, files)
        for module, expected in receipt['modules'].items():
            if layout.sha(wine / module) != expected:
                raise ValueError('The rebuilt Wine module differs from its receipt: ' + module)
            target = staging / BASE / module
            target.unlink()
            layout.copy_file(wine / module, target)
        layout.copy_file(wine / RECEIPT, staging / BASE / RECEIPT)
        identity = stage_identity(template, wine)
        config['runtimeID'] = 'ready-installed-runtime-msync-' + identity
        config['runtimeManifestSHA256'] = identity
        config_path = staging / 'runtime.json'
        config_path.unlink()
        layout.write_json(config_path, config)
        (staging / MANIFEST).unlink()
        derived = dict(original, derivationID=identity, runtimeConfigSHA256=layout.sha(config_path),
                       files=layout.inventory(staging), msyncBuild=str(BASE / RECEIPT),
                       msyncTemplateDerivationID=original['derivationID'],
                       binaryDistributionApproved=False, relocatedRuntimeVerified=False,
                       placementValidationRequired=True)
        layout.write_json(staging / MANIFEST, derived)
        staging.rename(destination)


def stage_source(wine, dependencies, vulkan, destination):
    """Lay out a full source-built Wine runtime for the external GPU route."""
    if destination.exists() or destination.is_symlink():
        raise ValueError('The source runtime destination must be new')
    receipt = layout.json_read(wine / RECEIPT)
    protocol = receipt['source']
    if (protocol['wineVersion'] != '11.20' or protocol['patchSHA256'] != msync.PATCH_SHA256
            or protocol['wireProtocol'] != 965 or set(receipt['modules']) != set(MODULES)):
        raise ValueError('The source runtime requires the matching Wine MSync build')
    for relative, expected in receipt['modules'].items():
        if layout.sha(wine / relative) != expected:
            raise ValueError('The source Wine module differs from its receipt: ' + relative)
    dependencies_record = layout.json_read(dependencies / 'manifest.json')
    support = Path('components/support68')
    vulkan_files = sorted(p.name for p in vulkan.glob('libvulkan*.dylib'))
    if 'libvulkan.1.dylib' not in vulkan_files:
        raise ValueError('The source runtime requires the built Vulkan loader')
    component_paths = [name for name in ('lib', 'etc', 'share/locale', 'share/p11-kit')
                       if (dependencies / name).exists()]

    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.ready-source-runtime-', dir=destination.parent) as temp:
        root = Path(temp) / 'runtime'
        layout.copy_view(wine, root / BASE, layout.inventory(wine))
        layout.write_new(root / BASE / 'bin/ready-wine', layout.launcher(''), mode=0o755)
        layout.copy_view(dependencies, root / support / 'dependency-root', layout.inventory(dependencies, component_paths))
        layout.copy_view(vulkan, root / support / 'vulkan', layout.inventory(vulkan, vulkan_files))
        identity = layout.fingerprint({'files': layout.inventory(root), 'wine': receipt,
                                       'dependencies': dependencies_record['binaryFingerprint']})
        config = {'pathFormat': 'runtime-relative-v1', 'runtimeID': 'ready-source-wine-' + identity,
                  'runtimeManifestSHA256': identity, 'wineVersion': 'wine-11.20',
                  'wine': str(BASE / 'bin/ready-wine'), 'wineBinary': str(BASE / 'bin/wine'),
                  'wineServer': str(BASE / 'bin/wineserver'), 'wineBoot': str(BASE / 'bin/wineboot'),
                  'vulkanLibrary': str(support / 'vulkan/libvulkan.1.dylib'), 'engineDLLs': {}}
        layout.write_json(root / 'runtime.json', config)
        layout.write_json(root / MANIFEST, {'schema': 1, 'kind': 'derived-installed-runtime-layout',
                                           'derivationID': identity, 'runtimeConfigSHA256': layout.sha(root / 'runtime.json'),
                                           'files': layout.inventory(root), 'msyncBuild': str(BASE / RECEIPT),
                                           'binaryDistributionApproved': False})
        root.rename(destination)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--template', type=Path, required=True)
    parser.add_argument('--wine', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    stage(args.template.resolve(strict=True), args.wine.resolve(strict=True), args.output.absolute())
