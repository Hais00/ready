// SPDX-License-Identifier: GPL-3.0-only
#include <metal_stdlib>
using namespace metal;

struct Indirect {
    device const uint *terms [[id(0)]];
    texture2d<float> colors [[id(1)]];
    sampler pick [[id(2)]];
};

kernel void ready_heap(constant Indirect &table [[buffer(0)]], device uint *out [[buffer(1)]],
                       uint i [[thread_position_in_grid]]) {
    float x = (float(i) + 0.5f) / 64.0f;
    float v = table.colors.sample(table.pick, float2(x, 0.5f), level(0)).r;
    out[i] = table.terms[i] ^ uint(round(v * 255.0f));
}

// One changed page at a time, including the tail of a second window.
// The source word is written by the CPU immediately before each dispatch.
kernel void ready_heap_pages(device uint *words [[buffer(0)]],
                             constant uint2 &param [[buffer(1)]],
                             uint i [[thread_position_in_grid]]) {
    if (!i) words[param.x] = words[3] ^ param.y;
}
