#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run Ready's backend coordinator against a real harmless ARM64 helper."""

import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / ".build"
REPO = ROOT.parents[1]
V2_MANIFEST = REPO / "analysis/ready-backend-supervisor-v1/a60fb9db210ab9d0ede2d440d3377284bec41487c115bf43bf36cdd5286ddd6a/bin/component.json"
CONTROL_HELPER_MANIFEST = Path("/Volumes/Dati APFS/Codex-ready-01a17e79/research/ready-egpu-20261112/components/rgpu-control-host/0d3c6f71e0eb2a787b269f638ab0eed5801ccca9abd6e04d5ceae6a4bda012a7/bin/component.json")


def run(command: list[str], **kwargs) -> subprocess.CompletedProcess:
    return subprocess.run(command, check=True, **kwargs)


def make_component(parent: Path, binary: Path, *, valid_hash: bool) -> Path:
    data = binary.read_bytes()
    binary_hash = hashlib.sha256(data).hexdigest()
    digest = hashlib.sha256(data + (b"valid" if valid_hash else b"invalid")).hexdigest()
    component = parent / digest
    bindir = component / "bin"
    bindir.mkdir(parents=True, mode=0o700)
    target = bindir / "ready-external-gpu-backend-supervisor"
    shutil.copy2(binary, target)
    target.chmod(0o700)
    manifest = {
        "schemaVersion": 1,
        "component": "ready-external-gpu-backend-supervisor",
        "componentDigest": digest,
        "architecture": "arm64",
        "role": "external-gpu-backend-supervisor",
        "scope": "backend-lifecycle-only",
        "arguments": ["--ready-backend-supervisor"],
        "binary": {
            "path": "ready-external-gpu-backend-supervisor",
            "sha256": binary_hash if valid_hash else "0" * 64,
            "ownerUID": os.getuid(),
            "mode": "0o700",
        },
    }
    manifest_path = bindir / "component.json"
    manifest_path.write_text(json.dumps(manifest, sort_keys=True) + "\n")
    manifest_path.chmod(0o600)
    return manifest_path


def make_invalid_v2_component(parent: Path, manifest_path: Path) -> Path:
    manifest = json.loads(manifest_path.read_text())
    manifest.pop("componentDigest")
    manifest["supervisor"]["sha256"] = "0" * 64
    canonical = json.dumps(manifest, sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode()
    digest = hashlib.sha256(canonical).hexdigest()
    manifest["componentDigest"] = digest
    component = parent / digest
    bindir = component / "bin"
    bindir.mkdir(parents=True, mode=0o700)
    source_bin = manifest_path.parent
    for name in ("ready-external-gpu-backend-supervisor", "remote-gpu-server"):
        target = bindir / name
        shutil.copyfile(source_bin / name, target)
        target.chmod(0o555)
    output_manifest = bindir / "component.json"
    output_manifest.write_text(json.dumps(manifest, sort_keys=True, separators=(",", ":")) + "\n")
    output_manifest.chmod(0o600)
    bindir.chmod(0o555)
    component.chmod(0o700)
    return output_manifest


def main() -> None:
    if not V2_MANIFEST.is_file() or not CONTROL_HELPER_MANIFEST.is_file():
        raise RuntimeError("The final staged supervisor and existing control helper manifests are required.")
    with tempfile.TemporaryDirectory(prefix=".external-gpu-backend-", dir=ROOT / "Tests") as scratch:
        root = Path(scratch)
        helper = root / "backend-helper"
        run([
            "clang", "-arch", "arm64", "-std=c11", "-Wall", "-Wextra", "-Werror",
            str(ROOT / "Synthetic/ExternalGPUBackendLifecycleHelper.c"), "-o", str(helper),
        ])
        helper.chmod(0o700)
        components = root / "components"
        components.mkdir(mode=0o700)
        valid_manifest = make_component(components, helper, valid_hash=True)
        invalid_manifest = make_component(components, helper, valid_hash=False)
        invalid_v2_manifest = make_invalid_v2_component(components, V2_MANIFEST)

        run([
            "swift", "build", "-j", "1", "--scratch-path", str(BUILD), "--target", "LauncherCore",
        ], cwd=ROOT)
        bin_path = Path(run([
            "swift", "build", "-j", "1", "--scratch-path", str(BUILD), "--show-bin-path",
        ], cwd=ROOT, text=True, capture_output=True).stdout.strip())
        core_object = bin_path / "LauncherCore.o"
        if not core_object.is_file():
            raise RuntimeError(f"LauncherCore product object was not emitted at {core_object}")
        modules = bin_path if (bin_path / "LauncherCore.swiftmodule").exists() else bin_path / "Modules"
        module_cache = root / "module-cache"
        probe = root / "ExternalGPUBackendCoordinatorProbe"
        run([
            "swiftc", "-j", "1", "-swift-version", "5", "-enable-testing",
            "-parse-as-library", "-module-cache-path", str(module_cache), "-I", str(modules),
            str(ROOT / "Sources/ReadyLauncher/ExternalGPUControlRegistry.swift"),
            str(ROOT / "Sources/ReadyLauncher/ExternalGPUBackendCoordinator.swift"),
            str(ROOT / "Synthetic/ExternalGPUBackendCoordinatorProbe.swift"),
            str(core_object), "-o", str(probe),
        ], cwd=ROOT)
        try:
            result = run([
                str(probe), str(root / "probe-root"), str(valid_manifest), str(invalid_manifest),
                str(V2_MANIFEST), str(invalid_v2_manifest), str(CONTROL_HELPER_MANIFEST),
            ], cwd=ROOT, text=True, capture_output=True, timeout=30)
        except subprocess.CalledProcessError as error:
            sys.stderr.write("Probe stdout:\n" + (error.stdout or "") + "\nProbe stderr:\n" + (error.stderr or ""))
            raise
        report = json.loads(result.stdout)
        if not report.get("passed"):
            raise RuntimeError("Backend coordinator process probe failed:\n" + result.stdout)
        print(json.dumps(report, indent=2, sort_keys=True))


if __name__ == "__main__":
    main()
