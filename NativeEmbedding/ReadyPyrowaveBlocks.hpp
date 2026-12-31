// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// The local Vulkan packing pass allocates disjoint, contiguous runs of
// words with atomicAdd. Their physical order is unrelated to block order.
// Preserve that layout for Metal, whose dequantizer already takes offsets.
// See PyroWave a32b05e0, block_packing.comp and metal/pyrowave_bitstream.hpp.
namespace ReadyPyrowaveBlocks
{
constexpr size_t maxBytes = 16u * 1024u * 1024u - 8;
inline uint32_t word(const void *p, size_t index)
{
    uint32_t v;
    std::memcpy(&v, static_cast<const uint8_t *>(p) + index * 4, sizeof(v));
    return v;
}

inline size_t count(unsigned width, unsigned height, unsigned chroma)
{
    if (width < 128 || height < 128 || width > 8192 || height > 8192 || width * height > 8192u * 4320u ||
        (chroma != 420 && chroma != 444) || (chroma == 420 && ((width | height) & 1u)))
        return 0;
    width = (width + 31) & ~31u;
    height = (height + 31) & ~31u;
    size_t blocks = 0;
    for (unsigned level = 0; level < 5; ++level) {
        const unsigned planes = level == 0 && chroma == 420 ? 1 : 3;
        const unsigned bands = level == 4 ? 4 : 3;
        width >>= 1;
        height >>= 1;
        blocks += ((width + 31) / 32) * ((height + 31) / 32) * planes * bands;
    }
    return blocks;
}

// Validate the ranges before reading or copying payload data. Empty
// entries carry no offset. Even a damaged size must not grow an allocation.
inline bool measure(size_t blocks, const void *meta, size_t metaBytes, size_t rawBytes, size_t &bytes)
{
    if (!blocks || !meta || blocks > maxBytes / 8 || metaBytes != blocks * 8 || rawBytes > maxBytes || (rawBytes & 3))
        return false;
    size_t words = 0;
    const size_t limit = rawBytes / 4;
    for (size_t block = 0; block < blocks; ++block) {
        const uint32_t n = word(meta, 2 * block + 1);
        if (!n) continue;
        if (n < 2 || n > 4095 || n > limit - words || word(meta, 2 * block) > limit - n) return false;
        words += n;
    }
    bytes = words * 4;
    return true;
}

// Copy in cache-sized pieces and check each physical block against its
// metadata while its header is hot. No second pass over a cold multi-MiB
// buffer. A header can straddle two pieces. A repeated block cannot have
// two matching offsets, so all declared ranges must form a dense prefix.
inline bool copy(void *data, const void *input, size_t bytes, const void *meta, size_t blocks, uint32_t *offsets)
{
    if (!data || !input || !meta || !offsets || !blocks || bytes > maxBytes || (bytes & 3)) return false;
    std::memset(offsets, 0xff, blocks * sizeof(*offsets));
    uint32_t sequence = 0;
    size_t at = 0;
    constexpr size_t step = 16384;
    for (size_t base = 0; base < bytes; base += step) {
        const size_t end = base + step < bytes ? base + step : bytes;
        std::memcpy(static_cast<uint8_t *>(data) + base, static_cast<const uint8_t *>(input) + base, end - base);
        while (at + 1 < end / 4) {
            const uint32_t h = word(data, at);
            const uint32_t block = word(data, at + 1) >> 8;
            const uint32_t n = (h >> 16) & 4095u;
            if (!at) sequence = h >> 28;
            if (sequence >= 8 || (h >> 28) != sequence || block >= blocks || n < 2 || n > bytes / 4 - at ||
                word(meta, 2 * block) != at || word(meta, 2 * block + 1) != n)
                return false;
            offsets[block] = static_cast<uint32_t>(at);
            at += n;
        }
    }
    return at == bytes / 4;
}
} // namespace ReadyPyrowaveBlocks
