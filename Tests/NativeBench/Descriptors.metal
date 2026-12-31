// SPDX-License-Identifier: GPL-3.0-only
// The shaders of Descriptors.m: every way a kernel or a draw reaches a descriptor.
#include <metal_stdlib>
using namespace metal;

struct Read { texture2d<float> t; };
kernel void read_ids(constant Read *table [[buffer(0)]], device uint4 *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    out[i] = uint4(table[i].t.read(uint2(0)) * 255.f + .5f);
}

struct Samplers { array<sampler, 4> s; texture2d<float> t; };
kernel void sample_ids(constant Samplers &a [[buffer(0)]], device uint *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    out[i] = uint(a.t.sample(a.s[i % 4], float2(i < 4 ? .4f : 1.2f, .5f), level(0)).x * 255.f + .5f);
}
kernel void sample_slots(texture2d<float> t [[texture(0)]], sampler s0 [[sampler(0)]], sampler s1 [[sampler(1)]],
                         sampler s2 [[sampler(2)]], sampler s3 [[sampler(3)]], device uint *out [[buffer(1)]],
                         uint i [[thread_position_in_grid]]) {
    const float2 u = float2(i < 4 ? .4f : 1.2f, .5f);
    float x;
    switch (i % 4) {
    case 0: x = t.sample(s0, u, level(0)).x; break;
    case 1: x = t.sample(s1, u, level(0)).x; break;
    case 2: x = t.sample(s2, u, level(0)).x; break;
    default: x = t.sample(s3, u, level(0)).x; break;
    }
    out[i] = uint(x * 255.f + .5f);
}

