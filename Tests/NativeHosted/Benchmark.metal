// SPDX-License-Identifier: GPL-3.0-only
#include <metal_stdlib>
#include "Benchmark.h"
using namespace metal;

struct Raster { float4 position [[position]]; };

vertex Raster ready_bench_triangle(uint index [[vertex_id]]) {
  const float2 positions[] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};
  return {float4(positions[index], 0, 1)};
}

fragment float4 ready_bench_pattern(Raster v [[stage_in]], constant float4 &state [[buffer(0)]]) {
  float2 point = v.position.xy;
  float checker = benchChecker(point.x, point.y, state.x);
  return float4(benchRed(point.x, checker, state.y),
                benchGreen(point.y, checker, state.y),
                benchBlue(point.x, point.y, checker), 255.f) / 255.f;
}
