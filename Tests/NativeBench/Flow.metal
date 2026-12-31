// SPDX-License-Identifier: GPL-3.0-only
// Shaders of the synthetic Flow workload. All arithmetic is integer or exact
// in unorm8, so every result has a value the CPU can compute.
#include <metal_stdlib>
using namespace metal;

static inline uint flow_mix(uint a, uint b) {
    uint x = a * 0x9E3779B1u + b;
    x ^= x >> 15;
    x *= 0x2C1B3C6Du;
    x ^= x >> 13;
    return x;
}

// ---- ring -------------------------------------------------------------
struct RingArgs { device const uint *source; };
struct RingParam { uint salt; uint words; };
static inline uint ring_value(uint v, uint i, uint salt) { return v * 2654435761u + i * 0x9E3779B1u + salt; }

kernel void flow_ring_direct(device const uint *source [[buffer(0)]], device uint *out [[buffer(1)]],
                             constant RingParam &p [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    out[i] = ring_value(source[i], i, p.salt);
}
kernel void flow_ring_address(constant RingArgs &args [[buffer(0)]], device uint *out [[buffer(1)]],
                              constant RingParam &p [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    out[i] = ring_value(args.source[i], i, p.salt);
}
// One thread per block of 64 words, position sensitive and order free.
kernel void flow_ring_reduce(device const uint *data [[buffer(0)]], device atomic_uint *result [[buffer(1)]],
                             constant RingParam &p [[buffer(2)]], uint block [[thread_position_in_grid]]) {
    uint sum = 0;
    uint end = min(p.words, block * 64 + 64);
    for (uint i = block * 64; i < end; ++i) sum += flow_mix(i, data[i]);
    atomic_fetch_add_explicit(result, sum, memory_order_relaxed);
}
kernel void flow_ring_sample(device const uint *data [[buffer(0)]], device uint *result [[buffer(1)]],
                             device const uint *indices [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    result[1 + i] = data[indices[i]];
}

// ---- twin -------------------------------------------------------------
// One draw's addresses, in an argument buffer: constants of its own and the
// slot of the buffer the GPU writes.
struct TwinEntry { device const uint *constants; device const uint *work; };
struct TwinOut { float4 position [[position]]; float size [[point_size]]; uint value [[flat]]; };
vertex TwinOut flow_twin_vertex(uint d [[vertex_id]], device const TwinEntry *table [[buffer(0)]],
                                device const uint *constants [[buffer(1)]], device const uint *work [[buffer(2)]],
                                constant uint &side [[buffer(3)]]) {
    device const uint *a = table[d].constants;
    TwinOut o;
    float2 p = (float2(d % side, d / side) + 0.5) / float(side);
    o.position = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
    o.size = 1.0;
    o.value = flow_mix(flow_mix(flow_mix(a[0], a[63]), flow_mix(constants[0], constants[63])),
                       flow_mix(work[2 + (d & 63)], table[d].work[2 + (d * 7 & 63)]));
    return o;
}
fragment uint flow_twin_fragment(TwinOut i [[stage_in]]) { return i.value; }
// What the CPU left in the slot, read before the GPU writes it.
kernel void flow_twin_before(device const uint *work [[buffer(0)]], device uint *out [[buffer(1)]],
                             uint i [[thread_position_in_grid]]) {
    out[i] = work[i];
}
kernel void flow_twin_work(device atomic_uint *count [[buffer(0)]], device uint *work [[buffer(1)]],
                           uint i [[thread_position_in_grid]]) {
    if (i < 64) work[2 + i] = flow_mix(work[1], i);
    atomic_fetch_add_explicit(count, 1, memory_order_relaxed);
}
// A block of 256 words per thread.
kernel void flow_twin_bulk(device const uint *data [[buffer(0)]], device atomic_uint *result [[buffer(1)]],
                           uint block [[thread_position_in_grid]]) {
    uint sum = 0;
    for (uint i = block * 256; i < block * 256 + 256; ++i) sum += flow_mix(i, data[i]);
    atomic_fetch_add_explicit(result, sum, memory_order_relaxed);
}
kernel void flow_twin_address(constant RingArgs &args [[buffer(0)]], device atomic_uint *result [[buffer(1)]],
                              uint i [[thread_position_in_grid]]) {
    atomic_fetch_add_explicit(result, flow_mix(i, args.source[i]), memory_order_relaxed);
}

// ---- bytes ------------------------------------------------------------
// One point per draw, all of its data set as bytes: w[0] pixel, w[1] side of the
// target, w[2] words.
struct BytesOut { float4 position [[position]]; float size [[point_size]]; uint value [[flat]]; };
vertex BytesOut flow_bytes_vertex(constant uint *w [[buffer(0)]]) {
    BytesOut o;
    float2 p = (float2(w[0] % w[1], w[0] / w[1]) + 0.5) / float(w[1]);
    o.position = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
    o.size = 1.0;
    o.value = flow_mix(flow_mix(w[3], w[w[2] / 2]), w[w[2] - 1]);
    return o;
}
fragment uint flow_bytes_fragment(BytesOut i [[stage_in]], constant uint *w [[buffer(0)]]) {
    return flow_mix(i.value, flow_mix(w[0], w[31]));
}
// Each dispatch continues from what the one before it left.
kernel void flow_bytes_chain(device uint *state [[buffer(0)]], constant uint *a [[buffer(1)]],
                             constant uint *b [[buffer(2)]], constant uint2 &words [[buffer(3)]],
                             uint i [[thread_position_in_grid]]) {
    state[i] = flow_mix(state[i], flow_mix(a[i], flow_mix(a[words.x - 1 - i], b[words.y - 1 - i])));
}

// ---- queues -----------------------------------------------------------
struct ChainState { uint count; uint hash; uint log[30]; };
struct ChainStep { uint step; uint reset; };
static inline void chain_append(device ChainState &s, constant ChainStep &p, uint token) {
    if (p.reset) { s.count = 0; s.hash = 0x811C9DC5u; }
    uint value = (p.step << 16) | (token & 0xFFFFu);
    uint n = s.count;
    if (n < 30) s.log[n] = value;
    s.hash = s.hash * 0x01000193u + value;
    s.count = n + 1;
}
kernel void flow_chain(device ChainState &s [[buffer(0)]], constant ChainStep &p [[buffer(1)]],
                       device const uint *token [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    if (!i) chain_append(s, p, *token);
}
struct ChainOut { float4 position [[position]]; };
vertex ChainOut flow_full_vertex(uint v [[vertex_id]]) {
    ChainOut o;
    o.position = float4(v == 1 ? 3.0 : -1.0, v == 2 ? 3.0 : -1.0, 0.0, 1.0);
    return o;
}
fragment float4 flow_chain_fragment(device ChainState &s [[buffer(0)]],
                                    constant ChainStep &p [[buffer(1)]], device const uint *token [[buffer(2)]]) {
    chain_append(s, p, *token);
    return float4(1.0);
}
kernel void flow_chain_publish(device const uint *state [[buffer(0)]], device const uint *witness [[buffer(1)]],
                               device uint *result [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    if (i < 32) result[i] = state[i];
    else result[i] = witness[i - 32];
}

// ---- alias ------------------------------------------------------------
kernel void flow_alias_fill_texture(texture2d<uint, access::write> image [[texture(0)]],
                                    constant uint &seed [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {
    image.write(uint4(flow_mix(seed, p.y * image.get_width() + p.x)), p);
}
kernel void flow_alias_fill_buffer(device uint *data [[buffer(0)]], constant uint &seed [[buffer(1)]],
                                   uint i [[thread_position_in_grid]]) {
    data[i] = flow_mix(seed, i);
}
kernel void flow_alias_hash_texture(texture2d<uint, access::read> image [[texture(0)]],
                                    device atomic_uint *result [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {
    atomic_fetch_add_explicit(result, flow_mix(p.y * image.get_width() + p.x, image.read(p).x), memory_order_relaxed);
}
kernel void flow_alias_hash_buffer(device const uint *data [[buffer(0)]], device atomic_uint *result [[buffer(1)]],
                                   uint i [[thread_position_in_grid]]) {
    atomic_fetch_add_explicit(result, flow_mix(i, data[i]), memory_order_relaxed);
}

// ---- churn ------------------------------------------------------------
struct ChurnEntry {
    texture2d<float> image;
    sampler pick;
    device const uint *tag;
};
struct CellOut { float4 position [[position]]; uint cell [[flat]]; };
vertex CellOut flow_cell_vertex(uint v [[vertex_id]], uint cell [[instance_id]]) {
    const float2 corner[6] = {float2(0, 0), float2(1, 0), float2(0, 1), float2(0, 1), float2(1, 0), float2(1, 1)};
    float2 p = (float2(float(cell % 16), float(cell / 16)) + corner[v]) * 4.0;
    CellOut o;
    o.position = float4(p.x / 32.0 - 1.0, 1.0 - p.y / 16.0, 0.0, 1.0);
    o.cell = cell;
    return o;
}
fragment float4 flow_cell_fragment(CellOut in [[stage_in]], const device ChurnEntry *entries [[buffer(0)]]) {
    const device ChurnEntry &e = entries[in.cell];
    float4 color = e.image.sample(e.pick, float2(1.375, 0.375), level(0));
    return float4(color.rgb, float(*e.tag & 255u) / 255.0);
}
kernel void flow_direct(device const uint *tag [[buffer(0)]], device uint *out [[buffer(1)]],
                        constant uint &index [[buffer(2)]], texture2d<float, access::read> image [[texture(0)]],
                        uint i [[thread_position_in_grid]]) {
    if (i) return;
    uint4 c = uint4(round(image.read(uint2(0, 0)) * 255.0));
    out[2 * index] = *tag;
    out[2 * index + 1] = c.r | (c.g << 8) | (c.b << 16) | (c.a << 24);
}

// ---- readback ---------------------------------------------------------
struct Produced {
    uint groups[3];
    uint draw[4]; // vertexCount, instanceCount, vertexStart, baseInstance
    uint size[2];
};
kernel void flow_produce(device uint *data [[buffer(0)]], device Produced &made [[buffer(1)]],
                         constant uint &frame [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    data[i] = flow_mix(frame, i);
    if (!i) {
        made.groups[0] = frame % 13 + 1;
        made.groups[1] = 1;
        made.groups[2] = 1;
        made.draw[0] = 6;
        made.draw[1] = frame % 3 + 1;
        made.draw[2] = 0;
        made.draw[3] = 0;
        made.size[0] = frame % 97 + 1;
        made.size[1] = frame % 61 + 3;
    }
}
struct RectOut { float4 position [[position]]; };
vertex RectOut flow_rect_vertex(uint v [[vertex_id]], device const Produced &made [[buffer(0)]]) {
    const float2 corner[6] = {float2(0, 0), float2(1, 0), float2(0, 1), float2(0, 1), float2(1, 0), float2(1, 1)};
    float2 p = corner[v] * float2(float(made.size[0]), float(made.size[1]));
    RectOut o;
    o.position = float4(p.x / 128.0 - 1.0, 1.0 - p.y / 128.0, 0.0, 1.0);
    return o;
}
fragment float4 flow_rect_fragment() { return float4(1.0); }
kernel void flow_count(device atomic_uint *count [[buffer(0)]]) {
    atomic_fetch_add_explicit(count, 1u, memory_order_relaxed);
}
// The 64 bit visibility result of the producer and a sum of its words.
kernel void flow_consume(device const uint *visibility [[buffer(0)]], device const uint *data [[buffer(1)]],
                         device uint *out [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    if (i < 2) out[1 + i] = visibility[i];
    if (!i) {
        uint sum = 0;
        for (uint k = 0; k < 1024; ++k) sum += flow_mix(k, data[k * 256 + 255]);
        out[3] = sum;
    }
}

// ---- draw -------------------------------------------------------------
struct DrawConstants {
    uint color;  // r, g, b in the low three bytes
    float depth;
    uint seed;
    uint loops;
};
struct DrawOut {
    float4 position [[position]];
    uint color [[flat]];
    uint seed [[flat]];
    uint loops [[flat]];
};
vertex DrawOut flow_draw_vertex(uint v [[vertex_id]], device const float2 *points [[buffer(0)]],
                                device const DrawConstants &c [[buffer(1)]]) {
    DrawOut o;
    float2 p = points[v];
    o.position = float4(p.x / 960.0 - 1.0, 1.0 - p.y / 540.0, c.depth, 1.0);
    o.color = c.color;
    o.seed = c.seed;
    o.loops = c.loops;
    return o;
}
fragment float4 flow_draw_fragment(DrawOut in [[stage_in]]) {
    uint x = in.seed;
    for (uint i = 0; i < in.loops; ++i) x = x * 1664525u + 1013904223u;
    return float4(float(in.color & 255u), float((in.color >> 8) & 255u), float((in.color >> 16) & 255u),
                  float(x >> 26)) / 255.0;
}
kernel void flow_post(texture2d<float, access::read> source [[texture(0)]],
                      texture2d<float, access::write> target [[texture(1)]], uint2 p [[thread_position_in_grid]]) {
    uint4 a = uint4(round(source.read(p) * 255.0));
    uint4 b = uint4(round(source.read(uint2(min(p.x + 1, source.get_width() - 1), p.y)) * 255.0));
    uint4 c = uint4((a.r + b.r) / 2, a.g ^ (p.x & 255u), (a.b + (p.y & 255u)) & 255u, 255u - a.a);
    target.write(float4(c) / 255.0, p);
}
// One thread per 64 pixel span.
kernel void flow_image_hash(texture2d<float, access::read> image [[texture(0)]],
                            device atomic_uint *result [[buffer(0)]], uint2 block [[thread_position_in_grid]]) {
    uint sum = 0;
    for (uint x = block.x * 64; x < min(block.x * 64 + 64, image.get_width()); ++x) {
        uint4 c = uint4(round(image.read(uint2(x, block.y)) * 255.0));
        sum += flow_mix(block.y * image.get_width() + x, c.r | (c.g << 8) | (c.b << 16) | (c.a << 24));
    }
    atomic_fetch_add_explicit(result, sum, memory_order_relaxed);
}
