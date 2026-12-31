// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace web_video {
constexpr uint32_t encodeH264 = 1, decodeVP9 = 2, decodeAV1 = 3, decodeH264 = 4, decodeVP9High = 5, decodeAV1High = 6, decodeHEVC = 7;
constexpr uint32_t keyFrame = 1, maxBytes = 16u << 20, maxOutputBytes = 32u << 20;
constexpr bool p010(uint32_t op) { return op == decodeVP9High || op == decodeAV1High || op == decodeHEVC; }

// A single fixed-size stream per helper. Requests are followed by exactly
// 'size' bytes and replies by a uint32 length then that many bytes. Zero
// means that the hardware route failed and the caller must retire it.
struct Request {
    uint32_t op, width, height, bitrate, flags, size;
    size_t nv12Bytes() const { return size_t(width) * height * 3 / 2; }
    size_t decodedBytes() const { return nv12Bytes() * (p010(op) ? 2 : 1); }
    bool valid() const {
        return width && width <= 4096 && !(width & 1) && height && height <= 2560 && !(height & 1)
            && !(flags & ~keyFrame) && size && size <= maxBytes && bitrate <= 2 * (UINT32_MAX / 3)
            && (((op == decodeVP9 || op == decodeAV1 || op == decodeH264 || p010(op)) && !bitrate) || (op == encodeH264 && size == nv12Bytes()));
    }
    bool sameStream(const Request &other) const {
        return op == other.op && width == other.width && height == other.height && bitrate == other.bitrate;
    }
};
static_assert(sizeof(Request) == 24 && std::endian::native == std::endian::little);

// The encoder crops to width x height. Extend the visible edges to the
// coded extent, preserving U/V pairs, including for non-macroblock sizes.
inline void uploadNV12(const Request &r, const uint8_t *input, uint8_t *mapped, size_t pitch, size_t rows, size_t codedHeight)
{
    for (size_t plane = 0; plane < 2; ++plane) {
        const size_t step = plane + 1;
        const uint8_t *source = input + plane * r.width * r.height;
        uint8_t *destination = mapped + plane * pitch * rows;
        const size_t visible = r.height / step;
        for (size_t y = 0; y < (plane ? codedHeight / 2 : rows); ++y) {
            uint8_t *line = destination + y * pitch;
            std::memcpy(line, source + std::min(y, visible - 1) * r.width, r.width);
            if (plane) {
                for (size_t x = r.width; x < pitch; x += 2)
                    std::memcpy(line + x, line + r.width - 2, 2);
            } else std::memset(line + r.width, line[r.width - 1], pitch - r.width);
        }
    }
}
}
