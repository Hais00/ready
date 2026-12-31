// SPDX-License-Identifier: GPL-3.0-only
// What turns NV12 pictures of one size into H.264 or HEVC. One implementation for each way
// into a card's encoder; the recorder asks for one at run time.
#pragma once
#include "RecorderDevice.h"
#include <algorithm>
#include <functional>
#include <memory>

struct RecorderRequest {
    uint32_t codec = 0;          // READY_RECORDING_*, 0 for any
    uint32_t width = 0, height = 0;
    uint32_t bitrate = 0;        // 0: a sensible one for the size
    uint64_t interval = 0;       // the shortest time between two pictures, ns; 0: every one
    double refresh = 0;          // of the monitor, 0 when unknown
    uint64_t group = 2000000000; // a key picture at least this often
    double rate() const // pictures a second, at most
    {
        const double most = refresh > 0 ? refresh : 60;
        return interval ? std::min(1e9 / double(interval), most) : most;
    }
};

// Where the recorder puts a picture for the encoder: luma, then interleaved chroma.
struct RecorderPlanes {
    uint32_t width = 0, height = 0;           // of the file
    uint32_t codedWidth = 0, codedHeight = 0; // padded with the last column and row
    uint32_t pitch = 0, rows = 0;             // bytes of a line, lines before the chroma
    Gpu::Place place = Gpu::onCard;
    VkDeviceSize bytes() const { return VkDeviceSize(pitch) * (rows + codedHeight / 2); }
};

class RecorderEncoder {
public:
    static constexpr unsigned slots = 4;
    uint32_t codec = 0, bitrate = 0;
    std::string name;
    std::vector<uint8_t> parameters; // SPS, PPS (and VPS), Annex B
    RecorderPlanes planes;

    virtual ~RecorderEncoder() = default;
    // Once, before the first picture: the buffers the pictures will be in.
    virtual void attach(const Buffer (&pictures)[slots]) { (void)pictures; }
    // The end of the commands that wrote `slot`, on the compute queue.
    virtual void prepare(VkCommandBuffer commands, unsigned slot) { (void)commands; (void)slot; }
    // One picture. The card has written it once `written` reaches `value`. Appends an access
    // unit in Annex B. The slot is free when this returns.
    virtual void encode(unsigned slot, VkSemaphore written, uint64_t value, bool key, std::vector<uint8_t> &out) = 0;
};

// NULL when this way does not exist here, with the reason. A failure of a way that does
// exist throws.
using RecorderOpen = std::unique_ptr<RecorderEncoder> (*)(Gpu &, const RecorderRequest &, std::string &why);
std::unique_ptr<RecorderEncoder> openVulkanEncoder(Gpu &, const RecorderRequest &, std::string &why); // NVIDIA; AMD from VCN on
std::unique_ptr<RecorderEncoder> openVaEncoder(Gpu &, const RecorderRequest &, std::string &why);     // AMD's VCE
#ifdef READY_RECORDER_TEST
std::unique_ptr<RecorderEncoder> openTestEncoder(Gpu &, const RecorderRequest &, std::string &why);   // lossless, no card
#endif

// The size of the pictures, after cropping, in the SPS of these parameter sets.
bool describedSize(uint32_t codec, const std::vector<uint8_t> &sets, uint32_t &width, uint32_t &height);
// About a tenth of a bit for each sample at the highest rate, less for HEVC.
uint32_t automaticBitrate(const RecorderRequest &, uint32_t codec);
// The lowest level that holds this size, rate and number of bits: a level_idc of H.264, the
// general_level_idc of HEVC (30 times the level).
unsigned h264Level(uint32_t width, uint32_t height, double rate, uint32_t peak);
unsigned hevcLevel(uint32_t width, uint32_t height, double rate, uint32_t peak);
// `width` x `height` no larger than the encoder takes, with the same shape and even.
void withinLimit(uint32_t &width, uint32_t &height, uint32_t maxWidth, uint32_t maxHeight);
