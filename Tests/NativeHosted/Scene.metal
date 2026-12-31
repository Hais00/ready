// SPDX-License-Identifier: GPL-3.0-only
#include <metal_stdlib>
using namespace metal;

constant int scene [[function_constant(0)]];

kernel void ready_scene(device int *result [[buffer(0)]]) {
  result[0] = is_function_constant_defined(scene) ? scene : -1;
}