struct Write { texture2d<float, access::write> t; };
static float4 stored(uint i, uint salt) {
    return float4((i + salt) & 255, (i * 3 + salt) & 255, salt & 255, 255) / 255.f;
}
kernel void write_ids(constant Write *table [[buffer(0)]], constant uint &salt [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    table[i].t.write(stored(i, salt), uint2(0));
}
kernel void write_slots(array<texture2d<float, access::write>, 8> t [[texture(0)]], constant uint &salt [[buffer(1)]],
                        uint i [[thread_position_in_grid]]) {
    t[i].write(stored(i, salt), uint2(0));
}

struct Texels {
    texture_buffer<uint, access::read> from;
    texture_buffer<uint, access::write> to;
};
kernel void texel_ids(constant Texels *table [[buffer(0)]], device uint *out [[buffer(1)]], uint2 i [[thread_position_in_grid]]) {
    const uint v = table[i.y].from.read(i.x).x;
    out[i.y * 64 + i.x] = v;
    table[i.y].to.write(uint4(v ^ 0x5a5a5a5au), i.x);
}

// Kernels of 1, 7, 16 and 31 buffers: slot 0 takes what each other slot holds at the index word 63
// of the output names.
#define IN(n) device const uint *b##n [[buffer(n)]]
#define TAKE(n) o[n] = b##n[at];
#define IN6 IN(1), IN(2), IN(3), IN(4), IN(5), IN(6)
#define TAKE6 TAKE(1) TAKE(2) TAKE(3) TAKE(4) TAKE(5) TAKE(6)
#define IN15 IN6, IN(7), IN(8), IN(9), IN(10), IN(11), IN(12), IN(13), IN(14), IN(15)
#define TAKE15 TAKE6 TAKE(7) TAKE(8) TAKE(9) TAKE(10) TAKE(11) TAKE(12) TAKE(13) TAKE(14) TAKE(15)
#define IN30 IN15, IN(16), IN(17), IN(18), IN(19), IN(20), IN(21), IN(22), IN(23), IN(24), IN(25), IN(26), IN(27), IN(28), IN(29), IN(30)
#define TAKE30 TAKE15 TAKE(16) TAKE(17) TAKE(18) TAKE(19) TAKE(20) TAKE(21) TAKE(22) TAKE(23) TAKE(24) TAKE(25) TAKE(26) TAKE(27) TAKE(28) TAKE(29) TAKE(30)
kernel void bound1(device uint *o [[buffer(0)]]) { o[0] = o[63] * 3 + 1; }
kernel void bound7(device uint *o [[buffer(0)]], IN6) { const uint at = o[63]; TAKE6 o[0] = 7; }
kernel void bound16(device uint *o [[buffer(0)]], IN15) { const uint at = o[63]; TAKE15 o[0] = 16; }
kernel void bound31(device uint *o [[buffer(0)]], IN30) { const uint at = o[63]; TAKE30 o[0] = 31; }

// Textures by ID beside bound buffers: both sets of one dispatch.
kernel void mixed(device uint *o [[buffer(0)]], device const uint *b1 [[buffer(1)]], constant Read *table [[buffer(2)]],
                  uint i [[thread_position_in_grid]]) {
    o[i] = b1[i] + uint(table[i].t.read(uint2(0)).x * 255.f + .5f);
}

struct Cell { float4 p [[position]]; uint n [[flat]]; };
// A cell of 8 x 8 pixels of a 64 x 64 target for each instance.
vertex Cell cell_vertex(uint v [[vertex_id]], uint n [[instance_id]]) {
    const float2 c = float2(v == 1 || v == 4 || v == 5, v == 2 || v == 3 || v == 5);
    const float2 p = (float2(n % 8, n / 8 % 8) + c) * 8.f;
    return {float4(p.x / 32.f - 1.f, 1.f - p.y / 32.f, 0, 1), n};
}
fragment float4 cell_slots(array<texture2d<float>, 8> t [[texture(0)]], sampler s [[sampler(0)]],
                           constant uint &pick [[buffer(0)]]) {
    switch (pick) {
    case 0: return t[0].sample(s, float2(.5f), level(0));
    case 1: return t[1].sample(s, float2(.5f), level(0));
    case 2: return t[2].sample(s, float2(.5f), level(0));
    case 3: return t[3].sample(s, float2(.5f), level(0));
    case 4: return t[4].sample(s, float2(.5f), level(0));
    case 5: return t[5].sample(s, float2(.5f), level(0));
    case 6: return t[6].sample(s, float2(.5f), level(0));
    default: return t[7].sample(s, float2(.5f), level(0));
    }
}
fragment float4 cell_ids(Cell in [[stage_in]], constant Read *table [[buffer(0)]]) {
    return table[in.n].t.read(uint2(0));
}

// The timing table: 8 textures a pixel, by ID out of 2048, or as slices of one array.
struct Table { texture2d<float> t[8]; };
struct V { float4 p [[position]]; };
vertex V time_vertex(uint i [[vertex_id]], uint n [[instance_id]]) {
    float2 c = float2((i << 1) & 2, i & 2); uint x = n % 120, y = (n / 120) % 67;
    float2 px = (float2(x, y) + c * .5f) * 16.f; V o; o.p = float4(px.x / 960.f - 1.f, 1.f - px.y / 540.f, 0, 1); return o;
}
fragment float4 time_ids(V v [[stage_in]], constant Table &t [[buffer(0)]]) {
    constexpr sampler s(filter::linear); float2 u = fract(v.p.xy / 16.f); float4 c = 0;
    for (uint k = 0; k < 8; ++k) c += t.t[k].sample(s, u, level(0)); return c * .125f;
}
fragment float4 time_array(V v [[stage_in]], constant uint *l [[buffer(0)]], texture2d_array<float> a [[texture(0)]]) {
    constexpr sampler s(filter::linear); float2 u = fract(v.p.xy / 16.f); float4 c = 0;
    for (uint k = 0; k < 8; ++k) c += a.sample(s, u, l[k], level(0)); return c * .125f;
}
kernel void time_write(device uint *b [[buffer(0)]], uint i [[thread_position_in_grid]]) { b[i] += 1; }
