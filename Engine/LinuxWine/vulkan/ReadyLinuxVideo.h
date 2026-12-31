// SPDX-License-Identifier: GPL-3.0-only
// Ready video service commands and picture formats.
#pragma once
#include <stdint.h>

// ReadyLinuxMessage.value, far from the Vulkan commands of ReadyVkCommands.h.
enum ReadyVideoCommand {
    // out args[0]: number of READY_VIDEO_* profiles, args[1 + i]: profile |
    // maximum width << 16 | maximum height << 32. Only what a decoder reports.
    // args[31]: 1 when READY_VIDEO_BGRA pictures exist.
    READY_VIDEO_PROFILES = 0x10000,
    // in: width, height, ReadyVideoFormat. out: 0 id, 1 bytes, 2 pitch, 3 pitch
    // of the chroma plane, 4 its offset, 5 the DRM format modifier. Zero is linear:
    // always for NV12, for BGRA when the driver can draw into such an image.
    READY_VIDEO_ALLOCATE,
    READY_VIDEO_FREE,     // in: id. Ends one holder. A Vulkan import keeps the memory alive.
    READY_VIDEO_DESCRIBE, // in: id. out: 0 memory type bits, 1 bytes
    READY_VIDEO_OPEN,     // in: profile. out: 0 decoder
    READY_VIDEO_CLOSE,    // in: decoder
    // in: decoder, picture, address, bytes, offset of the first tile (AV1).
    // Returns when the picture is ready for the graphics queue.
    READY_VIDEO_DECODE,
    READY_VIDEO_KEEP,     // in: id. One more holder: a surface made from its descriptor.
    READY_VIDEO_END,
};

// Both profiles use 8-bit 4:2:0 NV12 pictures.
enum ReadyVideoProfile {
    READY_VIDEO_VP9 = 1, // profile 0
    READY_VIDEO_AV1,     // main
    READY_VIDEO_PROFILE_END,
};

enum ReadyVideoFormat { READY_VIDEO_NV12, READY_VIDEO_BGRA };

enum { READY_VIDEO_MAX_BYTES = 64 << 20 };

// The descriptor of a picture is a memfd of the picture's size. Its first
// bytes name the picture. Nothing reads its other bytes.
struct ReadyVideoTicket {
    uint32_t magic, size;
    uint64_t picture;
};
enum { READY_VIDEO_TICKET = 0x56444d52 };
