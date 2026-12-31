#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Test Schannel in a disposable Wine prefix, without store data or a GPU."""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import shutil
import ssl
import subprocess
import tempfile
import threading

HERE = Path(__file__).resolve().parent


class ProbeServer(ThreadingHTTPServer):
    def get_request(self):
        try:
            return super().get_request()
        except ssl.SSLError as exc:
            print("READY_TLS server policy", exc.reason)
            raise


class Handler(BaseHTTPRequestHandler):
    def do_HEAD(self):
        self.server.requests += 1
        self.send_response(204)
        self.end_headers()

    def log_message(self, *_):
        pass


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("work", "mingw", "root", "host", "wine", "darwin-app"):
        parser.add_argument("--" + name, type=lambda s: Path(s).resolve(strict=True), required=name in ("work", "mingw"))
    parser.add_argument("--online", action="store_true", help="also send an unauthenticated HTTPS HEAD to Epic")
    args = parser.parse_args()
    linux = [args.root, args.host, args.wine]
    if (args.darwin_app and any(linux)) or (not args.darwin_app and not all(linux)):
        parser.error("Choose --darwin-app or provide all of --root, --host and --wine")
    if args.darwin_app:
        subprocess.run(["codesign", "--verify", "--deep", "--strict", args.darwin_app], check=True)
    with tempfile.TemporaryDirectory(prefix="tls-", dir=args.work) as tmp:
        base = Path(tmp)
        (base / "home").mkdir()
        (base / "game").mkdir()
        compiler = args.mingw / "bin/x86_64-w64-mingw32-clang"
        subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", HERE / "tests/win64_https.c",
                        "-o", base / "game/probe.exe", "-lsecur32", "-lwinhttp"], check=True)
        openssl = shutil.which("openssl") or "/usr/bin/openssl"
        subprocess.run([openssl, "req", "-new", "-newkey", "rsa:2048", "-nodes", "-x509",
                        "-days", "1", "-subj", "/CN=127.0.0.1", "-addext", "subjectAltName=IP:127.0.0.1",
                        "-keyout", "private.key", "-out", "untrusted.pem"], cwd=base,
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, check=True)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(base / "untrusted.pem", base / "private.key")
        with ProbeServer(("127.0.0.1", 0), Handler) as server:
            server.requests = 0
            server.socket = context.wrap_socket(server.socket, server_side=True)
            threading.Thread(target=server.serve_forever, daemon=True).start()
            if args.darwin_app:
                # The exact same Win64 probe, in the normal ARM64EC/FEX path.
                prefix = base / "prefix"
                prefix.mkdir(mode=0o700)
                env = dict(HOME=str(base / "home"), TMPDIR=str(base) + "/", PATH="/usr/bin:/bin",
                           WINEPREFIX=str(prefix), WINEARCH="win64", READY_WINE_GPU="0", READY_WINE_SCREEN="off",
                           WINEDEBUG="-all,warn+secur32,warn+schannel,warn+winhttp,err+crypt",
                           WINEDLLOVERRIDES="mscoree,mshtml=d;winemenubuilder.exe=d")
                cmd = [args.darwin_app / "Contents/MacOS/ReadyEngine", "--wine", base / "game/probe.exe",
                       str(server.server_port)]
            else:
                mount = f"/home={base}/home;/opt/wine={args.wine}:ro;/game={base}/game:ro"
                env = {"FEXDARWIN_LKD": "1", "FEXDARWIN_ROOT": str(args.root), "FEXDARWIN_ROOT_RO": "1",
                       "FEXDARWIN_BIND": mount, "PATH": "/usr/bin:/bin"}
                script = r"""
                    set -e
                    wine=/opt/wine/bin/wine
                    $wine reg add 'HKCU\Software\Wine\Drivers' /v Graphics /t REG_SZ /d null /f >/dev/null
                    status=0
                    $wine 'Z:\game\probe.exe' "$@" || status=$?
                    /opt/wine/bin/wineserver -w
                    exit "$status"
                """
                cmd = [args.host / "fexdarwin-run", "--env", "HOME=/home", "--env", "WINEPREFIX=/home/prefix",
                       "--env", "WINE_HOST_PAGE_SIZE=16384", "--env", "WINEDEBUG=-all,warn+secur32,warn+schannel,warn+winhttp,err+crypt",
                       "--env", "WINEDLLOVERRIDES=winemenubuilder.exe=d;mscoree,mshtml=",
                       "/bin/sh", "-c", script, "tls", str(server.server_port)]
            if args.online:
                cmd.append("online")
            try:
                result = subprocess.run(cmd, env=env, cwd=base, stdin=subprocess.DEVNULL,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
            finally:
                server.shutdown()
                if args.darwin_app:
                    subprocess.run([args.darwin_app / "Contents/Resources/Engine/wine/bin/wineserver", "-w"],
                                   cwd=base, env=env, check=True)
            if "READY_DISPLAY_LIBRARY acquired=" in result.stdout:
                raise RuntimeError("The CPU-only TLS probe acquired an external GPU")
            for line in result.stdout.splitlines():
                if line.startswith("READY_TLS ") or "err:" in line or "warn:" in line:
                    print(line[:200])
            denied = ("READY_TLS endpoint=untrusted http=0 error=12045" in result.stdout or
                      ("READY_TLS endpoint=untrusted http=0 error=12157" in result.stdout and
                       "netconn_secure_connect cert verify failed: 12045" in result.stdout))
            if (result.returncode or server.requests or not denied or "READY_TLS schannel=0x00000000" not in result.stdout or
                    "READY_TLS endpoint=untrusted" not in result.stdout or
                    (args.online and "READY_TLS endpoint=epic" not in result.stdout)):
                raise SystemExit(f"Schannel verification failed (exit {result.returncode}, trusted bad CA {server.requests})")
            print("Wine Schannel passed, including rejection of an untrusted local certificate")


if __name__ == "__main__":
    main()
