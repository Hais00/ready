// renderer_cases.exe [name]...
//
// Direct3D 11 drawing cases whose result is known pixel by pixel. They cover
// what a Vulkan driver without native geometry shaders, transform feedback or
// line fill has to emulate. Prints one line per case; the exit code is the
// number of failures.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace {

constexpr UINT Size = 64;
constexpr uint32_t Red = 0xff0000ffu, Green = 0xff00ff00u, Blue = 0xffff0000u,
                   White = 0xffffffffu, Black = 0xff000000u;

ID3D11Device *device;
ID3D11DeviceContext *context;
pD3DCompile compile;

template <typename T> void release(T *&object) {
  if (object) object->Release();
  object = nullptr;
}

const char *Source = R"(
struct V { float4 position : SV_Position; float4 color : COLOR; };
struct P { float4 position : SV_Position; float4 color : COLOR;
           uint id : SV_PrimitiveID; };
struct L { float4 position : SV_Position; float4 color : COLOR;
           uint slice : SV_RenderTargetArrayIndex; };
static const float4 colors[4] = { float4(1,0,0,1), float4(0,1,0,1),
                                  float4(0,0,1,1), float4(1,1,1,1) };
float2 middle(uint i) { return float2((i & 1) ? 0.5 : -0.5, (i & 2) ? -0.5 : 0.5); }

/* One vertex in the middle of each quarter. */
V vs_points(uint id : SV_VertexID, uint instance : SV_InstanceID) {
  V o; uint i = (id + instance) & 3;
  o.position = float4(middle(i), 0, 1); o.color = colors[i]; return o;
}
/* Two triangles that fill the target, from a strip or from a list. */
V vs_strip(uint id : SV_VertexID) {
  V o; o.position = float4((id & 1) ? 1 : -1, (id & 2) ? -1 : 1, 0, 1);
  o.color = colors[id & 3]; return o;
}
V vs_input(float4 position : POSITION, float4 color : COLOR) {
  V o; o.position = position; o.color = color; return o;
}
float4 ps_color(V i) : SV_Target { return i.color; }
float4 ps_id(V i, uint id : SV_PrimitiveID) : SV_Target { return colors[id & 3]; }

