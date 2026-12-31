#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the Ready registry against the real persistent RGPU helper/server."""

import json
import os
from pathlib import Path
import select
import shutil
import subprocess
import tempfile
import time
import uuid


ROOT = Path(__file__).resolve().parents[1]
WORK = Path("/Volumes/Dati APFS/Codex-ready-01a17e79")
RESEARCH = WORK / "research" / "ready-egpu-20261112"
TRANSPORT = Path.home() / "Documents" / "ExternalGPUDriver" / "RemoteGPU"
CONTROL_HOST = TRANSPORT / "ControlHost"


def require_space(path: Path) -> None:
    free = shutil.disk_usage(path).free
    if free < 640 * 1024 * 1024:
        raise RuntimeError(f"Refusing compiler work below the 640 MiB free-space guard at {path}.")


def run(command: list[str], **kwargs) -> subprocess.CompletedProcess:
    require_space(WORK)
    return subprocess.run(command, check=True, **kwargs)


class JSONLineReader:
    def __init__(self, stream) -> None:
        self.stream = stream
        self.buffer = bytearray()

    def read_event(self, timeout: float) -> dict | None:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            newline = self.buffer.find(b"\n")
            if newline >= 0:
                line = bytes(self.buffer[:newline])
                del self.buffer[: newline + 1]
                if line:
                    return json.loads(line)
            remaining = deadline - time.monotonic()
            readable, _, _ = select.select([self.stream], [], [], max(0.0, remaining))
            if not readable:
                return None
            chunk = os.read(self.stream.fileno(), 4096)
            if not chunk:
                return None
            self.buffer.extend(chunk)
            if len(self.buffer) > 64 * 1024:
                raise RuntimeError("Control helper exceeded the test reader's bounded line buffer.")
        return None


def wait_for_socket(path: Path, process: subprocess.Popen, timeout: float = 8) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(f"RGPU server exited before binding its socket: {process.returncode}")
        if path.exists():
            return
        time.sleep(0.02)
    raise RuntimeError("Timed out waiting for the RGPU reference server socket.")


