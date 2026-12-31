// SPDX-License-Identifier: GPL-3.0-only
#include <metal_stdlib>
using namespace metal;

struct Member { device const uint *words; };
struct Image { texture2d<uint> texture; };

// Reads every member through its exported address, then every exported image.
// Nothing here is bound: the declared heaps are what reaches them.
kernel void pins_read(constant Member *members [[buffer(0)]], constant Image *images [[buffer(1)]],
                      device uint *out [[buffer(2)]], constant uint2 &count [[buffer(3)]],
                      device const uint *bound [[buffer(4)]], uint i [[thread_position_in_grid]]) {
    out[i] = i < count.x ? members[i].words[0] : images[i - count.x].texture.read(uint2(0)).x;
    if (i == 0) out[count.x + count.y] = bound[0];
}
