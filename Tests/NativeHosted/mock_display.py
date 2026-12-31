#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Simulate display acknowledgments. Never start a renderer or open a monitor."""
import os
import socket
import struct
import sys
import tempfile
from pathlib import Path

MAGIC = 0x314D4E52
REQUEST = struct.Struct("<IIQ8Q")


def check(host, reject):
    channel, peer = socket.socketpair()
    with channel, peer, tempfile.TemporaryFile(dir=host.parent) as output:
        if channel.fileno() == 3:
            channel.set_inheritable(True)
        pid = os.posix_spawn(str(host), [str(host), "--mock-display"], os.environ,
                             file_actions=[(os.POSIX_SPAWN_DUP2, channel.fileno(), 3),
                                           (os.POSIX_SPAWN_DUP2, output.fileno(), 1)])
        channel.close()
        peer.settimeout(30)
        submitted = presented = 0
        with peer.makefile("rb") as stream:
            while header := stream.read(REQUEST.size):
                magic, op, size, *args = REQUEST.unpack(header)
                assert magic == MAGIC and size < 4096
                packet = stream.read(size)
                assert len(packet) == size
                result, status, data = 0, 0, b""
                if op == 1:  # ReadyNativeTransport device metadata
                    data = struct.pack("<QQII256s", 2**64 - 2, 1 << 30, 256, 32, b"Simulated display")
                elif op == 16:  # Route
                    result = 1
                elif op == 6:  # Synthetic texture
                    assert args[:3] == [640, 360, 80]
                    result = 1 + submitted
                elif op == 12:  # One clear pass, without pixel readback
                    assert args[0] == 2 and len(packet) == 176
                    submitted += 1
                elif op == 17:
                    assert args[1:3] == [640, 360] and submitted == presented + 1
                    if reject:
                        status, data = 1, b"Simulated presentation failure"
                    else:
                        presented += 1
                elif op != 11:  # Release
                    raise AssertionError(f"Unexpected operation {op} on display path")
                peer.sendall(struct.pack("<IIQQ", MAGIC, status, result, len(data)) + data)
        _, code = os.waitpid(pid, 0)
        output.seek(0)
        report = output.read().decode()
        print(report, end="")
        fields = dict(word.split("=", 1) for word in report.split())
        assert fields["bound"] == "1" and fields["hostPresents"] == "0" and fields["visible"] == "0"
        assert int(fields["mockDisplayPresents"]) == presented
        assert int(fields["firstFrame"]) == int(not reject) and int(fields["guestStatus"]) == (12 if reject else 0)
        assert os.waitstatus_to_exitcode(code) == int(reject)
        assert presented == (0 if reject else 42) and submitted == (1 if reject else 42)


if __name__ == "__main__":
    executable = Path(sys.argv[1]).resolve(strict=True)
    check(executable, reject=False)
    check(executable, reject=True)
