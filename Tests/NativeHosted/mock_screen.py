#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise --display using only a private synthetic renderer. No display output."""
import os
import socket
import struct
import sys
import tempfile
from pathlib import Path

MAGIC = 0x314D4E52
REQUEST = struct.Struct("<IIQ8Q")
REGISTRY = 42424242


def check(host, height, mismatch=False):
    channel, peer = socket.socketpair()
    with channel, peer, tempfile.TemporaryFile(dir=host.parent) as output:
        if channel.fileno() == 3:
            channel.set_inheritable(True)
        env = dict(os.environ, READY_NATIVE_BENCH=str(height), READY_NATIVE_BENCH_REGISTRY=str(REGISTRY))
        pid = os.posix_spawn(str(host), [str(host), "--display"], env,
                             file_actions=[(os.POSIX_SPAWN_DUP2, channel.fileno(), 3),
                                           (os.POSIX_SPAWN_DUP2, output.fileno(), 1)])
        channel.close()
        peer.settimeout(30)
        submitted = presented = 0
        with peer.makefile("rb") as stream:
            while header := stream.read(REQUEST.size):
                magic, op, size, *args = REQUEST.unpack(header)
                assert magic == MAGIC and size < 1 << 20
                packet = stream.read(size)
                assert len(packet) == size
                value, data = 0, b""
                if op == 1:  # Ready device metadata
                    data = struct.pack("<QQII256s", REGISTRY + mismatch, 1 << 30, 256, 32, b"Mock only")
                elif op == 16:
                    value = 1  # display-only route
                elif op == 2:
                    assert packet.startswith(b"MTLB")
                    value = 1
                elif op == 13:
                    data = b"\x01ready_bench_triangle\0\x02ready_bench_pattern\0"
                elif op in (10, 20):  # render pipeline
                    value = 2
                elif op == 6:
                    assert args[:3] == [height * 16 // 9, height, 80]
                    value = 3 + submitted
                elif op == 12:
                    commands = [struct.unpack_from("<I", packet, 88 * i)[0] for i in range(args[0])]
                    assert 10 in commands and 3 not in commands  # draw, no blit
                    submitted += 1
                elif op == 17:
                    assert args[1:3] == [height * 16 // 9, height] and submitted == presented + 1
                    presented += 1
                elif op != 11:  # release
                    raise AssertionError(f"Unexpected operation {op} on display path")
                peer.sendall(struct.pack("<IIQQ", MAGIC, 0, value, len(data)) + data)
        _, code = os.waitpid(pid, 0)
        output.seek(0)
        report = output.read().decode()
        print(report, end="")
        fields = dict(word.split("=", 1) for word in report.split() if "=" in word)
        assert fields["hostPresents"] == "0" and fields["visible"] == "0"
        assert int(fields["displayPresents"]) == submitted == presented
        assert int(fields["firstFrame"]) == int(not mismatch)
        assert os.waitstatus_to_exitcode(code) == int(mismatch)
        if mismatch:
            assert fields["guestStatus"] == "15" and presented == 0
        else:
            assert fields["guestStatus"] == "0" and fields["physicalFlips"] == "unmeasured"
            assert int(fields["guestAcks"]) == presented and float(fields["seconds"]) >= 2.4


if __name__ == "__main__":
    executable = Path(sys.argv[1]).resolve(strict=True)
    check(executable, 720, mismatch=True)
    check(executable, 720)
    check(executable, 1080)
