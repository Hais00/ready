#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise live interface selection in one Windows process without Internet access."""
import argparse
import os
from pathlib import Path
import selectors
import struct
import subprocess
import tempfile
import time

HERE = Path(__file__).resolve().parent
SANDBOX = "(version 1) (allow default) (deny network-outbound (remote ip))"


def output_line(selector, pipe, expected, deadline):
    while time.monotonic() < deadline:
        if not selector.select(max(0, deadline - time.monotonic())):
            break
        line = pipe.readline()
        if not line:
            break
        if line.startswith(expected):
            return line.strip().split()[1:]
    raise RuntimeError(f"Unable to read {expected.decode()} from the Wine probe")


def probe(argv, directory, environment, policy):
    with open(directory / "wine.log", "wb") as error_log:
        task = subprocess.Popen(argv, cwd=directory, env=environment, stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE, stderr=error_log, bufsize=0)
        try:
            with selectors.DefaultSelector() as selector, policy.open("r+b", buffering=0) as writer:
                selector.register(task.stdout, selectors.EVENT_READ)
                deadline = time.monotonic() + 180
                for phase, scope in enumerate((0, 0xffffffff, 0)):
                    event = output_line(selector, task.stdout, b"READY_NETWORK_PHASE", deadline)
                    assert event == [str(phase).encode()], event
                    # The child has acknowledged the previous phase and is
                    # blocked on the pipe while the aligned index is written.
                    writer.seek(4)
                    assert writer.write(struct.pack("=I", scope)) == 4
                    task.stdin.write(b"y")
                    statuses = [int(value) for value in output_line(
                        selector, task.stdout, b"READY_NETWORK_ERRORS", deadline)]
                    print(f"Phase {phase}: {statuses}", flush=True)
                    assert len(statuses) == 4 and all(s > 0 for s in statuses)
                    if scope:
                        assert all(s == 10050 for s in statuses), statuses
                    else:
                        assert all(s != 10050 for s in statuses), statuses
            assert task.wait(timeout=45) == 0
        finally:
            if task.poll() is None:
                task.stdin.close()
                try:
                    task.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    task.kill()
                    task.wait(timeout=5)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("work", "mingw", "root", "host", "wine", "darwin-app"):
        parser.add_argument("--" + name, type=lambda s: Path(s).resolve(strict=True),
                            required=name in ("work", "mingw"))
    parser.add_argument("--darwin-runtime", type=lambda s: Path(s).resolve(strict=True),
                        help="use a private rebuilt Darwin Wine runtime with the signed host")
    args = parser.parse_args()
    if args.darwin_runtime and not args.darwin_app:
        parser.error("--darwin-runtime requires --darwin-app")
    linux = [args.root, args.host, args.wine]
    if (args.darwin_app and any(linux)) or (not args.darwin_app and not all(linux)):
        parser.error("Choose --darwin-app or provide all of --root, --host and --wine")
    with tempfile.TemporaryDirectory(prefix="wine-network-", dir=args.work) as temporary:
        base = Path(temporary)
        home = base / "home"
        home.mkdir(mode=0o700)
        policy = base / "policy"
        fd = os.open(policy, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
        with os.fdopen(fd, "wb") as writer:
            writer.write(struct.pack("=II", 1, 0))
        executable = home / "network.exe"
        arch = "aarch64" if args.darwin_app else "x86_64"
        compiler = args.mingw / f"bin/{arch}-w64-mingw32-clang"
        subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror",
                        HERE / "tests/win64_network.c", "-o", executable, "-lws2_32"], check=True)
        sandbox = ["/usr/bin/sandbox-exec", "-p", SANDBOX]
        environment = dict(PATH="/usr/bin:/bin", READY_WINE_NETWORK_POLICY=str(policy))
        if args.darwin_app:
            environment.update(HOME=str(home), WINEPREFIX=str(home/"prefix"), TMPDIR=str(base)+"/",
                               READY_WINE_GPU="0", READY_WINE_SCREEN="off", READY_WINE_BACKGROUND="1",
                               WINEDLLOVERRIDES="mscoree,mshtml=d;winemenubuilder.exe=d", WINEDEBUG="-all")
            engine = args.darwin_app / "Contents/MacOS/ReadyEngine"
            argv = [*sandbox, engine, "--wine", executable]
            runtime = args.darwin_runtime or args.darwin_app/"Contents/Resources/Engine/wine"
            environment.update(READY_WINE_DIR=str(runtime), WINESERVER=str(runtime/"bin/wineserver"))
            cleanup = [*sandbox, runtime/"bin/wineserver", "-w"]
        else:
            environment.update(FEXDARWIN_LKD="1", FEXDARWIN_ROOT=str(args.root), FEXDARWIN_ROOT_RO="1",
                               FEXDARWIN_BIND=f"/home={home};/opt/wine={args.wine}:ro")
            engine = [*sandbox, args.host / "fexdarwin-run", "--env", "HOME=/home", "--env", "WINEPREFIX=/home/prefix",
                      "--env", "WINE_HOST_PAGE_SIZE=16384", "--env", "WINEDEBUG=-all",
                      "--env", "WINEDLLOVERRIDES=mscoree,mshtml=d;winemenubuilder.exe=d"]
            argv = [*engine, "/bin/sh", "-c",
                    r"""set -e
                    /opt/wine/bin/wine reg add 'HKCU\Software\Wine\Drivers' /v Graphics /t REG_SZ /d null /f >/dev/null
                    /opt/wine/bin/wine 'Z:\home\network.exe'"""]
            cleanup = [*engine, "/opt/wine/bin/wineserver", "-w"]
        try:
            probe(argv, base, environment, policy)
        except (RuntimeError, subprocess.SubprocessError, AssertionError):
            for line in (base/"wine.log").read_text(errors="replace").splitlines()[-12:]:
                print(line.replace(str(base), "<private fixture>")[:240])
            raise
        finally:
            subprocess.run(cleanup, cwd=base, env=environment, timeout=30, check=True,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    print("A running Windows process followed all three network settings")


if __name__ == "__main__":
    main()
