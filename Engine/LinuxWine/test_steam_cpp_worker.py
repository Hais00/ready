#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the native PE worker through both signed Wine entry points without a store account."""

import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import tempfile

from test_host import OFFLINE_PROFILE


def record(output, stage):
    for line in output.splitlines():
        try:
            event = json.loads(line)
        except (ValueError, UnicodeDecodeError):
            continue
        if isinstance(event, dict) and event.get("stage") == stage:
            return event
    return {}


def run(app, worker, workspace, kind):
    contents = app / "Contents"
    sandbox = ["/usr/bin/sandbox-exec", "-p", OFFLINE_PROFILE]
    home = workspace / kind
    home.mkdir(mode=0o700)
    env = {"HOME": str(home), "PATH": "/usr/bin:/bin", "TMPDIR": str(home) + "/"}
    linux = kind == "linux"
    if linux:
        runtime = contents / "Resources/ReadySupport/LinuxWine"
        mounts = f"/home/user={home};/opt/wine={runtime}/wine:ro;/mnt/worker={worker.parent}:ro"
        if any(set(str(path)) & set(";=:") for path in (home, runtime, worker)):
            raise ValueError("Unrepresentable Linux test mount")
        env.update(FEXDARWIN_LKD="1", FEXDARWIN_ROOT=str(runtime / "rootfs"),
                   FEXDARWIN_ROOT_RO="1", FEXDARWIN_BIND=mounts)
        base = [*sandbox, contents / "Helpers/ReadyLinuxGuestHost",
                "--env", "HOME=/home/user", "--env", "USER=user", "--env", "LOGNAME=user",
                "--env", "PATH=/opt/wine/bin:/usr/bin:/bin", "--env", "WINEPREFIX=/home/user/prefix",
                "--env", "WINE_HOST_PAGE_SIZE=16384", "--env", "WINEDEBUG=-all,err+module",
                "--env", "WINEDLLOVERRIDES=mscoree,mshtml=d;winemenubuilder.exe=d", "/bin/sh", "-c"]
        bootstrap = [*base, r'cd /home/user && wine reg add "HKCU\Software\Wine\Drivers" /v Graphics /t REG_SZ /d null /f >/dev/null; rc=$?; wineserver -w; exit "$rc"']
        command = [*base, r'cd /mnt/worker && wine "Z:\mnt\worker\ReadySteamHost.exe" "$@"; rc=$?; wineserver -w; exit "$rc"', "test"]
    else:
        prefix = home / "prefix"
        prefix.mkdir(mode=0o700)
        env.update(WINEARCH="win64", WINEPREFIX=str(prefix), READY_WINE_GPU="0", READY_WINE_SCREEN="off",
                   WINEDEBUG="-all,err+module", WINEDLLOVERRIDES="mscoree,mshtml=d;winemenubuilder.exe=d",
                   READY_GRAPHICS_LIBRARIES="0", WINEMSYNC="1")
        base = [*sandbox, contents / "MacOS/ReadyEngine", "--wine"]
        bootstrap = [*base, "wineboot", "-i"]
        command = [*base, worker]

    def invoke(args, payload):
        result = subprocess.run(args, cwd=home, env=env, input=payload, capture_output=True)
        if not linux:
            subprocess.run([*sandbox, contents / "Resources/Engine/wine/bin/wineserver", "-w"],
                           cwd=home, env=env, check=True)
        if any(marker in result.stderr for marker in (b"READY_DISPLAY_LIBRARY acquired=", b"READY_LINUX_GPU openpci=")):
            raise RuntimeError("Unexpected GPU activity in an offline worker test")
        return result

    ready = invoke(bootstrap, b"")
    if ready.returncode:
        raise RuntimeError(f"{kind}: prefix creation returned {ready.returncode}")
    # Publicly documented framing only. The diagnostic does not load the
    # Steam SDK or send this synthetic identity to any provider.
    context = struct.pack(">QII", (1 << 56) | (1 << 52) | (1 << 32) | 42, 3, 5)
    failures = []
    for mode, payload, expected, stage in [
        ("--self-test", b"", 0, "self_test"),
        ("--sdk-peer-context-check", context, 0, "sdk_peer_context_check"),
        ("--sdk-peer-context-check", bytes(16), 4, "sdk_peer_context_check"),
    ]:
        task = invoke([*command, mode], payload)
        info = record(task.stdout, stage)
        print(f"{kind} {stage} status={task.returncode} passed={info.get('passed')} valveLoaded={info.get('valveLoaded')}", flush=True)
        if task.returncode != expected or info.get("passed") is not (expected == 0) or info.get("valveLoaded") is not False:
            details = {key: info[key] for key in ("residentControlStarted", "residentAcceptStatus", "residentRejectStatus") if key in info}
            if details:
                print("  control details:", details, flush=True)
            # There are no users, credentials or game files in the sandbox.
            for line in task.stderr.splitlines()[-24:]:
                if b"err:module" in line or b"Unhandled" in line or b"error:" in line:
                    print(line.decode(errors="replace")[:196])
            print("  failed checks:", [key for key, value in info.items() if value is False and key not in {"valveLoaded", "credentialsRead"}], flush=True)
            failures.append(stage)
        if stage == "sdk_peer_context_check" and info.get("credentialsRead") is not False:
            failures.append("credential boundary")
    if failures:
        raise RuntimeError(f"{kind}: failed checks {failures}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--app", type=Path, required=True)
    parser.add_argument("--worker", type=Path)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--route", choices=("darwin", "linux", "both"), default="both")
    args = parser.parse_args()
    app = args.app.resolve(strict=True)
    subprocess.run(["codesign", "--verify", "--deep", "--strict", app], check=True)
    bundled = app / "Contents/Resources/ReadySupport/Build/ReadySteamWineHost/native/x86_64/ReadySteamHost.exe"
    src = args.worker or bundled
    if src.is_symlink() or not src.is_file():
        raise ValueError("Missing or linked PE worker")
    content = src.read_bytes()
    if args.worker is None:
        receipt = json.loads(bundled.with_name("worker.json").read_bytes())
        if receipt != {"schema": 1, "kind": "ready-steam-wine-cpp-worker-v1", "architecture": "x86_64",
                       "protocol": 1, "path": "native/x86_64/ReadySteamHost.exe", "sha256": hashlib.sha256(content).hexdigest()}:
            raise ValueError("Invalid signed worker receipt")
    with tempfile.TemporaryDirectory(prefix="rsc-", dir=args.work.resolve(strict=True)) as name:
        work = Path(name)
        binary = work / "bin"
        binary.mkdir(mode=0o700)
        worker = binary / "ReadySteamHost.exe"
        worker.write_bytes(content)
        worker.chmod(0o500)
        failures = []
        for route in ("darwin", "linux"):
            if args.route in ("both", route):
                try:
                    run(app, worker, work, route)
                except RuntimeError as error:
                    failures.append(str(error))
        if failures:
            raise SystemExit("; ".join(failures))


if __name__ == "__main__":
    main()
