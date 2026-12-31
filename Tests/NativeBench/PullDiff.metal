#include <metal_stdlib>
using namespace metal;
struct V { float4 p [[position]]; float4 c [[flat]]; };
static float4 at(uint px) { return float4((px + 0.5) / 64 * 2 - 1, 0, 0, 1); }
struct AF { float4 a [[attribute(0)]]; };
struct AU { uint4 a [[attribute(0)]]; };
struct AI { int4 a [[attribute(0)]]; };
struct Pk { uint px; };
#define TAIL uint id [[vertex_id]], uint inst [[instance_id]], uint bi [[base_instance]], uint bv [[base_vertex]], constant uint &px [[buffer(20)]]
#define OUT(e) V v; uint k = (inst - bi) * 8 + (id - bv); v.p = at(px + k); v.p.w = 1; v.c = (e); return v;
struct VP { float4 p [[position]]; float s [[point_size]]; float4 c [[flat]]; };
#undef OUT
#define OUT(e) VP v; uint k = (inst - bi) * 8 + (id - bv); v.p = at(px + k); v.s = 1; v.c = (e); return v;
vertex VP vf(AF a [[stage_in]], TAIL) { OUT(a.a) }
vertex VP vu(AU a [[stage_in]], TAIL) { OUT(float4(a.a)) }
vertex VP vi(AI a [[stage_in]], TAIL) { OUT(float4(a.a)) }
// The layout's buffer is an argument too, read behind the bind offset.
vertex VP vneg(AF a [[stage_in]], TAIL, device const float4 *b [[buffer(0)]]) { OUT(a.a + 1000 * b[-1]) }
vertex VP vshare(AF a [[stage_in]], TAIL, device const float4 *b [[buffer(0)]]) { OUT(a.a + 1000 * b[1]) }
struct AM { float4 a0 [[attribute(0)]]; float4 a1 [[attribute(1)]]; float4 a2 [[attribute(2)]]; float4 a3 [[attribute(3)]]; float4 a4 [[attribute(4)]]; float4 a5 [[attribute(5)]]; float4 a6 [[attribute(6)]]; float4 a7 [[attribute(7)]]; float4 a8 [[attribute(8)]]; float4 a9 [[attribute(9)]]; float4 a10 [[attribute(10)]]; float4 a11 [[attribute(11)]]; float4 a12 [[attribute(12)]]; float4 a13 [[attribute(13)]]; float4 a14 [[attribute(14)]]; float4 a15 [[attribute(15)]]; };
vertex VP vmany(AM a [[stage_in]], TAIL, constant float4 &x [[buffer(21)]], constant float4 &y [[buffer(22)]], constant float4 &z [[buffer(23)]]) { OUT(a.a0+2*a.a1+3*a.a2+4*a.a3+5*a.a4+6*a.a5+7*a.a6+8*a.a7+9*a.a8+10*a.a9+11*a.a10+12*a.a11+13*a.a12+14*a.a13+15*a.a14+16*a.a15 + x + y + z) }
fragment float4 ff(VP v [[stage_in]]) { return v.c; }
#define B(n) constant float4 &b##n [[buffer(n)]]
fragment float4 fmany(VP v [[stage_in]], B(0), B(1), B(2), B(3), B(4), B(5), B(6), B(7), B(8), B(9), B(10), B(11), B(12), B(13), B(14), B(15)) { return v.c + b0+b1+b2+b3+b4+b5+b6+b7+b8+b9+b10+b11+b12+b13+b14+b15; }
kernel void fill(device float *o [[buffer(0)]], constant float &k [[buffer(1)]], uint i [[thread_position_in_grid]]) { o[i] = i * k; }

fragment float4 fz(VP v [[stage_in]]) { return v.c + v.p.z; }
vertex VP vz(AF a [[stage_in]], TAIL) { VP v; uint k = (inst - bi) * 8 + (id - bv); v.p = at(px + k); v.p.z = 0.5; v.s = 1; v.c = a.a; return v; }
