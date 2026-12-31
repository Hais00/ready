#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Capture function-specialization requests from a newly built Ready guest only."""
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile

MAGIC = 0x314D4E52
REQUEST = struct.Struct("<IIQ8Q")
NAME = b"ready_scene"


def check(directory):
    host = directory / "Host"
    metal = (directory / "Scene.metallib").read_bytes()
    assert metal.startswith(b"MTLB")
    channel, peer = socket.socketpair()
    with channel, peer, tempfile.TemporaryFile(dir=directory) as output:
        if channel.fileno() == 3:
            channel.set_inheritable(True)
        env = {"HOME": str(directory / "home"), "CFFIXED_USER_HOME": str(directory / "home"),
               "TMPDIR": str(directory / "tmp") + "/", "PATH": "/usr/bin:/bin"}
        pid = os.posix_spawn(str(host), [str(host), "--mock-constants"], env,
                             file_actions=[(os.POSIX_SPAWN_DUP2, channel.fileno(), 3),
                                           (os.POSIX_SPAWN_DUP2, output.fileno(), 1)])
        channel.close()
        peer.settimeout(15)
        pending = set()
        observed = []
        calls = []
        try:
            with peer.makefile("rb") as stream:
                while header := stream.read(REQUEST.size):
                    magic, op, size, *args = REQUEST.unpack(header)
                    assert magic == MAGIC and size <= len(metal)
                    payload = stream.read(size)
                    assert len(payload) == size
                    value, data = 0, b""
                    calls.append(op)
                    if op == 1:
                        data = struct.pack("<QQII256s", 2**64 - 2, 1 << 30, 256, 32, b"Constant test")
                    elif op == 16:
                        pass  # Framebuffer route, without a draw or a present.
                    elif op == 2:
                        assert payload == metal
                        value = 1
                        pending.add(value)
                    elif op == 13:
                        assert args[0] == 1 and 1 in pending
                        data = b"\x03" + NAME + b"\0"
                    elif op == 23:
                        assert args[:2] == [1, len(NAME)] and 1 in pending
                        assert payload[:len(NAME)] == NAME
                        records = payload[len(NAME):]
                        assert args[2] in (0, 1) and len(records) == 16 * args[2]
                        observed.append(struct.unpack("<4I", records) if records else None)
                        value = len(observed) + 1
                        pending.add(value)
                    elif op == 11:
                        assert args[0] in pending
                        pending.remove(args[0])
                    else:
                        raise AssertionError(f"Unexpected operation {op} in constants-only test")
                    peer.sendall(struct.pack("<IIQQ", MAGIC, 0, value, len(data)) + data)
        finally:
            peer.close()
            _, status = os.waitpid(pid, 0)
        output.seek(0)
        report = output.read().decode()
        print(report, end="")
        assert os.waitstatus_to_exitcode(status) == 0
        assert [op for op in calls if op != 11] == [1, 16, 2, 13, 23, 23, 23, 23]
        zero = (0, 29, 0, 0)  # index, MTLDataTypeInt, Int32 bits, reserved
        assert observed == [zero, None, (0, 29, 1, 0), zero], observed
        assert calls.count(11) == 5 and not pending
        print("PASS scene int32 [0, reset, 1, copy=0], 5 releases, no shader execution")


if __name__ == "__main__":
    if not __debug__ or len(sys.argv) != 2:
        sys.exit("usage: python3 test_constants.py scratch-directory")
    scratch = Path(sys.argv[1]).resolve()
    scratch.mkdir(mode=0o700, parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="constants.", dir=scratch) as root:
        build = Path(__file__).resolve().with_name("build.sh")
        subprocess.run([build, root], check=True, env={"PATH": os.environ["PATH"]})
        check(Path(root))
