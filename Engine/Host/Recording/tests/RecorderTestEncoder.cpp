// SPDX-License-Identifier: GPL-3.0-only
// The encoder of the offline tests, never part of Ready: H.264 without compression (I_PCM),
// so the file holds exactly the samples that the conversion wrote. It needs no card.
// READY_RECORDER_TEST_SLOW=MS: each picture takes that long.
#include "ReadyRecordingStream.h"
#include "RecorderEncoder.h"
#include <cstdlib>
#include <cstring>
#include <unistd.h>
extern "C" {
#include "h264_pcm.h"
}

namespace {
class TestEncoder final : public RecorderEncoder {
public:
    TestEncoder(Gpu &g, const RecorderRequest &request) : gpu(g)
    {
        codec = READY_RECORDING_H264;
        name = "I_PCM for tests";
        bitrate = request.bitrate;
        planes = {request.width, request.height, aligned(request.width, 16u), aligned(request.height, 16u), 0, 0, Gpu::forReading};
        planes.pitch = aligned(planes.codedWidth, 256u);
        planes.rows = aligned(planes.codedHeight, 32u);
        sps = {.profile_idc = 77, .constraint_flags = 0x40, .level_idc = 52, .chroma_format_idc = 1, .log2_max_frame_num_minus4 = 12, .poc_type = 2,
               .max_num_ref_frames = 1, .frame_mbs_only = true, .direct_8x8_inference = true, .width_mbs = planes.codedWidth / 16,
               .height_map_units = planes.codedHeight / 16, .frame_cropping = planes.codedWidth != planes.width || planes.codedHeight != planes.height,
               .crop_right = (planes.codedWidth - planes.width) / 2, .crop_bottom = (planes.codedHeight - planes.height) / 2};
        uint8_t rbsp[256];
        add(7, rbsp, h264_write_sps(&sps, rbsp, sizeof(rbsp)));
        add(8, rbsp, h264_write_pps(&pps, rbsp, sizeof(rbsp)));
        if (const char *text = std::getenv("READY_RECORDER_TEST_SLOW")) slow = unsigned(std::atoi(text));
    }
    void attach(const Buffer (&all)[slots]) override { for (unsigned s = 0; s < slots; ++s) pictures[s] = all[s]; }
    void encode(unsigned slot, VkSemaphore written, uint64_t value, bool key, std::vector<uint8_t> &out) override
    {
        gpu.reached(written, value);
        gpu.read(pictures[slot]);
        if (slow) usleep(slow * 1000);
        const uint32_t width = planes.codedWidth, height = planes.codedHeight;
        packed.resize(size_t(width) * height * 3 / 2);
        for (uint32_t y = 0; y < height + height / 2; ++y)
            std::memcpy(&packed[size_t(width) * y], pictures[slot].map + size_t(planes.pitch) * (y < height ? y : planes.rows + y - height), width);
        key = key || before.empty();
        // What did not change is left out, so the file depends on its key pictures.
        changed.assign(sps.width_mbs * sps.height_map_units, 1);
        for (uint32_t mb = 0; !key && mb < changed.size(); ++mb) {
            const uint32_t x = mb % sps.width_mbs * 16, y = mb / sps.width_mbs * 16;
            changed[mb] = 0;
            for (uint32_t row = 0; row < 24 && !changed[mb]; ++row) {
                const size_t at = size_t(width) * (row < 16 ? y + row : height + y / 2 + row - 16) + x;
                changed[mb] = std::memcmp(&packed[at], &before[at], 16) != 0;
            }
        }
        if (key) { number = 0; ++groups; }
        const H264SliceHeader header{.nal_type = key ? 5u : 1u, .ref_idc = 1, .slice_type = key ? 7u : 5u, .frame_num = number++,
                                     .idr_pic_id = groups & 1, .disable_deblocking = 1};
        const size_t had = out.size();
        out.resize(had + packed.size() * 5 / 4 + 65536);
        const size_t size = h264_pcm_slice(&out[had], out.size() - had, &sps, &pps, &header, packed.data(), key ? nullptr : changed.data());
        if (!size) fail("the test encoder wrote nothing");
        out.resize(had + size);
        before.swap(packed);
    }

private:
    Gpu &gpu;
    H264Sps sps{};
    H264Pps pps{.deblocking_filter_control = true};
    Buffer pictures[slots];
    unsigned slow = 0;
    uint32_t number = 0, groups = 0;
    std::vector<uint8_t> packed, before, changed;
    void add(unsigned type, const uint8_t *rbsp, size_t size)
    {
        uint8_t unit[1024];
        const size_t made = h264_nal_wrap(unit, sizeof(unit), 3, type, rbsp, size);
        if (!made) fail("the test encoder has no parameter set");
        parameters.insert(parameters.end(), unit, unit + made);
    }
};
}

std::unique_ptr<RecorderEncoder> openTestEncoder(Gpu &gpu, const RecorderRequest &request, std::string &)
{
    return std::make_unique<TestEncoder>(gpu, request);
}
