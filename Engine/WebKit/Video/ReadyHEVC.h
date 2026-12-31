// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "../../LinuxWine/arm64/Video.hpp"

namespace web_video {
// One temporal layer, no reordering. The parameter structures own their
// referenced data and stay at fixed addresses for the entire helper.
class HEVCStream {
    StdVideoH265VideoParameterSet vps{};
    StdVideoH265SequenceParameterSet sps{};
    StdVideoH265PictureParameterSet pps{};
    StdVideoH265ProfileTierLevel videoTier{}, sequenceTier{};
    StdVideoH265DecPicBufMgr videoDPB{}, sequenceDPB{};
    StdVideoH265SequenceParameterSetVui vui{};
    int32_t previous = -1;
    unsigned retained = 0;
public:
    bool parse(ready_video::Bytes, unsigned width, unsigned height, ready_video::HEVCFrame &);
};
}
