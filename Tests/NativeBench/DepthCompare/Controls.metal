// SPDX-License-Identifier: GPL-3.0-only
#include <metal_stdlib>
using namespace metal;
struct Clip { float4 position [[position]]; };
vertex Clip full_triangle(uint i [[vertex_id]]) {
    constexpr float2 corners[] = {float2(-1,-1),float2(3,-1),float2(-1,3)};
    return {float4(corners[i], 0, 1)};
}
fragment float plain(Clip v [[stage_in]], depth2d_array<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return t.sample(s,v.position.xy * 0.125f,1);
}
fragment float single(Clip v [[stage_in]], depth2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return t.sample_compare(s,v.position.xy * 0.125f,0.5f);
}
fragment float gathered(Clip v [[stage_in]], depth2d_array<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return t.gather_compare(s,v.position.xy * 0.125f,1,0.5f).x;
}
fragment float gradient(Clip v [[stage_in]], depth2d_array<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float2 uv = v.position.xy * 0.125f;
    return t.sample_compare(s,uv,1,0.5f,gradient2d(dfdx(uv),dfdy(uv)));
}