void quad(inout TriangleStream<V> s, float2 c, float h, float4 color) {
  V o; o.color = color;
  o.position = float4(c + float2(-h,  h), 0, 1); s.Append(o);
  o.position = float4(c + float2( h,  h), 0, 1); s.Append(o);
  o.position = float4(c + float2(-h, -h), 0, 1); s.Append(o);
  o.position = float4(c + float2( h, -h), 0, 1); s.Append(o);
  s.RestartStrip();
}
[maxvertexcount(4)]
void gs_quad(point V i[1], inout TriangleStream<V> s) {
  quad(s, i[0].position.xy, 0.5, i[0].color);
}
/* The number of vertices depends on the primitive. */
[maxvertexcount(16)]
void gs_dynamic(point V i[1], uint id : SV_PrimitiveID, inout TriangleStream<V> s) {
  for (uint n = 0; n < (id & 3) + 1; n++) {
    float y = i[0].position.y + 0.375 - 0.25 * n;
    for (uint x = 0; x < 1; x++) {
      V o; o.color = i[0].color; float c = i[0].position.x;
      o.position = float4(c - 0.5, y + 0.125, 0, 1); s.Append(o);
      o.position = float4(c + 0.5, y + 0.125, 0, 1); s.Append(o);
      o.position = float4(c - 0.5, y - 0.125, 0, 1); s.Append(o);
      o.position = float4(c + 0.5, y - 0.125, 0, 1); s.Append(o);
      s.RestartStrip();
    }
  }
}
[maxvertexcount(4)]
void gs_instanced(point V i[1], uint n : SV_GSInstanceID, inout TriangleStream<V> s) {
  quad(s, middle(n), 0.5, colors[n]);
}
[maxvertexcount(3)]
void gs_pass(triangle V i[3], uint id : SV_PrimitiveID, inout TriangleStream<V> s) {
  for (uint n = 0; n < 3; n++) { V o = i[n]; o.color = colors[id & 3]; s.Append(o); }
}
[maxvertexcount(3)]
void gs_id(triangle V i[3], uint id : SV_PrimitiveID, inout TriangleStream<P> s) {
  for (uint n = 0; n < 3; n++) {
    P o; o.position = i[n].position; o.color = 0; o.id = 3 - id; s.Append(o); }
}
[maxvertexcount(4)]
void gs_layer(point V i[1], uint id : SV_PrimitiveID, inout TriangleStream<L> s) {
  for (uint n = 0; n < 4; n++) {
    L o; o.color = colors[id]; o.slice = id;
    o.position = float4((n & 1) ? 1 : -1, (n & 2) ? -1 : 1, 0, 1); s.Append(o); }
}
/* Colors say which adjacent vertices were received. */
[maxvertexcount(4)]
void gs_lineadj(lineadj V i[4], inout TriangleStream<V> s) {
  bool right = all(i[0].color == colors[0]) && all(i[1].color == colors[1]) &&
               all(i[2].color == colors[2]) && all(i[3].color == colors[3]);
  quad(s, float2(0, 0), 1, right ? colors[1] : colors[0]);
}
[maxvertexcount(4)]
void gs_flag(triangle V i[3], inout TriangleStream<V> s) {
  /* Clockwise as seen on screen, after a tessellator or a strip. */
  float2 a = i[1].position.xy - i[0].position.xy, b = i[2].position.xy - i[0].position.xy;
  float4 c = a.x * b.y - a.y * b.x < 0 ? colors[1] : colors[0];
  for (uint n = 0; n < 3; n++) { V o = i[n]; o.color = c; s.Append(o); }
}
struct C { float edge[3] : SV_TessFactor; float inside : SV_InsideTessFactor; };
C hs_constant() { C o; o.edge[0] = o.edge[1] = o.edge[2] = 4; o.inside = 4; return o; }
[domain("tri")] [partitioning("integer")] [outputtopology("triangle_cw")]
[outputcontrolpoints(3)] [patchconstantfunc("hs_constant")]
V hs_main(InputPatch<V, 3> p, uint i : SV_OutputControlPointID) { return p[i]; }
[domain("tri")] V ds_main(C c, float3 w : SV_DomainLocation, const OutputPatch<V, 3> p) {
  V o; o.position = p[0].position * w.x + p[1].position * w.y + p[2].position * w.z;
  o.color = colors[2]; return o;
}

Buffer<float4> typed : register(t0);
Buffer<uint> words : register(t1);
RWBuffer<uint> output : register(u0);
RWBuffer<float> single : register(u1);
[numthreads(1, 1, 1)] void cs_buffers(uint id : SV_DispatchThreadID) {
  uint n = 2, m = 3;
#ifdef DIMENSIONS
  typed.GetDimensions(n); words.GetDimensions(m);
#endif
 
  if (id == 0) { output[0] = n; output[1] = m;
    output[3] = asuint(typed[0].x); output[4] = asuint(typed[1].w);
    output[5] = words[0]; output[6] = words[2]; output[7] = words[3];
    output[8] = words[0xffffffff]; output[9] = asuint(typed[2].x);
    output[60] = 7; single[1] = 5; single[2] = 6; }
}
)";

bool dimensions;
HRESULT(WINAPI *make_blob)(SIZE_T, ID3DBlob **);

