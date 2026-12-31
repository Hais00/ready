// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <vulkan/vulkan.h>
#include "../../Backend/tests/video/h264_pcm.h"

typedef struct {
    H264Sps sps;
    H264Pps pps;
    H264PocState order;
    uint32_t previous, pictures;
    int32_t poc;
} ReadyAVCStream;

typedef struct {
    StdVideoH264SequenceParameterSet sequence;
    StdVideoH264PictureParameterSet parameters;
    StdVideoDecodeH264PictureInfo picture;
    uint32_t offsets[64], slices;
    uint8_t references[8], count, refresh;
    size_t start, length;
} ReadyAVCAccess;

#ifdef __cplusplus
extern "C"
#endif
bool ready_web_avc(ReadyAVCStream *, const uint8_t *, size_t, uint32_t width, uint32_t height, ReadyAVCAccess *);