def exercise_persistent_helper(helper: Path, server: Path) -> dict[str, bool]:
    socket = Path(f"/tmp/ready-rgpu-helper-{uuid.uuid4().hex[:12]}.sock")
    server_process = subprocess.Popen(
        [str(server), "--socket", str(socket), "--backend", "none"],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    helpers: list[subprocess.Popen] = []
    try:
        wait_for_socket(socket, server_process)
        child = subprocess.Popen(
            [str(helper), "--socket", str(socket), "--name", "Ready-Helper-Probe",
             "--timeout-ms", "2000", "--poll-ms", "250"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            bufsize=0,
        )
        helpers.append(child)
        reader = JSONLineReader(child.stdout)
        connected = reader.read_event(5)
        if not connected or connected.get("event") != "connected":
            raise RuntimeError(f"Persistent helper did not emit its initial identity: {connected}")
        if connected.get("scope") != "control_only" or connected.get("gpu_capabilities") != 0:
            raise RuntimeError("Initial helper event made a GPU/rendering claim.")
        if connected.get("backend") != "none" or connected.get("device_state") != "unavailable":
            raise RuntimeError("Helper did not preserve the no-backend state.")
        if "device_uuid" in connected or "adapter_uuid" in connected:
            raise RuntimeError("Control protocol unexpectedly emitted an adapter UUID.")

        child.stdin.write(b"pi")
        child.stdin.flush()
        heartbeat_deadline = time.monotonic() + 1.2
        heartbeat_seen = False
        while time.monotonic() < heartbeat_deadline:
            event = reader.read_event(heartbeat_deadline - time.monotonic())
            if event is None:
                break
            if event.get("event") == "status":
                heartbeat_seen = True
                break
        if not heartbeat_seen:
            raise RuntimeError("A partial command blocked persistent helper status heartbeats.")

        child.stdin.write(b"ng\n")
        child.stdin.flush()
        pong = None
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            event = reader.read_event(deadline - time.monotonic())
            if event and event.get("event") == "pong":
                pong = event
                break
        if not pong or not isinstance(pong.get("nonce"), int):
            raise RuntimeError("The helper did not reassemble and execute a split PING command.")
        first_pong_nonce = pong["nonce"]

        child.stdin.write(b"x" * 65)
        child.stdin.flush()
        overflow = None
        deadline = time.monotonic() + 2
        while time.monotonic() < deadline:
            event = reader.read_event(deadline - time.monotonic())
            if event and event.get("error_kind") == "command_too_long":
                overflow = event
                break
        if not overflow:
            raise RuntimeError("The helper did not reject a command line over its 64-byte bound.")
        child.stdin.write(b"\nping\n")
        child.stdin.flush()
        resynchronized = False
        deadline = time.monotonic() + 2
        while time.monotonic() < deadline:
            event = reader.read_event(deadline - time.monotonic())
            if event and event.get("event") == "pong" and event.get("nonce", 0) > first_pong_nonce:
                resynchronized = True
                break
        if not resynchronized:
            raise RuntimeError("The helper did not resume command parsing after an oversized line.")

        child.stdin.write(b"close\n")
        child.stdin.flush()
        closed = False
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            event = reader.read_event(deadline - time.monotonic())
            if event and event.get("event") == "closed":
                closed = True
                break
        child.wait(timeout=3)
        if not closed or child.returncode != 0:
            raise RuntimeError("Explicit helper close did not close the control session cleanly.")
        first_session = connected["session_id"]
        first_generation = connected["server_generation_id"]

        eof_child = subprocess.Popen(
            [str(helper), "--socket", str(socket), "--name", "Ready-EOF-Probe",
             "--timeout-ms", "2000", "--poll-ms", "250"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            bufsize=0,
        )
        helpers.append(eof_child)
        eof_reader = JSONLineReader(eof_child.stdout)
        eof_connected = eof_reader.read_event(5)
        if not eof_connected or eof_connected.get("event") != "connected":
            raise RuntimeError("Second helper did not establish a separate persistent session.")
        eof_child.stdin.close()
        eof_closed = eof_reader.read_event(3)
        eof_child.wait(timeout=3)
        if not eof_closed or eof_closed.get("event") != "closed" or eof_child.returncode != 0:
            raise RuntimeError("EOF did not close the helper session without blocking.")
        if eof_connected.get("session_id") == first_session:
            raise RuntimeError("Separate persistent helper clients reused a control session ID.")
        if eof_connected.get("server_generation_id") != first_generation:
            raise RuntimeError("A single server process reported inconsistent startup generations.")
        return {
            "partialLinePreservesHeartbeatAndReassemblesPing": True,
            "oversizedLineIsBoundedAndParserResynchronizes": True,
            "explicitCloseAndStdinEOFCloseSession": True,
            "independentPersistentClientsBindDistinctSessionSameGeneration": True,
        }
    finally:
        for helper_process in helpers:
            if helper_process.poll() is None:
                helper_process.terminate()
                try:
                    helper_process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    helper_process.kill()
                    helper_process.wait(timeout=3)
            if helper_process.stdin and not helper_process.stdin.closed:
                helper_process.stdin.close()
            if helper_process.stdout:
                helper_process.stdout.close()
        if server_process.poll() is None:
            server_process.terminate()
            server_process.wait(timeout=5)


def main() -> None:
    require_space(ROOT)
    if not WORK.is_dir() or WORK.stat().st_dev == Path("/").stat().st_dev:
        raise RuntimeError("The approved external build volume is not mounted separately from the system volume.")
    require_space(WORK)
    build_root = WORK / "build"
    components_root = RESEARCH / "components" / "rgpu-control-host"
    swift_scratch = build_root / "external-gpu-control-registry-swiftpm"
    tests_root = WORK / "tests"
    temp_root = WORK / "tmp"
    for path in (build_root, components_root, tests_root, temp_root, swift_scratch):
        path.mkdir(parents=True, exist_ok=True)

    environment = os.environ.copy()
    environment["TMPDIR"] = str(temp_root) + "/"
    environment["CMAKE_BUILD_PARALLEL_LEVEL"] = "1"
    module_cache = WORK / "cache" / "external-gpu-control-registry-swift"
    clang_cache = WORK / "cache" / "external-gpu-control-registry-clang"
    module_cache.mkdir(parents=True, exist_ok=True)
    clang_cache.mkdir(parents=True, exist_ok=True)
    environment["CLANG_MODULE_CACHE_PATH"] = str(clang_cache)

    staged = run(
        [
            "python3",
            str(CONTROL_HOST / "build_and_stage.py"),
            "--build-root",
            str(build_root),
            "--components-root",
            str(components_root),
        ],
        cwd=ROOT,
        env=environment,
        capture_output=True,
        text=True,
    )
    component = json.loads(staged.stdout.splitlines()[-1])
    helper_manifest = Path(component["manifest"])

    server_build = build_root / "rgpu-control-server-arm64"
    run(
        [
            "cmake",
            "-S",
            str(TRANSPORT),
            "-B",
            str(server_build),
            "-DCMAKE_OSX_ARCHITECTURES=arm64",
            "-DCMAKE_BUILD_TYPE=Release",
            "-DBUILD_TESTING=OFF",
        ],
        cwd=ROOT,
        env=environment,
    )
    run(
        ["cmake", "--build", str(server_build), "--target", "remote-gpu-server", "--parallel", "1"],
        cwd=ROOT,
        env=environment,
    )
    server = server_build / "remote-gpu-server"
    helper = Path(component["binary"])
    helper_checks = exercise_persistent_helper(helper, server)

    run(
        [
            "swift",
            "build",
            "--scratch-path",
            str(swift_scratch),
            "--product",
            "LauncherCore",
            "--jobs",
            "1",
            "-Xswiftc",
            "-enable-testing",
            "-Xswiftc",
            "-module-cache-path",
            "-Xswiftc",
            str(module_cache),
        ],
        cwd=ROOT,
        env=environment,
        stdout=subprocess.DEVNULL,
    )
    products = Path(
        subprocess.check_output(
            ["swift", "build", "--scratch-path", str(swift_scratch), "--show-bin-path"],
            cwd=ROOT, text=True
        ).strip()
    )
    modules = products if (products / "LauncherCore.swiftmodule").exists() else products / "Modules"
    archive = products / "libLauncherCore.a"
    if not archive.is_file():
        raise RuntimeError("LauncherCore static archive was not emitted.")
    probe = build_root / "ExternalGPUControlRegistryProbe"
    run(
        [
            "swiftc",
            "-j",
            "1",
            "-swift-version",
            "5",
            "-enable-testing",
            "-parse-as-library",
            "-module-cache-path",
            str(module_cache),
            "-I",
            str(modules),
            str(ROOT / "Sources/ReadyLauncher/ExternalGPUControlRegistry.swift"),
            str(ROOT / "Synthetic/ExternalGPUControlRegistryProbe.swift"),
            str(archive),
            "-o",
            str(probe),
        ],
        cwd=ROOT,
        env=environment,
    )

    with tempfile.TemporaryDirectory(prefix="external-gpu-control-registry-", dir=tests_root) as scratch:
        result = run(
            [str(probe), scratch, str(helper_manifest), str(server)],
            cwd=ROOT,
            env=environment,
            capture_output=True,
            text=True,
            timeout=90,
        )
        report = json.loads(result.stdout)
        if not report.get("passed"):
            raise RuntimeError("External GPU control registry probe failed:\n" + result.stdout)
        report["helperComponentSHA256"] = component["component"]
        report["helperBinarySHA256"] = component["binarySHA256"]
        report["checks"].update(helper_checks)
        report["passed"] = report["passed"] and all(helper_checks.values())
        report["scope"] = (
            "real persistent RGPU1.0 helper/server lifecycle; no adapter, renderer, Vulkan stream, "
            "VM, game, or presentation claim"
        )
        report_path = build_root / "external-gpu-control-registry-report.json"
        report_path.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")
        print(json.dumps(report, indent=2, sort_keys=True))
        print(f"Report: {report_path}")


if __name__ == "__main__":
    main()
