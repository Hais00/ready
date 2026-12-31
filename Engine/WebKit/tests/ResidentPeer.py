#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-only
"""CPU peer for IPC tests. No driver, service, network or video decoding."""
import os
import struct
import sys

read = sys.stdin.buffer.read
write = sys.stdout.buffer.write
frames = {}
serial = 0
while True:
    header = read(20)
    if not header:
        break
    request, width, op, size = struct.unpack('<Q3I', header)
    payload = read(size)
    if width:
        serial += 1
        offset = 0
        valid = True
        while offset < len(payload):
            item = struct.unpack_from('<16I', payload, offset)
            offset += 64
            if item[14] >= 4:
                valid &= payload[offset:offset+16] in frames
                offset += 16
            else:
                offset += item[11] * item[12] * [4, 3, 3, 8][item[14]]
        assert offset == len(payload)
        response = struct.pack('<QQ', 1, serial) if valid else bytes(16)
    else:
        response = b''
        if op == 1:
            stream, codec, w, h, bitrate, key, count = struct.unpack_from('<Q6I', payload)
            assert codec in (2, 5) and (w, h) == (3840, 2160) and count == size-32
            response = os.urandom(16)
            frames[response] = codec
        elif op == 2 and payload in frames:
            # Video-range neutral grey. A canvas read must see opaque pixels.
            response = bytes([128] if frames[payload] == 2 else [0, 128]) * (3840 * 2160 * 3 // 2)
        elif op == 3 and payload in frames:
            del frames[payload]
            response = bytes([1])
        elif op == 4:
            response = bytes([1])
    write(struct.pack('<QI', request, len(response)) + response)
    sys.stdout.buffer.flush()
