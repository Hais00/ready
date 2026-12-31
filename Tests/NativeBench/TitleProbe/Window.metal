// SPDX-License-Identifier: GPL-3.0-only
#include <metal_stdlib>
#include "Picture.h"
using namespace metal;

vertex float4 title_vertex(uint i [[vertex_id]]) {
    return float4(float2((i << 1) & 2, i & 2) * 2.0f - 1.0f, 0.0f, 1.0f);
}

fragment float4 title_fragment(float4 at [[position]], constant uint &frame [[buffer(0)]]) {
    const uint2 pixel = uint2(at.xy), block = pixel / uint(PictureBlock);
    if (block.y < 2) {
        const bool bit = (frame >> block.x) & 1;
        return float4(float3(bit != (block.y == 1)), 1.0f);
    }
    const float t = float(frame) * 0.05f;
    const float2 p = at.xy / float2(PictureWidth, PictureHeight);
    return float4(0.5f + 0.5f * sin(12.0f * p.x + t), 0.5f + 0.5f * sin(9.0f * p.y - t), p.x * p.y, 1.0f);
}
