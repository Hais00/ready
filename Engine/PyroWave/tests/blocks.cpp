// SPDX-License-Identifier: GPL-3.0-only
// CPU-only. Exercise the same metadata and payload checks used before Metal.
#include "ReadyPyrowaveBlocks.hpp"
#include <cassert>
#include <cstdio>
#include <vector>
#ifdef NDEBUG
#error Enable assertions
#endif

int main()
{
    using namespace ReadyPyrowaveBlocks;
    assert(count(1920, 1080, 420) == 3261);
    assert(count(1920, 1080, 444) == 6321);
    assert(!count(1921, 1080, 420) && !count(1920, 1081, 420));
    assert(!count(8192, 4321, 444) && !count(1920, 1080, 422) && !count(0, 0, 420));

    // Reversed physical order. The second header straddles the 16 KiB
    // boundary. A skipped third block has no usable offset.
    constexpr uint32_t first = 4095, second = 3;
    std::vector<uint32_t> raw(first + second, 0), payload(raw.size(), UINT32_MAX);
    raw[0] = (2u << 28) | (first << 16);
    raw[1] = 1u << 8;
    raw[first] = (2u << 28) | (second << 16);
    uint32_t meta[] = {first, second, 0, first, UINT32_MAX, 0}, offsets[3]{};
    size_t n = 0;
    auto valid = [&]() {
        return measure(3, meta, sizeof(meta), raw.size() * 4, n) &&
               copy(payload.data(), raw.data(), n, meta, 3, offsets);
    };
    assert(valid() && payload == raw && n == raw.size() * 4);
    assert(offsets[0] == first && offsets[1] == 0 && offsets[2] == UINT32_MAX);
    assert(!measure(2, meta, sizeof(meta), raw.size() * 4, n));
    assert(!measure(3, meta, sizeof(meta), raw.size() * 4 - 4, n));
    assert(!measure(3, meta, sizeof(meta), maxBytes + 4, n));
    assert(!measure(3, meta, sizeof(meta), 1, n));
    for (uint32_t bad : {0u, first - 1, first + 1, UINT32_MAX}) {
        meta[0] = bad;
        assert(!valid());
    }
    meta[0] = first;
    for (uint32_t bad : {1u, second - 1, 4096u, UINT32_MAX}) {
        meta[1] = bad;
        assert(!valid());
    }
    meta[1] = second;
    for (auto off : {0u, first}) {
        for (uint32_t flip : {1u << 31, 1u << 28, 1u << 16}) {
            raw[off] ^= flip;
            assert(!valid());
            raw[off] ^= flip;
        }
        for (uint32_t flip : {1u << 8, 3u << 8, 1u << 31}) {
            raw[off + 1] ^= flip;
            assert(!valid());
            raw[off + 1] ^= flip;
        }
    }
    assert(valid());
    meta[1] = meta[3] = 0;
    assert(valid() && n == 0);
    for (auto offset : offsets)
        assert(offset == UINT32_MAX);
    puts("PASS PyroWave metadata, permutations, split headers, empty and invalid blocks");
}
