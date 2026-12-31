// SPDX-License-Identifier: GPL-3.0-only
#include <metal_stdlib>
using namespace metal;

constant int variant [[function_constant(0)]];
constant bool withBias = variant == 3;
constant uint addend [[function_constant(1)]];
constant uint scale [[function_constant(2)]];
constant bool invert [[function_constant(3)]];
constant float factor [[function_constant(4)]];

kernel void ready_variant(device int *result [[buffer(0)]],
                          constant int &bias [[buffer(1), function_constant(withBias)]],
                          uint lane [[thread_position_in_grid]]) {
    int value = int(lane) * (variant + 1);
    if (withBias) value += bias;
    result[lane] = value;
}

kernel void ready_mix(device int *result [[buffer(0)]], uint lane [[thread_position_in_grid]]) {
    int value = int(float((lane + addend) * scale) * factor);
    result[lane] = variant + (invert ? -value : value);
}

kernel void ready_independent(device int *result [[buffer(0)]], uint lane [[thread_position_in_grid]]) {
    result[lane] = 17 + int(lane);
}
