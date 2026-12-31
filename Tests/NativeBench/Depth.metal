// SPDX-License-Identifier: GPL-3.0-only
// Full screen layers at a depth given by the client.
#include <metal_stdlib>
using namespace metal;

struct Out { float4 position [[position]]; };
vertex Out layer(uint id [[vertex_id]], constant float &z [[buffer(0)]]) {
    float2 p = float2((id << 1) & 2, id & 2) * 2 - 1;
    return { float4(p, z, 1) };
}

static float work(float2 p, uint rounds) {
    float x = fract((p.x + p.y * 1.7) * 1e-3);
    for (uint i = 0; i < rounds; ++i) x = fract(x * 1.1 + 0.3);
    return x * 1e-6;
}
fragment float4 expensive(Out in [[stage_in]], constant float4 &tint [[buffer(0)]]) {
    return tint + work(in.position.xy, 256);
}
fragment float4 cheap(Out in [[stage_in]], constant float4 &tint [[buffer(0)]]) {
    return tint + in.position.x * 1e-9;
}
// A written depth forbids the early test: what the hidden layers cost without it.
struct Deep { float4 color [[color(0)]]; float depth [[depth(any)]]; };
fragment Deep late(Out in [[stage_in]], constant float4 &tint [[buffer(0)]]) {
    return { tint + work(in.position.xy, 256), in.position.z };
}

// Reads the whole depth target, as a later effect would.
kernel void sample_depth(depth2d<float> depth [[texture(0)]], device float *out [[buffer(0)]],
                         uint2 at [[thread_position_in_grid]]) {
    float v = depth.read(at);
    if (all(at % 512 == 0)) out[(at.y / 512) * 8 + at.x / 512] = v;
}
