// SPDX-License-Identifier: GPL-3.0-only
#include <metal_stdlib>
using namespace metal;
kernel void ready_transform(device uint *words [[buffer(0)]], uint index [[thread_position_in_grid]]) {
    words[index] = (words[index] * 11u + index) ^ 0x254A8713u;
}

struct ReadyVertex { float4 position [[position]]; };
vertex ReadyVertex ready_quad(uint i [[vertex_id]]) {
    const float2 positions[] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};
    return { float4(positions[i], 0, 1) };
}
fragment float4 ready_gradient(ReadyVertex v [[stage_in]], constant float4 &color [[buffer(0)]]) {
    return v.position.x < 32.0 ? color : color.bgra;
}
