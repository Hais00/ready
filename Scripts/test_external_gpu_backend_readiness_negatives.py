#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise READY rejection and owned-process cleanup with a test-only ARM64 emitter."""

import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
REPO = ROOT.parents[1]
BUILD = ROOT / ".build"
REAL_V2_MANIFEST = REPO / (
    "analysis/ready-backend-supervisor-v1/"
    "a60fb9db210ab9d0ede2d440d3377284bec41487c115bf43bf36cdd5286ddd6a/bin/component.json"
)
CONTROL_HELPER_MANIFEST = Path(
    "/Volumes/Dati APFS/Codex-ready-01a17e79/research/ready-egpu-20261112/components/"
    "rgpu-control-host/0d3c6f71e0eb2a787b269f638ab0eed5801ccca9abd6e04d5ceae6a4bda012a7/bin/component.json"
)
RECEIPT = REPO / "analysis/ready-backend-readiness-negative-v1/result.json"


def run(command: list[str], **kwargs) -> subprocess.CompletedProcess:
    return subprocess.run(command, check=True, **kwargs)


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def make_test_component(parent: Path, emitter: Path, child_manifest: Path) -> Path:
    actual = json.loads(child_manifest.read_text(encoding="utf-8"))
    base = {key: value for key, value in actual.items() if key != "componentDigest"}
    base["supervisor"]["sha256"] = sha256(emitter)
    canonical = json.dumps(
        base, sort_keys=True, separators=(",", ":"), ensure_ascii=False
    ).encode("utf-8")
    component_digest = hashlib.sha256(canonical).hexdigest()
    manifest = dict(base)
    manifest["componentDigest"] = component_digest

    component = parent / component_digest
    bindir = component / "bin"
    bindir.mkdir(parents=True, mode=0o700)
    supervisor = bindir / "ready-external-gpu-backend-supervisor"
    child = bindir / "remote-gpu-server"
    shutil.copyfile(emitter, supervisor)
    shutil.copyfile(child_manifest.parent / "remote-gpu-server", child)
    supervisor.chmod(0o555)
    child.chmod(0o555)
    manifest_path = bindir / "component.json"
    manifest_path.write_text(
        json.dumps(manifest, sort_keys=True, separators=(",", ":")) + "\n",
        encoding="utf-8",
    )
    manifest_path.chmod(0o600)
    bindir.chmod(0o555)
    component.chmod(0o700)
    return manifest_path


def main() -> None:
    if not REAL_V2_MANIFEST.is_file() or not CONTROL_HELPER_MANIFEST.is_file():
        raise RuntimeError("The final child server and existing control helper manifests are required.")
    actual_manifest = json.loads(REAL_V2_MANIFEST.read_text(encoding="utf-8"))
    child_hash = actual_manifest["child"]["sha256"]
    with tempfile.TemporaryDirectory(
        prefix=".external-gpu-ready-negative-", dir=ROOT / "Tests"
    ) as scratch:
        root = Path(scratch)
        emitter = root / "ready-negative-emitter"
        run([
            "clang", "-arch", "arm64", "-std=c11", "-Wall", "-Wextra", "-Werror",
            f'-DCHILD_SERVER_SHA256="{child_hash}"',
            str(ROOT / "Synthetic/ExternalGPUBackendReadyEmitter.c"),
            "-o", str(emitter),
        ], cwd=ROOT)
        emitter.chmod(0o555)
        components = root / "components"
        components.mkdir(mode=0o700)
        manifest_path = make_test_component(components, emitter, REAL_V2_MANIFEST)
        component_digest = json.loads(manifest_path.read_text(encoding="utf-8"))["componentDigest"]
        test_emitter_hash = sha256(emitter)

        run([
            "swift", "build", "-j", "1", "--scratch-path", str(BUILD), "--target", "LauncherCore",
        ], cwd=ROOT)
        bin_path = Path(run([
            "swift", "build", "-j", "1", "--scratch-path", str(BUILD), "--show-bin-path",
        ], cwd=ROOT, text=True, capture_output=True).stdout.strip())
        core_object = bin_path / "LauncherCore.o"
        if not core_object.is_file():
            raise RuntimeError(f"LauncherCore object missing from active build tree: {core_object}")
        modules = bin_path if (bin_path / "LauncherCore.swiftmodule").exists() else bin_path / "Modules"
        module_cache = root / "module-cache"
        probe = root / "ExternalGPUBackendReadyNegativeProbe"
        run([
            "swiftc", "-j", "1", "-swift-version", "5", "-enable-testing",
            "-parse-as-library", "-module-cache-path", str(module_cache), "-I", str(modules),
            str(ROOT / "Sources/ReadyLauncher/ExternalGPUControlRegistry.swift"),
            str(ROOT / "Sources/ReadyLauncher/ExternalGPUBackendCoordinator.swift"),
            str(ROOT / "Synthetic/ExternalGPUBackendReadyNegativeProbe.swift"),
            str(core_object), "-o", str(probe),
        ], cwd=ROOT)
        try:
            completed = run([
                str(probe), str(root / "probe-root"), str(manifest_path),
                str(CONTROL_HELPER_MANIFEST),
            ], cwd=ROOT, text=True, capture_output=True, timeout=100)
        except subprocess.CalledProcessError as error:
            sys.stderr.write("Probe stdout:\n" + (error.stdout or "")
                             + "\nProbe stderr:\n" + (error.stderr or ""))
            raise
        report = json.loads(completed.stdout)
        if not report.get("passed"):
            raise RuntimeError("Coordinator READY negative probe failed:\n" + completed.stdout)

    RECEIPT.parent.mkdir(parents=True, exist_ok=True)
    receipt = {
        "status": "passed",
        "command": "python3 Scripts/test_external_gpu_backend_readiness_negatives.py",
        "testOnlyComponent": {
            "manifestSchema": "ready-backend-supervisor-component.v2",
            "componentDigest": component_digest,
            "testEmitterSHA256": test_emitter_hash,
            "realChildServerSHA256": child_hash,
            "productionComponent": False,
        },
        "checks": report["checks"],
        "passed": report["passed"],
        "stdout": completed.stdout.strip(),
        "scope": report["scope"],
        "sourceHashes": {
            "Synthetic/ExternalGPUBackendReadyEmitter.c": sha256(
                ROOT / "Synthetic/ExternalGPUBackendReadyEmitter.c"),
            "Synthetic/ExternalGPUBackendReadyNegativeProbe.swift": sha256(
                ROOT / "Synthetic/ExternalGPUBackendReadyNegativeProbe.swift"),
            "Scripts/test_external_gpu_backend_readiness_negatives.py": sha256(Path(__file__)),
            "Sources/ReadyLauncher/ExternalGPUBackendCoordinator.swift": sha256(
                ROOT / "Sources/ReadyLauncher/ExternalGPUBackendCoordinator.swift"),
            "Sources/ReadyLauncher/ExternalGPUControlRegistry.swift": sha256(
                ROOT / "Sources/ReadyLauncher/ExternalGPUControlRegistry.swift"),
        },
    }
    RECEIPT.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(completed.stdout, end="")


if __name__ == "__main__":
    main()
