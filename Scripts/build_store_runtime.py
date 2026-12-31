#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build a relocatable ARM64 store runtime from digest-pinned inputs."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile
from urllib.parse import unquote
import urllib.request
import zipfile

def sha(file, algorithm="sha256"):
    with open(file, "rb") as stream:
        return hashlib.file_digest(stream,algorithm).hexdigest()


HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
LOCK = json.loads((HERE / 'store_runtime.lock.json').read_text())
CACHE = Path(os.environ.get('READY_STORE_CACHE', Path.home() / 'Library/Caches/ready-build/stores'))


def fetch(url, digest):
    name = unquote(url.rsplit('/', 1)[1])
    if not url.startswith('https://') or name in ('', '.', '..') or Path(name).name != name:
        raise ValueError('Store source requires HTTPS')
    algorithm = 'sha512' if len(digest) == 128 else 'sha256'
    CACHE.mkdir(parents=True, exist_ok=True)
    file = CACHE / name
    if not file.exists():
        with tempfile.TemporaryDirectory(dir=CACHE) as folder:
            temp = Path(folder) / 'download'
            with urllib.request.urlopen(url, timeout=120) as response, temp.open('xb') as output:
                if not response.url.startswith('https://'):
                    raise ValueError('Insecure download redirect')
                shutil.copyfileobj(response, output)
            if sha(temp, algorithm) != digest:
                raise ValueError('Incorrect digest for ' + file.name)
            temp.replace(file)
    if file.is_symlink() or sha(file, algorithm) != digest:
        raise ValueError('Incorrect cached digest for ' + file.name)
    return file.resolve()


def source(entry, target):
    archive = fetch(entry['source_url'], entry['source_sha256'])
    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=target.parent) as stage, tarfile.open(archive) as package:
        # xdelta includes absolute symlinks to the builder's autotools.
        package.extractall(stage, filter=lambda i, d: None if i.issym() and os.path.isabs(i.linkname)
                           else tarfile.data_filter(i, d))
        top, = Path(stage).iterdir()
        top.rename(target)


def python_runtime(work, tools, licenses):
    archive = fetch(LOCK['python']['url'], LOCK['python']['sha256'])
    subprocess.run(['/usr/bin/tar', '-xf', archive, '-C', work, 'python/install', 'python/licenses',
                    'python/PYTHON.json'], check=True)
    (work / 'python/licenses').rename(licenses / 'Python')
    py = work / 'python/install/bin/python3.15'
    dest = tools / 'venv'
    lib = dest / 'lib/python3.15'
    (dest / 'bin').mkdir(parents=True)
    shutil.copy2(py, dest / 'bin/python')
    (dest / 'bin/python3').symlink_to('python')
    shutil.copytree(py.parents[1] / 'lib/python3.15', lib, symlinks=True,
                    ignore=shutil.ignore_patterns('site-packages', 'config-3.15-*', '__pycache__',
                                                  'test', 'turtledemo', '_test*.so', '_ctypes_test.*', '_xxtestfuzz.*',
                                                  'ensurepip', 'idlelib', 'tkinter', '_tkinter.*', '*.pyc'))
    site = lib / 'site-packages'
    site.mkdir()
    wheels = {item['name'].lower(): fetch(item['url'], item['sha256']) for item in LOCK['wheels']}
    env = dict(PATH='/usr/bin:/bin:/usr/sbin:/sbin', HOME=str(work), TMPDIR=str(work),
               PYTHONDONTWRITEBYTECODE='1', PYTHONNOUSERSITE='1', PIP_CONFIG_FILE=os.devnull,
               PIP_NO_INDEX='1', PIP_DISABLE_PIP_VERSION_CHECK='1', PIP_NO_CACHE_DIR='1',
               CFLAGS=f'-O2 -g0 -ffile-prefix-map={work}=.', MACOSX_DEPLOYMENT_TARGET='14.0')
    pip = [py, '-m', 'pip', 'install', '--no-deps', '--no-compile', '--no-build-isolation']
    build_only = {'packaging', 'setuptools', 'wheel'}
    subprocess.run([*pip, *[wheels[name] for name in sorted(build_only)]], env=env, check=True)
    packages = [work / name for name in ('nile', 'gogdl')]
    nile = work / 'nile/pyproject.toml'
    with nile.open('a') as f:
        f.write('\n[tool.setuptools.packages.find]\ninclude = ["nile*"]\n')
    subprocess.run([*pip, '--target', site, *[file for name, file in wheels.items() if name not in build_only],
                    *packages], cwd=work, env=env, check=True)
    # Use modules directly, never the pip entry points with absolute shebangs.
    shutil.rmtree(site / 'bin', ignore_errors=True)
    for record in site.glob('*.dist-info/direct_url.json'):
        record.unlink()
    for file in site.glob('*.dist-info/RECORD'):
        file.write_text(''.join(line for line in file.read_text().splitlines(True)
                                if 'direct_url.json,' not in line and not line.startswith('../')))
    for name in ('gogdl', 'nile', 'gogdl/xdelta3'):
        folder = work / name
        notices = [p for p in folder.rglob('*') if p.name.lower().startswith(('license', 'copying'))
                   and p.is_file() and 'build' not in p.parts[len(folder.parts):]]
        for notice in notices:
            out = licenses / name / notice.relative_to(folder)
            out.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(notice, out)


def build(tools):
    tools = tools.resolve()
    tools.mkdir(parents=True)
    licenses = tools / 'licenses'
    licenses.mkdir()
    with tempfile.TemporaryDirectory(prefix='ready-stores-') as name:
        work = Path(name).resolve()
        for item in json.loads((ROOT / 'StoreBridge/dependencies.lock.json').read_text()):
            if item["name"] not in ("nile", "gogdl", "gogdl-xdelta"): continue
            source(item, work / item.get('directory', item['name']))
        python_runtime(work, tools, licenses)



def stage(app):
    support = app / 'Contents/Resources/ReadySupport'
    tools = support / 'StoreTools'
    build(tools)
    (tools / 'runtime.json').write_text(json.dumps({
        'kind': 'ready-bundled-store-tools', 'schema': 1,
        'python': '3.15.3', 'nativeStores': ['steam', 'epic'],
        'sources': 'Scripts/store_runtime.lock.json'
    }, indent=2) + '\n')
    path = support / 'frontend-package.json'
    manifest = json.loads(path.read_text())
    manifest.update(bundledStoreTools=True, pythonRequirement='Bundled CPython 3.15.3 ARM64',
                    storeToolsInventory='StoreTools/files.json')
    path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + '\n')