/* The checksum of a compiled shader: MD5 with its own padding. */
void sign(std::vector<uint32_t> &words) {
  uint32_t state[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
  auto block = [&](const uint32_t *w) {
    static const int turn[4][4] = {{7, 12, 17, 22}, {5, 9, 14, 20}, {4, 11, 16, 23}, {6, 10, 15, 21}};
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    for (int i = 0; i < 64; i++) {
      uint32_t f; int g;
      if (i < 16) f = (b & c) | (~b & d), g = i;
      else if (i < 32) f = (d & b) | (~d & c), g = 5 * i + 1;
      else if (i < 48) f = b ^ c ^ d, g = 3 * i + 5;
      else f = c ^ (b | ~d), g = 7 * i;
      f += a + (uint32_t)(int64_t)floor(fabs(sin(i + 1.0)) * 4294967296.0) + w[g & 15];
      const int n = turn[i / 16][i & 3];
      a = d; d = c; c = b; b += f << n | f >> (32 - n);
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
  };
  const uint32_t *data = words.data() + 5, size = (uint32_t)words.size() - 5, left = size % 16;
  for (uint32_t at = 0; at + 16 <= size; at += 16) block(data + at);
  uint32_t last[16] = {}, *to = last + (left < 14);
  std::copy(data + size - left, data + size, to); to[left] = 0x80;
  if (left >= 14) { block(last); memset(last, 0, sizeof last); }
  last[0] = size * 32; last[15] = size * 8 | 1;
  block(last);
  std::copy(state, state + 4, words.begin() + 1);
}

/* The shader again with dcl_gs_instance_count, which the compiler of Wine cannot write. */
ID3DBlob *with_instances(ID3DBlob *code, uint32_t count) {
  const uint32_t *words = (const uint32_t *)code->GetBufferPointer(), chunks = words[7];
  std::vector<uint32_t> out(words, words + code->GetBufferSize() / 4);
  for (uint32_t c = 0; c < chunks; c++) {
    const uint32_t at = words[8 + c] / 4;
    if (memcmp(&words[at], "SHEX", 4) && memcmp(&words[at], "SHDR", 4)) continue;
    const uint32_t declaration[2] = {0xce | 2u << 24, count};
    out.insert(out.begin() + at + 4, declaration, declaration + 2); // after the version and the length
    out[at + 1] += 8; out[at + 3] += 2; out[6] += 8;
    for (uint32_t later = c + 1; later < chunks; later++) out[8 + later] += 8;
    break;
  }
  sign(out);
  ID3DBlob *result = nullptr;
  if (SUCCEEDED(make_blob(out.size() * 4, &result))) memcpy(result->GetBufferPointer(), out.data(), out.size() * 4);
  code->Release();
  return result;
}

ID3DBlob *build(const char *entry, const char *target) {
  ID3DBlob *code = nullptr, *errors = nullptr;
  // The compiler of Wine does not know everything Microsoft's does.
  D3D_SHADER_MACRO macros[2] = {{dimensions ? "DIMENSIONS" : nullptr, "1"}, {nullptr, nullptr}};
  if (FAILED(compile(Source, strlen(Source), "cases", macros, nullptr, entry, target, 0, 0, &code, &errors))) {
    printf("COMPILE %s %.400s\n", entry, errors ? (char *)errors->GetBufferPointer() : "");
    code = nullptr;
  }
  release(errors);
  return code && !strcmp(entry, "gs_instanced") ? with_instances(code, 4) : code;
}

struct Pipeline {
  ID3D11VertexShader *vs = nullptr;
  ID3D11GeometryShader *gs = nullptr;
  ID3D11HullShader *hs = nullptr;
  ID3D11DomainShader *ds = nullptr;
  ID3D11PixelShader *ps = nullptr;
  bool ok = true;
  UINT stride;

  Pipeline(const char *v, const char *g, const char *p, bool tessellate = false,
           const std::vector<D3D11_SO_DECLARATION_ENTRY> &so = {}, UINT raster = 0, UINT stride = 32) : stride(stride) {
    if (ID3DBlob *code = keep(build(v, "vs_5_0"))) {
      ok &= SUCCEEDED(device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &vs));
      if (!g && !so.empty()) stream(code, so, raster);
      code->Release();
    }
    if (g) if (ID3DBlob *code = keep(build(g, "gs_5_0"))) {
      if (so.empty()) ok &= SUCCEEDED(device->CreateGeometryShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &gs));
      else stream(code, so, raster);
      code->Release();
    }
    if (tessellate) {
      if (ID3DBlob *code = keep(build("hs_main", "hs_5_0"))) {
        ok &= SUCCEEDED(device->CreateHullShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &hs));
        code->Release(); }
      if (ID3DBlob *code = keep(build("ds_main", "ds_5_0"))) {
        ok &= SUCCEEDED(device->CreateDomainShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &ds));
        code->Release(); }
    }
    if (p) if (ID3DBlob *code = keep(build(p, "ps_5_0"))) {
      ok &= SUCCEEDED(device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &ps));
      code->Release();
    }
    context->VSSetShader(vs, nullptr, 0); context->GSSetShader(gs, nullptr, 0);
    context->HSSetShader(hs, nullptr, 0); context->DSSetShader(ds, nullptr, 0);
    context->PSSetShader(ps, nullptr, 0);
  }
  ID3DBlob *keep(ID3DBlob *code) { ok &= code != nullptr; return code; }
  void stream(ID3DBlob *code, const std::vector<D3D11_SO_DECLARATION_ENTRY> &so, UINT raster) {
    ok &= SUCCEEDED(device->CreateGeometryShaderWithStreamOutput(code->GetBufferPointer(), code->GetBufferSize(),
                    so.data(), (UINT)so.size(), &stride, 1, raster, nullptr, &gs));
  }
  ~Pipeline() {
    context->ClearState();
    release(vs); release(gs); release(hs); release(ds); release(ps);
  }
};

