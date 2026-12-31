// SPDX-License-Identifier: GPL-3.0-only
#include <metal_stdlib>
using namespace metal;

struct Parameters {
    uint mask;
    uint seed;
    uint steps;
};

static uint mix_word(uint value) {
    value ^= value >> 16;
    value *= 0x7feb352du;
    value ^= value >> 15;
    value *= 0x846ca68bu;
    return value ^ (value >> 16);
}

kernel void sync_memory_chase(device const uint *input [[buffer(0)]],
                              device uint *out [[buffer(1)]],
                              constant Parameters &p [[buffer(2)]],
                              uint lane [[thread_position_in_grid]]) {
    uint digest = mix_word(lane ^ p.seed);
    uint index = digest & p.mask;
    for (uint step = 0; step < p.steps; ++step) {
        uint word = input[index];
        digest = (digest ^ word) * 16777619u;
        index = word & p.mask;
    }
    out[lane] = digest;
}

struct ReuseParameters {
    uint multiplier;
    uint increment;
    uint lane_salt;
};

kernel void sync_memory_reuse(device const uint *source [[buffer(0)]],
                              device uint *destination [[buffer(1)]],
                              constant ReuseParameters &p [[buffer(2)]],
                              uint lane [[thread_position_in_grid]]) {
    destination[lane] = (destination[lane] + source[lane] * p.multiplier + p.increment)
                        ^ (lane * p.lane_salt);
}
