#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Fetch pinned OPEN store helpers and build locally. Never fetch GameNative closed helpers."""
import argparse, hashlib, json, os, pathlib, shutil, subprocess, sys, tarfile, urllib.request, venv
ROOT=pathlib.Path(__file__).resolve().parents[1]
ENV=os.environ.copy()
def run(*args,**kw):subprocess.run([str(a) for a in args],check=True,env=ENV,**kw)
def sources():
    lock=json.loads((ROOT/'StoreBridge/dependencies.lock.json').read_text());base=ROOT/'StoreBridge/Dependencies';base.mkdir(exist_ok=True)
    for d in lock:
        if d["name"] not in ("gogdl","nile","gogdl-xdelta"): continue
        target=base/d.get('directory',d['name'])
        if target.is_dir() and any(target.iterdir()):continue
        archive=base/(d['name']+'.tar.gz');data=urllib.request.urlopen(d['source_url'],timeout=90).read()
        if hashlib.sha256(data).hexdigest()!=d['source_sha256']:raise RuntimeError('Source hash mismatch: '+d['name'])
        archive.write_bytes(data);stage=base/(d['name']+'.extract');stage.mkdir(exist_ok=True)
        def safe_filter(info,destination):
            if info.issym() and os.path.isabs(info.linkname):return None
            return tarfile.data_filter(info,destination)
        with tarfile.open(archive) as t:t.extractall(stage,filter=safe_filter)
        next(stage.iterdir()).rename(target);stage.rmdir();archive.unlink()
def install_python():
    root=ROOT/'Runtime/Tools/StoreBridge';target=root/'venv'
    if not (target/'bin/python').exists():venv.EnvBuilder(with_pip=True).create(target)
    # Upstream Nile's sdist has an extra assets/ directory and setuptools refuses
    # automatic package discovery. This packaging-only patch is reproducible.
    nile=ROOT/'StoreBridge/Dependencies/nile/pyproject.toml'
    text=nile.read_text()
    if '[tool.setuptools.packages.find]' not in text:
        nile.write_text(text+'\n[tool.setuptools.packages.find]\ninclude = ["nile*"]\n')
    run(target/'bin/python','-m','pip','install','--disable-pip-version-check',ROOT/'StoreBridge/Dependencies/gogdl',ROOT/'StoreBridge/Dependencies/nile')
    report = ROOT / 'Build/stores-python-packages.txt'
    report.parent.mkdir(parents=True, exist_ok=True)
    with report.open('w') as out:
        run(target/'bin/python','-m','pip','freeze',stdout=out)

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Provision only the GOG and Amazon Python adapters.")
    parser.add_argument("--sources-only", action="store_true")
    args = parser.parse_args()
    sources()
    if not args.sources_only:
        install_python()