struct Target {
  ID3D11Texture2D *texture = nullptr, *staging = nullptr;
  ID3D11RenderTargetView *view = nullptr;
  UINT slices;
  std::vector<uint32_t> pixels;

  explicit Target(UINT count = 1) : slices(count) {
    D3D11_TEXTURE2D_DESC d = {Size, Size, 1, count, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    device->CreateTexture2D(&d, nullptr, &texture);
    device->CreateRenderTargetView(texture, nullptr, &view);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    device->CreateTexture2D(&d, nullptr, &staging);
    bind();
    const float clear[4] = {0, 0, 0, 1};
    context->ClearRenderTargetView(view, clear);
  }
  void bind() {
    D3D11_VIEWPORT port = {0, 0, (float)Size, (float)Size, 0, 1};
    context->RSSetViewports(1, &port);
    context->OMSetRenderTargets(1, &view, nullptr);
  }
  void read() {
    context->CopyResource(staging, texture);
    pixels.assign(Size * Size * slices, 0);
    for (UINT s = 0; s < slices; s++) {
      D3D11_MAPPED_SUBRESOURCE map;
      if (FAILED(context->Map(staging, s, D3D11_MAP_READ, 0, &map))) continue;
      for (UINT y = 0; y < Size; y++)
        memcpy(&pixels[(s * Size + y) * Size], (char *)map.pData + y * map.RowPitch, Size * 4);
      context->Unmap(staging, s);
    }
  }
  uint32_t at(UINT x, UINT y, UINT slice = 0) { return pixels[(slice * Size + y) * Size + x]; }
  /* Colors of the four quarters, all of their pixels. */
  bool quarters(uint32_t a, uint32_t b, uint32_t c, uint32_t d, UINT slice = 0) {
    const uint32_t want[4] = {a, b, c, d};
    for (UINT y = 0; y < Size; y++) for (UINT x = 0; x < Size; x++) {
      uint32_t w = want[(x >= Size / 2) + 2 * (y >= Size / 2)], got = at(x, y, slice);
      if (got != w) { printf("  slice %u (%u,%u) is %08x, not %08x\n", slice, x, y, got, w); return false; }
    }
    return true;
  }
  UINT count(uint32_t color) { UINT n = 0; for (uint32_t p : pixels) n += p == color; return n; }
  ~Target() { release(texture); release(staging); release(view); }
};

ID3D11Buffer *buffer(UINT size, UINT bind, const void *data, UINT misc = 0, D3D11_USAGE usage = D3D11_USAGE_DEFAULT) {
  D3D11_BUFFER_DESC d = {size, usage, bind, usage == D3D11_USAGE_STAGING ? (UINT)D3D11_CPU_ACCESS_READ : 0u, misc, 0};
  D3D11_SUBRESOURCE_DATA init = {data, 0, 0};
  ID3D11Buffer *b = nullptr;
  device->CreateBuffer(&d, data ? &init : nullptr, &b);
  return b;
}

std::vector<uint32_t> contents(ID3D11Buffer *source, UINT size) {
  ID3D11Buffer *copy = buffer(size, 0, nullptr, 0, D3D11_USAGE_STAGING);
  context->CopyResource(copy, source);
  std::vector<uint32_t> words(size / 4);
  D3D11_MAPPED_SUBRESOURCE map;
  if (SUCCEEDED(context->Map(copy, 0, D3D11_MAP_READ, 0, &map))) { memcpy(words.data(), map.pData, size); context->Unmap(copy, 0); }
  release(copy);
  return words;
}

bool same(const char *what, uint64_t got, uint64_t want) {
  if (got != want) printf("  %s is %llu, not %llu\n", what, (unsigned long long)got, (unsigned long long)want);
  return got == want;
}

const std::vector<D3D11_SO_DECLARATION_ENTRY> Capture = {{0, "SV_Position", 0, 0, 4, 0}, {0, "COLOR", 0, 0, 4, 0}};

bool points_to_quads() {
  Target t; Pipeline p("vs_points", "gs_quad", "ps_color"); if (!p.ok) return false;
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST); context->Draw(4, 0);
  t.read(); return t.quarters(Red, Green, Blue, White);
}
bool instances() {
  Target t; Pipeline p("vs_points", "gs_quad", "ps_color"); if (!p.ok) return false;
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST); context->DrawInstanced(1, 3, 0, 0);
  t.read(); return t.quarters(Red, Green, Blue, Black);
}
bool rows(Target &t) {
  const uint32_t color[4] = {Red, Green, Blue, White};
  for (UINT q = 0; q < 4; q++) for (UINT row = 0; row < 4; row++) for (UINT x = 0; x < 32; x++) {
    uint32_t got = t.at((q & 1) * 32 + x, (q >> 1) * 32 + row * 8 + 4), want = row <= q ? color[q] : Black;
    if (got != want) { printf("  quarter %u row %u is %08x, not %08x\n", q, row, got, want); return false; }
  }
  return true;
}
bool dynamic() {
  Target t; Pipeline p("vs_points", "gs_dynamic", "ps_color"); if (!p.ok) return false;
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST); context->Draw(4, 0);
  t.read(); return rows(t);
}
bool gs_instances() {
  Target t; Pipeline p("vs_points", "gs_instanced", "ps_color"); if (!p.ok) return false;
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST); context->Draw(1, 0);
  t.read(); return t.quarters(Red, Green, Blue, White);
}
bool indirect(const char *gs, bool indexed) {
  Target t; Pipeline p("vs_points", gs, "ps_color"); if (!p.ok) return false;
  const uint32_t draw[5] = {4, 1, indexed ? 1u : 0u, 0, 0}; const uint16_t index[] = {9, 0, 1, 2, 3, 9};
  ID3D11Buffer *args = buffer(sizeof draw, 0, draw, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS), *ib = buffer(sizeof index, D3D11_BIND_INDEX_BUFFER, index);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
  if (indexed) { context->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0); context->DrawIndexedInstancedIndirect(args, 0); }
  else context->DrawInstancedIndirect(args, 0);
  t.read(); release(args); release(ib);
  return strcmp(gs, "gs_dynamic") ? t.quarters(Red, Green, Blue, White) : rows(t);
}
/* A strip cut in two; primitive IDs count the triangles that are left. */
bool restart(bool gs) {
  Target t; Pipeline p("vs_strip", gs ? "gs_pass" : nullptr, "ps_id"); if (!p.ok) return false;
  const uint16_t index[] = {0, 1, 2, 0xffff, 1, 3, 2};
  ID3D11Buffer *ib = buffer(sizeof index, D3D11_BIND_INDEX_BUFFER, index);
  if (gs) { Pipeline *q = &p; ID3DBlob *code = build("ps_color", "ps_5_0"); release(q->ps); device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &q->ps); context->PSSetShader(q->ps, nullptr, 0); code->Release(); }
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  context->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0); context->DrawIndexed(7, 0, 0);
  t.read(); release(ib);
  return same("first", t.at(4, 4), Red) & same("second", t.at(60, 60), Green);
}
bool primitive_id() {
  Target t; Pipeline p("vs_strip", "gs_id", "ps_id"); if (!p.ok) return false;
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP); context->Draw(4, 0);
  t.read(); return same("first", t.at(4, 4), White) & same("second", t.at(60, 60), Blue);
}
bool layers() {
  Target t(4); Pipeline p("vs_points", "gs_layer", "ps_color"); if (!p.ok) return false;
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST); context->Draw(4, 0); t.read();
  return t.quarters(Red, Red, Red, Red, 0) && t.quarters(Green, Green, Green, Green, 1) && t.quarters(Blue, Blue, Blue, Blue, 2) && t.quarters(White, White, White, White, 3);
}
bool adjacency() {
  Target t; Pipeline p("vs_points", "gs_lineadj", "ps_color"); if (!p.ok) return false;
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST_ADJ); context->Draw(4, 0);
  t.read(); return t.quarters(Green, Green, Green, Green);
}
bool winding() {
  Target t; Pipeline p("vs_strip", "gs_flag", "ps_color"); if (!p.ok) return false;
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP); context->Draw(4, 0);
  t.read(); return t.quarters(Green, Green, Green, Green);
}
bool tessellation(const char *gs, uint32_t want) {
  Target t; Pipeline p("vs_strip", gs, "ps_color", true); if (!p.ok) return false;
  const uint16_t index[] = {0, 1, 2, 2, 1, 3};
  ID3D11Buffer *ib = buffer(sizeof index, D3D11_BIND_INDEX_BUFFER, index);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
  context->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0); context->DrawIndexed(6, 0, 0);
  t.read(); release(ib); return t.quarters(want, want, want, want);
}
bool wireframe(bool gs) {
  Target t; Pipeline p("vs_strip", gs ? "gs_flag" : nullptr, "ps_color"); if (!p.ok) return false;
  D3D11_RASTERIZER_DESC d = {D3D11_FILL_WIREFRAME, D3D11_CULL_NONE, FALSE, 0, 0, 0, TRUE, FALSE, FALSE, FALSE};
  ID3D11RasterizerState *state = nullptr; device->CreateRasterizerState(&d, &state); context->RSSetState(state);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP); context->Draw(4, 0);
  t.read(); release(state);
  UINT empty = t.count(Black);
  return same("inside", t.at(16, 24), Black) & same("lines", empty > 3500 && empty < 4000, 1);
}

