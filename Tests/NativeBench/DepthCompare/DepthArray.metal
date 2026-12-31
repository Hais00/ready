// SPDX-License-Identifier: GPL-3.0-only
#include <metal_stdlib>
using namespace metal;
struct Clip { float4 position [[position]]; };
vertex Clip full_triangle(uint i [[vertex_id]]) {
    constexpr float2 corners[] = {float2(-1,-1),float2(3,-1),float2(-1,3)};
    return {float4(corners[i], 0, 1)};
}
struct Depth { float value [[depth(any)]]; };
fragment Depth populate(Clip in [[stage_in]], constant uint &phase [[buffer(0)]]) {
    uint2 xy = uint2(in.position.xy);
    return {float((xy.x + 3u*xy.y + phase) % 16u) / 16.0f};
}

kernel void probe(depth2d_array<float> t [[texture(0)]], sampler s [[sampler(0)]],
                  device float *out [[buffer(0)]], uint3 id [[thread_position_in_grid]]) {
    uint mip = id.z % 2, layer = (id.z / 2) % 3;
    float reference = float(id.z / 6) / 8.0f;
    float2 pos = (float2(id.xy) + 0.5f) * (1.0f/16.0f);
    out[id.x + id.y*16 + id.z*256] = t.sample_compare(s,pos,layer,reference,level(float(mip)));
}

fragment float implicit_compare(Clip in [[stage_in]], depth2d_array<float> t [[texture(0)]],
                                sampler s [[sampler(0)]]) {
    float2 pos = (in.position.xy + float2(0.25f,0.125f)) * (1.0f/16.0f);
    uint layer = uint(in.position.y)%3u;
    return t.sample_compare(s,pos,layer,0.4375f);
}
