// SPDX-License-Identifier: GPL-3.0-only
#include <metal_stdlib>
using namespace metal;

struct Corner {
    float2 position [[attribute(0)]];
    float2 uv [[attribute(1)]];
};

struct Projected {
    float4 position [[position]];
    float2 uv;
    float4 tint;
};

vertex Projected ready_sample_vertex(Corner point [[stage_in]],
                                     texture2d<float> tint [[texture(0)]],
                                     sampler repeatSampler [[sampler(0)]]) {
    // Requires repeat on S. Clamp would select a different tint.
    float4 value = tint.sample(repeatSampler, float2(1.25, 0.25), level(0));
    return {float4(point.position, 0.5, 1.0), point.uv, value};
}

fragment float4 ready_sample_fragment(Projected point [[stage_in]],
                                       texture2d<float> source [[texture(0)]],
                                       sampler nearest [[sampler(0)]]) {
    return source.sample(nearest, point.uv) * point.tint;
}

kernel void ready_sample_compute(texture2d<float> image [[texture(0)]],
                                 sampler nearest [[sampler(0)]],
                                 device float4 *result [[buffer(0)]],
                                 uint i [[thread_position_in_grid]]) {
    if (i < 4) {
        float2 center = float2(i & 1, i >> 1) * 0.5f + 0.25f;
        result[i] = image.sample(nearest, center, level(0));
    }
}

// A vertex-only pass with side effects. It must not depend on a hidden
// color attachment to run.
vertex void ready_vertex_work(uint vid [[vertex_id]], device uint *out [[buffer(0)]]) {
    out[vid] = (vid + 7u) * 13u;
}

struct ParallelPosition {
    float4 position [[position]];
};

vertex ParallelPosition ready_parallel_vertex(uint vid [[vertex_id]],
                                              constant float2 *points [[buffer(0)]]) {
    return {float4(points[vid], 0, 1)};
}

fragment float4 ready_parallel_color(constant float4 &rgba [[buffer(0)]]) {
    return rgba;
}
