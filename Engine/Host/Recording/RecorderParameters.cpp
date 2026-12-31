// SPDX-License-Identifier: GPL-3.0-only
// The size that a decoder reads in a card's own SPS. The driver may change what the recorder
// asked for, and the file must have pictures of the size it announces.
#include "ReadyRecordingStream.h"
#include "RecorderEncoder.h"

namespace {
class Bits {
public:
    Bits(const uint8_t *from, const uint8_t *to) // of a NAL unit, without its header
    {
        for (int zeros = 0; from < to; ++from) {
            if (zeros >= 2 && *from == 3) { zeros = 0; continue; } // emulation prevention
            zeros = *from ? 0 : zeros + 1;
            bytes.push_back(*from);
        }
    }
    bool good() const { return at <= bytes.size() * 8; }
    uint32_t read(unsigned count)
    {
        uint32_t value = 0;
        for (; count; --count, ++at) value = value << 1 | (at < bytes.size() * 8 ? bytes[at / 8] >> (7 - at % 8) & 1 : 0);
        return value;
    }
    void skip(unsigned count) { at += count; }
    uint32_t number() // ue(v), se(v)
    {
        unsigned zeros = 0;
        while (good() && !read(1)) if (++zeros == 32) { at = SIZE_MAX / 2; return 0; }
        return (1u << zeros) - 1 + read(zeros);
    }

private:
    std::vector<uint8_t> bytes;
    size_t at = 0;
};

bool h264(Bits b, uint32_t &width, uint32_t &height)
{
    const uint32_t profile = b.read(8);
    b.skip(16);
    b.number();
    uint32_t chroma = 1;
    for (const uint32_t high : {100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135}) {
        if (profile != high) continue;
        chroma = b.number();
        if (chroma == 3) b.skip(1);
        b.number(); b.number();
        b.skip(1);
        if (b.read(1)) return false; // scaling lists: nobody asked for them
    }
    b.number();
    const uint32_t order = b.number();
    if (order == 0) b.number();
    if (order == 1) {
        b.skip(1);
        b.number(); b.number();
        for (uint32_t n = b.number(); n && b.good(); --n) b.number();
    }
    b.number();
    b.skip(1);
    width = (b.number() + 1) * 16;
    height = (b.number() + 1) * 16;
    if (!b.read(1)) return false; // fields
    b.skip(1);
    if (b.read(1)) {
        const uint32_t left = b.number(), right = b.number(), top = b.number(), bottom = b.number();
        width -= 2 * (left + right);
        height -= 2 * (top + bottom);
    }
    return b.good() && chroma == 1;
}

bool hevc(Bits b, uint32_t &width, uint32_t &height)
{
    b.skip(8 + 4);
    const uint32_t layers = b.read(3);
    b.skip(1 + 88 + 8);
    if (layers) return false;
    b.number();
    const uint32_t chroma = b.number();
    width = b.number();
    height = b.number();
    if (b.read(1)) {
        const uint32_t left = b.number(), right = b.number(), top = b.number(), bottom = b.number();
        width -= 2 * (left + right);
        height -= 2 * (top + bottom);
    }
    return b.good() && chroma == 1;
}
}

bool describedSize(uint32_t codec, const std::vector<uint8_t> &sets, uint32_t &width, uint32_t &height)
{
    const uint8_t *const end = sets.data() + sets.size();
    for (const uint8_t *p = sets.data(); p + 5 < end; ++p) {
        if (p[0] || p[1] || p[2] != 1) continue;
        const uint8_t *unit = p + 3, *next = unit;
        while (next < end && !(next + 2 < end && !next[0] && !next[1] && next[2] <= 1)) ++next;
        if (codec == READY_RECORDING_H264 && (*unit & 31) == 7) return h264({unit + 1, next}, width, height);
        if (codec == READY_RECORDING_HEVC && (*unit >> 1 & 63) == 33) return hevc({unit + 1, next}, width, height);
    }
    return false;
}
