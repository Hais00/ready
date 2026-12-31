// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyRecordingStream.h"
#include "RecorderEncoder.h"
#include <algorithm>
#include <cmath>

uint32_t automaticBitrate(const RecorderRequest &request, uint32_t codec)
{
    const double samples = double(request.width) * request.height * std::min(request.rate(), 120.0);
    const double bits = samples * (codec == READY_RECORDING_H264 ? 0.1 : 0.065);
    return uint32_t(std::clamp(bits, 4e6, 150e6));
}

unsigned h264Level(uint32_t width, uint32_t height, double rate, uint32_t peak)
{
    // Table A-1: macroblocks a second, macroblocks a picture, kbit/s of the High profile.
    static const struct { unsigned level; double speed; uint32_t size, bits; } table[] = {
        {30, 40500, 1620, 12500}, {31, 108000, 3600, 17500}, {32, 216000, 5120, 25000}, {40, 245760, 8192, 25000},
        {41, 245760, 8192, 62500}, {42, 522240, 8704, 62500}, {50, 589824, 22080, 168750}, {51, 983040, 36864, 300000},
        {52, 2073600, 36864, 300000}, {60, 4177920, 139264, 300000}, {61, 8355840, 139264, 600000}};
    const uint32_t size = (width + 15) / 16 * ((height + 15) / 16);
    for (const auto &row : table) if (size <= row.size && size * rate <= row.speed * 1.001 && peak <= row.bits * 1000u) return row.level;
    return 62;
}

unsigned hevcLevel(uint32_t width, uint32_t height, double rate, uint32_t peak)
{
    // Tables A.8 and A.9: samples a picture, samples a second, kbit/s of the main tier.
    static const struct { unsigned level; double size, speed; uint32_t bits; } table[] = {
        {90, 552960, 16588800, 6000}, {93, 983040, 33177600, 10000}, {120, 2228224, 66846720, 12000}, {123, 2228224, 133693440, 20000},
        {150, 8912896, 267386880, 25000}, {153, 8912896, 534773760, 40000}, {156, 8912896, 1069547520, 60000},
        {180, 35651584, 1069547520, 60000}, {183, 35651584, 2139095040, 120000}};
    const double size = double(width) * height;
    for (const auto &row : table) if (size <= row.size && size * rate <= row.speed * 1.001 && peak <= row.bits * 1000u) return row.level;
    return 186;
}

void withinLimit(uint32_t &width, uint32_t &height, uint32_t maxWidth, uint32_t maxHeight)
{
    if (width > maxWidth || height > maxHeight) {
        const double ratio = std::min(double(maxWidth) / width, double(maxHeight) / height);
        width = uint32_t(std::floor(width * ratio + 1e-6));
        height = uint32_t(std::floor(height * ratio + 1e-6));
    }
    width &= ~1u;
    height &= ~1u;
}