/* What reaches the stream, its statistics, and drawing it back. DXVK captures a
 * vertex shader as points whatever the topology, so only points are asked of it. */
bool stream(const char *vs, const char *gs, UINT points, UINT triangles, bool twice, bool discard, bool overflow = false) {
  bool good = true; UINT stride = discard ? 48 : 32; const UINT size = overflow ? stride * 4 : stride * 256;
  ID3D11Buffer *so = buffer(size, D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_VERTEX_BUFFER, nullptr);
  D3D11_QUERY_DESC qd = {D3D11_QUERY_SO_STATISTICS, 0}; ID3D11Query *query = nullptr; device->CreateQuery(&qd, &query);
  UINT zero = 0, append = ~0u; ID3D11Buffer *none = nullptr;
  {
    Target t; Pipeline p(vs, gs, "ps_color", false, Capture, discard ? D3D11_SO_NO_RASTERIZED_STREAM : 0, stride); if (!p.ok) return false;
    context->SOSetTargets(1, &so, &zero);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    context->Begin(query); context->Draw(points, 0);
    if (twice) { context->SOSetTargets(1, &so, &append); context->Draw(points, 0); }
    context->End(query); context->SOSetTargets(1, &none, &zero);
    t.read(); good &= same("raster", t.count(Black) == Size * Size, discard);
  }
  D3D11_QUERY_DATA_SO_STATISTICS stats = {};
  while (context->GetData(query, &stats, sizeof stats, 0) == S_FALSE) Sleep(1);
  const UINT total = triangles * (twice ? 2 : 1), room = overflow ? 1 : total;
  good &= same("written", stats.NumPrimitivesWritten, room) & same("needed", stats.PrimitivesStorageNeeded, total);
  Target t; Pipeline p("vs_input", nullptr, "ps_color"); if (!p.ok) return false;
  const D3D11_INPUT_ELEMENT_DESC layout[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0}};
  ID3DBlob *code = build("vs_input", "vs_5_0"); ID3D11InputLayout *input = nullptr;
  device->CreateInputLayout(layout, 2, code->GetBufferPointer(), code->GetBufferSize(), &input); code->Release();
  context->IASetInputLayout(input); context->IASetVertexBuffers(0, 1, &so, &stride, &zero);
  context->IASetPrimitiveTopology(gs ? D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST : D3D11_PRIMITIVE_TOPOLOGY_POINTLIST); context->DrawAuto(); t.read();
  if (overflow) good &= same("half", t.count(Black) > 0, 1);
  else if (gs && !strcmp(gs, "gs_dynamic")) good &= rows(t);
  else if (gs) good &= t.quarters(Red, Green, Blue, White);
  else good &= same("points", t.count(Black), Size * Size - 4);
  if (!good) {
    const std::vector<uint32_t> words = contents(so, size);
    for (UINT v = 0; v < 6 && (v + 1) * stride <= size; v++) {
      printf("  vertex %u:", v);
      for (UINT n = 0; n < 8; n++) { float f; memcpy(&f, &words[v * stride / 4 + n], 4); printf(" %g", f); }
      printf("\n");
    }
  }
  release(input); release(query); release(so); return good;
}

