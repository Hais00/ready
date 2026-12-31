#include <metal_stdlib>
using namespace metal;
struct C { float4 a[16]; };
struct V { float4 p [[position]]; float4 c [[flat]]; };
struct In { float4 p; float4 c; };
struct A { float4 p [[attribute(0)]]; float4 c [[attribute(1)]]; };
// The triangle and its colour come from the draw's own vertices; the constant buffers add to the colour.
#define B(n) constant C &b##n [[buffer(n)]]
vertex V v2(uint id [[vertex_id]], device const In *in [[buffer(30)]], B(0), B(1)) { V v; v.p = in[id].p; v.c = in[id].c + b0.a[0] + b1.a[0]; return v; }
fragment float4 f2(V v [[stage_in]], B(0), B(1)) { return v.c + b0.a[1] + b1.a[1]; }
vertex V v12(uint id [[vertex_id]], device const In *in [[buffer(30)]], B(0), B(1), B(2), B(3), B(4), B(5), B(6), B(7), B(8), B(9), B(10), B(11)) { V v; v.p = in[id].p; v.c = in[id].c + b0.a[0] + b1.a[0] + b2.a[0] + b3.a[0] + b4.a[0] + b5.a[0] + b6.a[0] + b7.a[0] + b8.a[0] + b9.a[0] + b10.a[0] + b11.a[0]; return v; }
fragment float4 f12(V v [[stage_in]], B(0), B(1), B(2), B(3), B(4), B(5), B(6), B(7), B(8), B(9), B(10), B(11)) { return v.c + b0.a[1] + b1.a[1] + b2.a[1] + b3.a[1] + b4.a[1] + b5.a[1] + b6.a[1] + b7.a[1] + b8.a[1] + b9.a[1] + b10.a[1] + b11.a[1]; }
// The same vertices by Vulkan's vertex input and by an address the shader reads at.
vertex V vfetch(A a [[stage_in]]) { V v; v.p = a.p; v.c = a.c; return v; }
// The layout's buffer is an argument too, read behind the bind offset.
vertex V vbehind(A a [[stage_in]], uint id [[vertex_id]], device const In *in [[buffer(30)]]) { V v; v.p = a.p; v.c = a.c + in[int(id) - 3].c; return v; }
vertex V vpull(uint id [[vertex_id]], device const In *in [[buffer(30)]]) { V v; v.p = in[id].p; v.c = in[id].c; return v; }
fragment float4 fplain(V v [[stage_in]]) { return v.c; }
#define K(n) constant C &b##n [[buffer(n)]]
kernel void k2(device float4 *out [[buffer(30)]], K(0), K(1)) { out[0] = b0.a[0] + b1.a[0]; }
kernel void k12(device float4 *out [[buffer(30)]], K(0), K(1), K(2), K(3), K(4), K(5), K(6), K(7), K(8), K(9), K(10), K(11)) { out[0] = b0.a[0] + b1.a[0] + b2.a[0] + b3.a[0] + b4.a[0] + b5.a[0] + b6.a[0] + b7.a[0] + b8.a[0] + b9.a[0] + b10.a[0] + b11.a[0]; }
kernel void k24(device float4 *out [[buffer(30)]], K(0), K(1), K(2), K(3), K(4), K(5), K(6), K(7), K(8), K(9), K(10), K(11), K(12), K(13), K(14), K(15), K(16), K(17), K(18), K(19), K(20), K(21), K(22), K(23)) { out[0] = b0.a[0] + b1.a[0] + b2.a[0] + b3.a[0] + b4.a[0] + b5.a[0] + b6.a[0] + b7.a[0] + b8.a[0] + b9.a[0] + b10.a[0] + b11.a[0] + b12.a[0] + b13.a[0] + b14.a[0] + b15.a[0] + b16.a[0] + b17.a[0] + b18.a[0] + b19.a[0] + b20.a[0] + b21.a[0] + b22.a[0] + b23.a[0]; }
