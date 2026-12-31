#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Include Ready's existing local WineCX and Apple Game Porting Toolkit provider."""

from pathlib import Path

from ready_runtime_document import load_runtime_document
from runtime_install_layout import copy_view, inventory, launcher, record, sha


ENGINE = 'd3dMetal'


def stage(runtime, evaluation_config, config):
    source = load_runtime_document(evaluation_config)
    if source.get('evaluationModeEnabled') is not True or ENGINE not in source.get('verifiedEngines', ()):
        raise RuntimeError('Select the existing local GPTK evaluation runtime for Ready')
    wine = Path(source['engineWineBinaries'][ENGINE]).resolve(strict=True)
    wine_root = wine.parent.parent
    server = Path(source['engineWineServers'][ENGINE]).resolve(strict=True)
    dlls = Path(source['engineDLLs'][ENGINE]).resolve(strict=True)
    bootstrap = Path(source['engineBootstrap32Dirs'][ENGINE]).resolve(strict=True)
    if wine.name != 'ready-wine' or server != wine.parent / 'wineserver' or not dlls.is_relative_to(wine_root):
        raise RuntimeError('WineCX launcher, server and D3DMetal DLLs must belong to the same provider')
    license_path = wine_root / 'License.rtf'
    assets = wine_root / 'lib/external'
    apple = source['appleOptional']
    if (license_path.is_symlink() or sha(license_path) != apple['exactAppleLicenseSHA256']
            or not (assets / 'D3DMetal.framework/D3DMetal').is_file()
            or not (assets / 'libd3dshared.dylib').is_file()
            or not (bootstrap / 'kernel32.dll').is_file()):
        raise RuntimeError('The local GPTK provider is missing its framework, bootstrap or matching license')

    relative_root = Path('components/apple-gptk')
    files = {}
    for path, relative in ((wine_root, relative_root / 'wine'), (bootstrap, relative_root / 'bootstrap32')):
        entries = inventory(path)
        copy_view(path, runtime / relative, entries)
        files.update({str(relative / name): entry for name, entry in entries.items()})

    relative_wine = relative_root / 'wine'
    wrapper = runtime / relative_wine / 'bin/ready-wine'
    wrapper.write_bytes(launcher('wine-gptk', supervised=True))
    files[str(wrapper.relative_to(runtime))] = record(wrapper, runtime)
    config['engineWineBinaries'][ENGINE] = str(relative_wine / 'bin/ready-wine')
    config['engineWineServers'][ENGINE] = str(relative_wine / 'bin/wineserver')
    config.setdefault('engineBootstrap32Dirs', {})[ENGINE] = str(relative_root / 'bootstrap32')
    config['engineDLLs'][ENGINE] = str(relative_wine / dlls.relative_to(wine_root))
    config.setdefault('engineSearchPaths', {})[ENGINE] = str(relative_wine / 'lib/wine')
    config.setdefault('engineOverrides', {})[ENGINE] = source['engineOverrides'][ENGINE]
    config['engineAPIs'][ENGINE] = source['engineAPIs'][ENGINE]
    config['engineArchitectures'][ENGINE] = source['engineArchitectures'][ENGINE]
    config['verifiedEngines'].append(ENGINE)
    config['evaluationOnlyEngines'] = [ENGINE]
    config['evaluationModeEnabled'] = True
    config['appleOptional'] = {**apple, 'installedLocally': True, 'applicationBundleInclusionEnabled': True}
    return files
