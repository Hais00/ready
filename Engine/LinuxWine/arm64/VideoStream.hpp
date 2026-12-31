// SPDX-License-Identifier: GPL-3.0-only
// VP9 and AV1 frame headers, as far as a hardware decoder needs them.
// VP9: Bitstream & Decoding Process Specification 0.7, 6.2 and 7.2.
// AV1: Bitstream & Decoding Process Specification with Errata 1, 5.3 to 5.11.
#pragma once
#include <vulkan/vulkan.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ready_video {
using Bytes = std::span<const uint8_t>;

struct Frame {
    Bytes data;          // the part of the buffer that belongs to this frame
    bool key = false, intra = false, shown = false;
    uint32_t width = 0, height = 0; // of the picture that comes out
    uint32_t depth = 8;
    bool fullRange = false, monochrome = false;
    uint8_t refresh = 0; // the slots this frame replaces
};

struct VP9Frame : Frame {
    StdVideoDecodeVP9PictureInfo info{};
    StdVideoVP9ColorConfig color{};
    StdVideoVP9LoopFilter filter{};
    StdVideoVP9Segmentation segments{};
    std::array<uint8_t, 3> references{}; // slots of LAST, GOLDEN and ALTREF
    uint32_t compressed = 0, tiles = 0;  // offsets in data
    uint32_t renderWidth = 0, renderHeight = 0; // the part to show, if it differs
};

struct AV1Frame : Frame {
    StdVideoDecodeAV1PictureInfo info{};
    StdVideoAV1TileInfo tileInfo{};
    StdVideoAV1Quantization quantization{};
    StdVideoAV1Segmentation segments{};
    StdVideoAV1LoopFilter filter{};
    StdVideoAV1CDEF cdef{};
    StdVideoAV1LoopRestoration restoration{};
    StdVideoAV1GlobalMotion motion{};
    StdVideoAV1FilmGrain grain{};
    std::array<uint8_t, 7> references{};
    std::array<uint16_t, 65> columns{}, rows{};
    std::array<uint16_t, 64> widths{}, heights{};
    std::vector<uint32_t> offsets, sizes; // tiles, in data
    uint32_t header = 0;                  // offset of the frame header in data
    bool sequenceChanged = false;
    uint8_t signBias = 0;                 // names whose picture comes later, bit i for name i
    bool showable = false;                // a hidden frame that show_existing_frame may show
    Bytes sequence;                       // the last sequence header OBU, with its own header
};

// Both parsers keep the state that one frame leaves for the next. A frame
// that does not parse changes nothing.
class VP9Stream {
public:
    bool parse(Bytes data, VP9Frame &out);

private:
    struct Size { uint32_t width = 0, height = 0; };
    struct State {
        std::array<Size, 8> slots;
        StdVideoVP9LoopFilter filter{};
        StdVideoVP9Segmentation segments{};
        Size last;
        uint32_t depth = 8;
        bool shown = false, intraOnly = false, any = false, range = false;
        StdVideoVP9ColorConfig color{};
    } state;
    bool header(State &s, VP9Frame &out);
};

class AV1Stream {
public:
    struct Part { size_t tile; int repeat; };
    static bool split(Bytes, std::vector<Part> &);
    // A buffer may hold a whole temporal unit. `tile` lies inside the wanted
    // frame, so an earlier frame in the same buffer is not read again.
    bool parse(Bytes buffer, size_t tile, AV1Frame &out);
    const StdVideoAV1SequenceHeader &sequence() const { return state.header; }
    const StdVideoAV1ColorConfig &color() const { return state.color; }
    // The four fixed bytes of AV1CodecConfigurationRecord (av1C).
    std::array<uint8_t, 4> configuration() const { return state.record; }
    struct Reference {
        bool valid = false, showable = false;
        uint32_t id = 0, upscaled = 0, width = 0, height = 0, renderWidth = 0, renderHeight = 0;
        uint8_t type = 0, hint = 0, signBias = 0;
        bool endUpdateDisabled = false, segmentation = false;
        std::array<uint8_t, 8> hints{};
        StdVideoAV1GlobalMotion motion{};
        StdVideoAV1LoopFilter filter{};
        StdVideoAV1Segmentation segments{};
        StdVideoAV1FilmGrain grain{};
        bool applyGrain = false;
    };
    // Whether every frame carries the time at which it appears.
    bool timed() const { return state.decoderModelInfo && !state.equalPictures; }
    // As they were before the last parsed frame, which is what it refers to.
    const std::array<Reference, 8> &references() const { return before; }

private:
    struct State {
        StdVideoAV1SequenceHeader header{};
        StdVideoAV1ColorConfig color{};
        StdVideoAV1TimingInfo timing{};
        std::vector<uint8_t> sequence;
        std::array<uint8_t, 4> record{};
        std::array<Reference, 8> slots;
        unsigned operatingPoints = 1;
        std::array<uint16_t, 32> idc{};
        std::array<bool, 32> decoderModel{};
        bool decoderModelInfo = false, equalPictures = false;
        uint8_t removalDelayBits = 0, removalTimeBits = 0, presentationBits = 0;
        bool sequenceValid = false;
    } state;
    std::array<Reference, 8> before;
    bool readSequence(State &s, Bytes payload);
    bool readFrame(State &s, Bytes payload, AV1Frame &out, size_t &bits, unsigned temporal, unsigned spatial);
};
}
