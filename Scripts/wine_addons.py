#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Stage the pinned, shared Wine compatibility components in a build directory."""

import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile
from urllib.parse import urlparse

LOCK = Path(__file__).resolve().with_name("wine_addons.lock.json")
NOTICES = LOCK.parents[1] / "LICENSES/third-party"
MONO_NOTICE = NOTICES / "wine-mono/COPYING"
GECKO_NOTICE = NOTICES / "wine-gecko/MPL-2.0.txt"


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def archive_for(spec):
    versioned_name = Path(urlparse(spec["url"]).path).name
    cache = Path(os.environ.get("READY_WINE_ADDONS_CACHE", Path.home() / "Library/Caches/ready-build/wine-addons"))
    return download_locked_asset(spec, cache, versioned_name)


def download_locked_asset(spec, cache, filename):
    if not filename or Path(filename).name != filename or filename == "..":
        raise ValueError(f"Invalid cached file name: {filename}")
    cache.mkdir(parents=True, exist_ok=True)
    destination = cache / filename
    if destination.exists() or destination.is_symlink():
        if destination.is_symlink() or destination.stat().st_size != spec["size"] or digest(destination) != spec["sha256"]:
            raise ValueError(f"Incorrect asset in the build cache: {destination}")
        return destination
    with tempfile.TemporaryDirectory(prefix=".download-", dir=cache) as directory:
        staging = Path(directory) / filename
        command = ["/usr/bin/curl", "--proto", "=https", "--proto-redir", "=https", "--location",
                   "--fail", "--silent", "--show-error", "--max-time", "300", "--max-filesize", str(spec["size"])]
        result = subprocess.run([*command, "--output", staging, spec["url"]], check=False)
        if result.returncode and "mirror" in spec:
            subprocess.run([*command, "--output", staging, spec["mirror"]], check=True)
        else:
            result.check_returncode()
        if staging.stat().st_size != spec["size"] or digest(staging) != spec["sha256"]:
            raise ValueError(f"Incorrect download: {filename}")
        staging.replace(destination)
    return destination


def install_archive(archive, base, name, required):
    if base.resolve() != base:
        raise ValueError(f"Unexpected linked Wine add-on directory: {base}")
    base.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".addon-", dir=base) as directory:
        destination = Path(directory).resolve(strict=True)
        root = destination / name
        links = []
        with tarfile.open(archive, "r|xz") as package:
            for entry in package:
                path = Path(entry.name)
                if not path.parts or path.parts[0] != name or ".." in path.parts:
                    raise ValueError("Unexpected Wine add-on path")
                if entry.isdir():
                    continue
                target = destination / path
                if entry.issym():
                    link = Path(entry.linkname)
                    resolved = Path(os.path.normpath(target.parent / link))
                    if link.is_absolute() or not resolved.is_relative_to(root):
                        raise ValueError("Wine add-on link escapes its package")
                    links.append((target, entry.linkname))
                    continue
                if not entry.isfile():
                    raise ValueError("Unexpected Wine add-on entry")
                target.parent.mkdir(parents=True, exist_ok=True)
                with target.open("xb") as stream:
                    shutil.copyfileobj(package.extractfile(entry), stream)
        # Extract regular files before allowing any path component to become an alias.
        for path, target in links:
            if path.parent.resolve() != path.parent:
                raise ValueError("Unexpected linked Wine add-on directory")
            path.parent.mkdir(parents=True, exist_ok=True)
            path.symlink_to(target)
        for path, _ in links:
            if not path.resolve(strict=True).is_relative_to(root):
                raise ValueError("Resolved Wine add-on link escapes its package")
        if not all((root / file).is_file() for file in required):
            raise ValueError(f"Incomplete Wine add-on: {name}")
        final = base / name
        if final.exists() or final.is_symlink():
            if final.is_symlink() or not final.is_dir():
                raise ValueError(f"Unexpected existing Wine add-on: {final}")
            shutil.rmtree(final)
        root.rename(final)


def install_mono(archive, wine, notices, spec, architectures):
    if digest(archive) != spec["sha256"]:
        raise ValueError("Wine Mono does not match the pinned revision")
    required = ["lib/mono/4.5/mscorlib.dll"] + [f"bin/libmono-2.0-{arch}.dll" for arch in architectures]
    install_archive(archive, wine / "share/wine/mono", f"wine-mono-{spec['version']}", required)
    install_notice(MONO_NOTICE, notices, spec)


def install_notice(source, directory, spec):
    if digest(source) != spec["noticeSHA256"]:
        raise ValueError(f"Wine add-on notice does not match the pinned revision: {source}")
    target = directory / source.name
    if directory.resolve() != directory or target.is_symlink():
        raise ValueError(f"Unexpected linked add-on notice: {target}")
    directory.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source, target)


def install_darwin_mono(wine, notices):
    spec = json.loads(LOCK.read_text())["darwinMono"]
    install_mono(archive_for(spec), wine, notices, spec, ("arm64", "x86", "x86_64"))
    return spec


def install_gecko(wine, architectures):
    spec = json.loads(LOCK.read_text())["gecko"]
    for architecture in architectures:
        archive = archive_for(spec["architectures"][architecture])
        name = f"wine-gecko-{spec['version']}-{architecture}"
        install_archive(archive, wine / "share/wine/gecko", name, ("xul.dll",))
    install_notice(GECKO_NOTICE, wine / "share/wine/ready-licenses/wine-gecko", spec)
    return {**spec, "architectures": {name: spec["architectures"][name] for name in architectures}}


def install_darwin_addons(wine):
    share = wine / "share/wine"
    notice = share / "ready-licenses/wine-mono"
    receipt = share / "ready-addons.json"
    lock = json.loads(LOCK.read_text())
    if receipt.is_symlink():
        raise ValueError(f"Unexpected linked Wine add-on receipt: {receipt}")
    if receipt.is_file() and json.loads(receipt.read_text()) == lock:
        # A staged input can already contain these resources from Engine/Wine.
        mono = share / f"mono/wine-mono-{lock['darwinMono']['version']}"
        gecko = share / "gecko"
        version = lock["gecko"]["version"]
        required = (
            mono / "bin/libmono-2.0-arm64.dll", mono / "bin/libmono-2.0-x86_64.dll",
            mono / "bin/libmono-2.0-x86.dll", mono / "lib/mono/4.5/mscorlib.dll",
            gecko / f"wine-gecko-{version}-x86/xul.dll",
            gecko / f"wine-gecko-{version}-x86_64/xul.dll",
            notice / "COPYING",
            share / "ready-licenses/wine-gecko" / GECKO_NOTICE.name,
        )
        if (all(path.is_file() for path in required)
                and digest(notice / "COPYING") == lock["darwinMono"]["noticeSHA256"]
                and digest(share / "ready-licenses/wine-gecko" / GECKO_NOTICE.name) == lock["gecko"]["noticeSHA256"]):
            return
    install_darwin_mono(wine, notice)
    install_gecko(wine, ("x86", "x86_64"))
    receipt.write_text(json.dumps(lock, indent=2) + "\n")