/* Views that begin where Metal cannot start a texture. */
bool buffers() {
  ID3DBlob *code = build("cs_buffers", "cs_5_0"); if (!code) return false;
  ID3D11ComputeShader *cs = nullptr; device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs); code->Release();
  uint32_t data[64]; for (uint32_t i = 0; i < 64; i++) data[i] = 100 + i;
  const uint32_t clear[64] = {};
  ID3D11Buffer *source = buffer(sizeof data, D3D11_BIND_SHADER_RESOURCE, data), *target = buffer(sizeof clear, D3D11_BIND_UNORDERED_ACCESS, clear), *other = buffer(sizeof clear, D3D11_BIND_UNORDERED_ACCESS, clear);
  auto srv = [&](DXGI_FORMAT f, UINT first, UINT n) { D3D11_SHADER_RESOURCE_VIEW_DESC d = {}; d.Format = f; d.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; d.Buffer.FirstElement = first; d.Buffer.NumElements = n; ID3D11ShaderResourceView *v = nullptr; device->CreateShaderResourceView(source, &d, &v); return v; };
  auto uav = [&](ID3D11Buffer *b, DXGI_FORMAT f, UINT first, UINT n) { D3D11_UNORDERED_ACCESS_VIEW_DESC d = {}; d.Format = f; d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; d.Buffer.FirstElement = first; d.Buffer.NumElements = n; ID3D11UnorderedAccessView *v = nullptr; device->CreateUnorderedAccessView(b, &d, &v); return v; };
  ID3D11ShaderResourceView *in[2] = {srv(DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 2), srv(DXGI_FORMAT_R32_UINT, 3, 3)};
  ID3D11UnorderedAccessView *out[2] = {uav(target, DXGI_FORMAT_R32_UINT, 1, 60), uav(other, DXGI_FORMAT_R32_FLOAT, 5, 2)};
  context->CSSetShader(cs, nullptr, 0); context->CSSetShaderResources(0, 2, in); context->CSSetUnorderedAccessViews(0, 2, out, nullptr);
  context->Dispatch(1, 1, 1); context->ClearState();
  std::vector<uint32_t> a = contents(target, sizeof clear), b = contents(other, sizeof clear);
  const uint32_t want[11] = {0, 2, 3, 0, 104, 111, 103, 105, 0, 0, 0}; bool good = true; char name[16];
  for (int i = 0; i < 11; i++) { snprintf(name, sizeof name, "word %d", i); good &= same(name, a[i], want[i]); }
  float five = 5; uint32_t bits; memcpy(&bits, &five, 4);
  good &= same("outside", a[61], 0) & same("single", b[6], bits) & same("beyond", b[7], 0);
  for (auto &v : in) release(v); for (auto &v : out) release(v);
  release(source); release(target); release(other); release(cs); return good;
}

} // namespace

