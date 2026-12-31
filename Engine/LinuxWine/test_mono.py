#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the packaged Wine CLR offline without a game, store, GPU or user prefix."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile

from test_host import OFFLINE_PROFILE, wait_for_guest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--app", type=Path, required=True)
    parser.add_argument("--work", type=Path, help="private short scratch path for the Wine prefix")
    parser.add_argument("--timeout", type=int, default=20, help="seconds per guest invocation")
    options = parser.parse_args()
    if options.timeout <= 0:
        parser.error("--timeout must be positive")
    contents = options.app.resolve(strict=True) / "Contents"
    runtime = contents / "Resources/ReadySupport/LinuxWine"
    receipt = json.loads((runtime / "runtime.json").read_text())
    lock = json.loads(Path(__file__).with_name("source.json").read_text())
    preview = lock.get("winePreview")
    mono = preview["mono"] if preview and receipt.get("wineSource") == preview["wine"] else lock["wineMono"]
    host = contents / "Helpers/ReadyLinuxGuestHost"
    if (hashlib.sha256(host.read_bytes()).hexdigest() != receipt["hostSHA256"]
            or receipt["wineMono"] != mono):
        raise SystemExit("Incorrect guest host or Wine Mono receipt")
    version = mono["version"]
    with tempfile.TemporaryDirectory(dir=options.work or "/tmp", prefix="ready-mono-") as directory:
        home = Path(directory).resolve()
        if any(set(str(path)) & set(";=:") for path in (home, runtime)):
            parser.error("unrepresentable LKD bind path")
        (home / "probe.cs").write_text('class Probe { public static int Main() { '
                                      'System.Console.WriteLine("Ready CLR"); return 37; } }')
        env = {"PATH": "/usr/bin:/bin", "FEXDARWIN_LKD": "1", "FEXDARWIN_ROOT_RO": "1",
               "FEXDARWIN_ROOT": str(runtime / "rootfs"),
               "FEXDARWIN_BIND": f"/home={home};/opt/wine={runtime}/wine:ro"}

        def run(overrides, *args):
            command = ["/usr/bin/sandbox-exec", "-p", OFFLINE_PROFILE, host,
                       "--env", "HOME=/home", "--env", "WINEPREFIX=/home/prefix",
                       "--env", "LC_CTYPE=C.UTF-8", "--env", "WINE_HOST_PAGE_SIZE=16384",
                       "--env", "WINEDEBUG=-all,err+module",
                       "--env", f"WINEDLLOVERRIDES={overrides};winemenubuilder.exe=d",
                       "/bin/sh", "-c", 'cd /home && /opt/wine/bin/wine "$@"; result=$?; '
                       '/opt/wine/bin/wineserver -w || exit 38; exit "$result"', "_", *args]
            task = subprocess.Popen(command, env=env, stdin=subprocess.DEVNULL, text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            stdout, stderr = wait_for_guest(task, timeout=options.timeout)
            return task.returncode, stdout, stderr

        disabled = "mscoree,mshtml=d"
        enabled = "mscoree=b;mshtml=d"
        if run(disabled, "cmd.exe", "/c", "exit", "37")[0] != 37:
            raise SystemExit("Wine prefix setup failed")
        compiler = rf"Z:\opt\wine\share\wine\mono\wine-mono-{version}\lib\mono\4.5\mcs.exe"
        result = run(enabled, compiler, "-platform:x64", "probe.cs")
        if result[0] or not (home / "probe.exe").is_file():
            raise SystemExit(f"Cannot compile the CLR fixture: {result}")
        old = run(disabled, r"Z:\home\probe.exe")
        if old[0] != 53 or "mscoree.dll" not in old[2]:
            raise SystemExit(f"Expected missing mscoree on the disabled path: {old}")
        result = run(enabled, r"Z:\home\probe.exe")
        if result[0] != 37 or result[1].strip() != "Ready CLR":
            raise SystemExit(f"Managed x64 guest failed: {result}")
        # Rename on the host. A guest that substitutes an invalid character
        # on both create and open must not be able to pass this check.
        leaf = "probe \u03b1.exe"
        (home / "probe.exe").rename(home / leaf)
        result = run(enabled, "Z:\\home\\" + leaf)
        if result[0] != 37 or result[1].strip() != "Ready CLR":
            raise SystemExit(f"Managed Unicode launch failed: {result}")
        print("Wine CLR: reproduced 53, then ran the same x64 assembly with ASCII and Unicode names.")


if __name__ == "__main__":
    main()
