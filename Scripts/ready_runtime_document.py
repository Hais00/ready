# SPDX-License-Identifier: GPL-3.0-only
"""Read operational runtime paths for installation tools without rewriting JSON.

Scalar and engine-map paths follow LauncherCore's runtime-relative-v1 and
ready-app-relative-v1 layouts. Provenance and nested capabilities stay intact.
"""
import json
import os
from pathlib import Path
from runtime_install_layout import SCALARS,MAPS,safe_relative


def resident_contents(path, value):
    """Mirror RuntimeConfigurationPaths and bind the actual loader/server pair."""
    engine = path.parent
    contents = engine.parent.parent
    if (path.name != 'runtime.json' or engine != contents / 'Resources/Engine' or
            contents.name != 'Contents' or contents.parent.suffix != '.app' or
            value.get('graphicsPolicy') != 'ready-engine-v1' or value.get('wine') != 'MacOS/ready-wine' or
            value.get('wineServer') != 'Resources/Engine/wine/bin/wineserver'):
        raise ValueError('Invalid resident runtime configuration')
    owner = contents / 'MacOS/ReadyEngine'
    server = contents / value['wineServer']
    launcher = contents / 'Frameworks/libReadyLauncherUI.dylib'
    provenance = engine / 'derivation-manifest.json'
    if (any(not file.is_file() or file.resolve() != file for file in (owner, server, launcher, provenance)) or
            not os.access(owner, os.X_OK) or not os.access(server, os.X_OK) or not os.access(launcher, os.R_OK) or
            (contents / value['wine']).resolve() != owner):
        raise ValueError('Unbound resident runtime files')
    manifest = json.loads(provenance.read_text())
    if not isinstance(manifest, dict) or manifest.get('kind') != 'ready-resident-engine':
        raise ValueError('Invalid resident runtime provenance')
    return contents


def load_runtime_document(path):
    path=Path(path).resolve(strict=True)
    value=json.loads(path.read_text())
    if not isinstance(value,dict):raise ValueError('Runtime document is not an object')
    format=value.get('pathFormat')
    if format not in (None,'runtime-relative-v1','ready-app-relative-v1'):raise ValueError('Unsupported runtime path format')
    root=resident_contents(path,value) if format=='ready-app-relative-v1' else path.parent
    def resolve(raw):
        if raw is None:return None
        if not isinstance(raw,str)or not raw or '\0'in raw:raise ValueError('Invalid operational runtime path')
        if format is not None:
            target=(root/safe_relative(raw)).resolve()
            if not target.is_relative_to(root):raise ValueError('Runtime path leaves its installation')
            return str(target)
        if not raw.startswith('/'):raise ValueError('Unmarked relative runtime path refused')
        return str(Path(raw).resolve())
    result=dict(value)
    for key in SCALARS:
        if key in result:result[key]=resolve(result[key])
    for key in MAPS:
        if key not in result or result[key]is None:continue
        if not isinstance(result[key],dict):raise ValueError('Invalid engine path map')
        result[key]={name:resolve(raw)for name,raw in result[key].items()}
    return result
