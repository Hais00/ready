#!/usr/bin/python3 -B
# SPDX-License-Identifier: GPL-3.0-only
"""Test endpoint, using an inherited socket only. Handles the fixture's clear pass."""
import json
import os
import socket
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
REGISTRY = 2**64 - 2  # Reserved by Tests/NativeHosted/Host.m --mock-display.
MAGIC = 0x314D4E52
REQUEST = struct.Struct("<IIQ8Q")
COMMAND = struct.Struct("<II10Q")


def clear_color(packet):
    words = COMMAND.unpack_from(packet)[2:]
    assert words[1:3] == (2, 1)  # load clear, store
    red, green, blue, alpha = [round(struct.unpack("<f", struct.pack("<I", x))[0] * 255) for x in words[3:7]]
    return words[0], bytes([blue, green, red, alpha])


def serve(channel, case):
    env = os.environ
    assert env["READY_LINUX_GPU_VENDOR"] == "nvidia" and int(env["READY_LINUX_GPU_PCI_ID"]) == REGISTRY
    assert env["READY_ELF_CACHE_HOME"] == env["READY_ELF_HOST_DIRS"]
    for key in ("READY_NATIVE_GPU_CACHE", "READY_ELF_CACHE_HOME"):
        folder = Path(env[key])
        assert ROOT in folder.parents and folder.is_dir() and folder.name.startswith("10de-1e07-")
    assert "MESA_SHADER_CACHE_DISABLE" not in env
    display = env.get("READY_NATIVE_GPU_DISPLAY") == "1"
    wave = env.get("READY_NATIVE_GPU_PYROWAVE") == "1"
    assert not (display and wave)
    route = 1 if display else 2 if wave else 0
    assert route == {"display": 1, "reject-display": 1, "wave420": 2, "wave444": 2}.get(case, 0)
    if wave:
        chroma = int(case[-3:])
        assert env["READY_NATIVE_GPU_CHROMA"] == str(chroma)
        assert env["READY_NATIVE_GPU_RATE"] == "225" and env["READY_NATIVE_GPU_HZ"] == "60"
    assert env.get("READY_PRESENT_MODE") == (None if display else "fifo")
    caps = (1, 3, 5)[route]
    vendor = 0x1002 if case == "reject-vendor" else 0x10DE
    device = 0x1E08 if case == "reject-device" else 0x1E07
    hello = struct.pack("<6I", 0x31474E52, 1, 0, vendor, device, 3 if case == "reject-route" else caps)
    channel.sendall(hello[:7])
    channel.sendall(hello[7:])
    textures, buffers = {}, {}
    sequence = []
    identifier = submitted = samples = delivered = payload_bytes = 0
    with channel.makefile("rb") as stream:
        while header := stream.read(REQUEST.size):
            magic, op, length, *args = REQUEST.unpack(header)
            assert magic == MAGIC and length <= 4096
            packet = stream.read(length)
            assert len(packet) == length
            value, status, data = 0, 0, b""
            if op == 1:
                data = struct.pack("<QQII256s", REGISTRY, 1 << 30, 256, 32, b"SIMULATED NVIDIA 10de:1e07")
            elif op == 16:
                value = route
            elif op in (3, 6):
                identifier += 1
                value = identifier
                if op == 3:
                    assert not display and args[0] == 256
                    buffers[value] = bytearray(args[0])
                else:
                    assert args[:3] == [640, 360, 80]
                    textures[value] = None
            elif op == 12:
                assert len(packet) == args[0] * COMMAND.size
                records = list(COMMAND.iter_unpack(packet))
                assert [r[0] for r in records] == ([2, 4] if display else [2, 4, 3, 14, 4])
                target, bgra = clear_color(packet)
                assert target in textures
                assert bgra == bytes([32, 64, 128 if submitted % 2 == 0 else 192, 255])
                textures[target] = bgra
                if not display:
                    src, x, y, width, height, dst, offset, pitch = records[3][2:10]
                    assert (src, x, y, width, height, offset, pitch) == (target, 320, 180, 1, 1, 0, 256)
                    buffers[dst][:4] = bgra
                submitted += 1
            elif op == 4:
                assert not display and args[1] == 0 and args[2] == len(packet) == 256
                buffers[args[0]][:] = packet
            elif op == 5:
                # First contents maps the full sample. Subsequent 1x1 BGRA
                # blits publish just the written pixel, excluding row padding.
                count = 4 if samples else 256
                assert not display and args[1:3] == [0, count]
                data = bytes(buffers[args[0]][:count])
                samples += 1
            elif op in (8, 17, 18):
                assert op == (8, 17, 18)[route]
                assert submitted == delivered + 1
                pixel = textures[args[0]]
                if op == 8:
                    assert args[1:5] == [0, 0, 640, 360]
                    data = pixel * (640 * 360)
                else:
                    assert args[1:3] == [640, 360]
                    if op == 18:
                        data = (ROOT / f"frame-{chroma}-{pixel[2]}.bin").read_bytes()
                        assert 8 <= len(data) < 640 * 360 * 4
                        geometry, flags = struct.unpack_from("<II", data)
                        assert (geometry & 0x3FFF) + 1 == 640 and ((geometry >> 14) & 0x3FFF) + 1 == 360
                        assert bool(flags & (1 << 26)) == (chroma == 444)
                    elif case == "reject-display":
                        status, data = 1, b"Test renderer rejected display request"
                if not status:
                    sequence.append(pixel[2])
                    delivered += 1
                    payload_bytes += len(data)
            elif op == 11:
                textures.pop(args[0], None)
                buffers.pop(args[0], None)
            else:
                raise AssertionError(f"Unexpected operation {op}")
            channel.sendall(struct.pack("<IIQQ", MAGIC, status, value, len(data)) + data)
    expected = 0 if case.startswith("reject-") else 42
    assert delivered == expected and submitted == (1 if case == "reject-display" else expected)
    assert samples == (0 if display else expected)
    assert sequence == [128, 192] * (expected // 2)
    if display:
        assert payload_bytes == 0
    elif not wave:
        assert payload_bytes == expected * 640 * 360 * 4
    (ROOT / f"{case}.json").write_text(json.dumps(dict(route=route, frames=delivered,
        payload=payload_bytes, samples=samples, colors=len(set(sequence)))))


if __name__ == "__main__":
    assert __debug__ and sys.argv[1] == "--join" and sys.argv[3] == "game"
    assert Path(sys.argv[4]) == ROOT / "Contents/MacOS/ReadyNativeGPU"
    assert sys.argv[2] in {"framebuffer", "wave420", "wave444", "display", "reject-display",
                           "reject-device", "reject-vendor", "reject-route"}
    with socket.socket(fileno=0) as peer:
        assert peer.family == socket.AF_UNIX and not peer.getpeername()
        peer.settimeout(30)
        serve(peer, sys.argv[2])