int main(int argc, char **argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  compile = (pD3DCompile)(void *)GetProcAddress(LoadLibraryA("d3dcompiler_47.dll"), "D3DCompile");
  make_blob = (decltype(make_blob))(void *)GetProcAddress(GetModuleHandleA("d3dcompiler_47.dll"), "D3DCreateBlob");
  auto create = (PFN_D3D11_CREATE_DEVICE)(void *)GetProcAddress(LoadLibraryA("d3d11.dll"), "D3D11CreateDevice");
  const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  if (!compile || !create || FAILED(create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context))) { puts("NO DEVICE"); return 100; }
  const struct { const char *name; std::function<bool()> run; } cases[] = {
    {"points-to-quads", points_to_quads}, {"instances", instances}, {"dynamic", dynamic}, {"gs-instances", gs_instances},
    {"indirect", [] { return indirect("gs_quad", false); }}, {"indirect-indexed", [] { return indirect("gs_quad", true); }},
    {"indirect-dynamic", [] { return indirect("gs_dynamic", false); }}, {"indirect-dynamic-indexed", [] { return indirect("gs_dynamic", true); }},
    {"restart", [] { return restart(false); }}, {"restart-gs", [] { return restart(true); }}, {"primitive-id", primitive_id},
    {"layers", layers}, {"adjacency", adjacency}, {"winding", winding},
    {"tessellation", [] { return tessellation(nullptr, Blue); }}, {"tessellation-gs", [] { return tessellation("gs_flag", Green); }},
    {"wireframe", [] { return wireframe(false); }}, {"wireframe-gs", [] { return wireframe(true); }},
    {"stream-vs", [] { return stream("vs_points", nullptr, 4, 4, false, false); }}, {"stream-vs-discard", [] { return stream("vs_points", nullptr, 4, 4, false, true); }},
    {"stream-gs", [] { return stream("vs_points", "gs_quad", 4, 8, false, false); }}, {"stream-dynamic", [] { return stream("vs_points", "gs_dynamic", 4, 20, false, true); }},
    {"stream-dynamic-raster", [] { return stream("vs_points", "gs_dynamic", 4, 20, false, false); }}, {"stream-append-static", [] { return stream("vs_points", "gs_quad", 4, 8, true, false); }},
    {"stream-append", [] { return stream("vs_points", "gs_dynamic", 4, 20, true, false); }}, {"stream-unbound", [] { Target t; Pipeline p("vs_points", "gs_dynamic", "ps_color", false, Capture); if (!p.ok) return false;
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST); context->Draw(4, 0); t.read(); return rows(t); }},
    {"stream-overflow", [] { return stream("vs_points", "gs_quad", 4, 8, false, false, true); }},
    {"buffers", buffers}};
  int failures = 0;
  for (const auto &c : cases) {
    bool wanted = argc < 2; for (int i = 1; i < argc; i++) wanted |= !strcmp(argv[i], c.name);
    if (!wanted) continue;
    bool good = c.run(); failures += !good; printf("%s %s\n", good ? "ok    " : "FAILED", c.name);
  }
  printf("RESULT %d failed\n", failures);
  release(context); release(device);
  return failures;
}
