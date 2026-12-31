// SPDX-License-Identifier: GPL-3.0-only
// Ready test pattern. The red and green channels should equal normalized
// pixel-center coordinates. The host checks every output pixel.
#include <metal_stdlib>
using namespace metal;

struct GridPoint {
    float3 location;
    float3 rgb;
};

struct Projection {
    float4x4 object;
    float4x4 camera;
    float4x4 lens;
};

struct Sample {
    float4 clip [[position]];
    float3 rgb;
};

vertex Sample ready_grid(constant GridPoint *grid [[buffer(0)]],
                         constant Projection &transform [[buffer(1)]],
                         uint index [[vertex_id]]) {
    GridPoint point = grid[index];
    float4 world = transform.object * float4(point.location, 1);
    float4 eye = transform.camera * world;
    return {transform.lens * eye, point.rgb};
}

fragment float4 ready_sample(Sample sample [[stage_in]]) {
    return float4(sample.rgb, 1);
}
