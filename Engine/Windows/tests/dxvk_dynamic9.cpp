// SPDX-License-Identifier: GPL-3.0-only
// Build once for D3D9 and once with -DTEST_D3D8 for D3D8. No Present or store.
#include <windows.h>
#ifdef TEST_D3D8
#include <d3d8.h>
using Api = IDirect3D8;
using Device = IDirect3DDevice8;
using VertexBuffer = IDirect3DVertexBuffer8;
using IndexBuffer = IDirect3DIndexBuffer8;
using Surface = IDirect3DSurface8;
using Pointer = BYTE*;
constexpr unsigned version = 8;
#else
#include <d3d9.h>
using Api = IDirect3D9;
using Device = IDirect3DDevice9;
using VertexBuffer = IDirect3DVertexBuffer9;
using IndexBuffer = IDirect3DIndexBuffer9;
using Surface = IDirect3DSurface9;
using Pointer = void*;
constexpr unsigned version = 9;
#endif
#include <cstdint>
#include <cstdlib>
#include <string>
#include <cstdio>
#include <cstring>

#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    std::fprintf(out, "FAIL line %d %s HRESULT %08lx\n", __LINE__, #call, hr); return 1; } } while (0)

struct Vertex { float x, y, z, rhw; DWORD colour; };

int main(int argc, char** argv) {
    FILE* out = argc > 1 ? std::fopen(argv[1], "w") : stdout;
    if (!out) return 2;
    std::setvbuf(out, nullptr, _IONBF, 0);

    // A headless Wine host has no window surface. This only affects
    // the probe process and preserves the caller's upload setting.
    std::string config;
    if (const char* prior = std::getenv("DXVK_CONFIG")) config = std::string(prior) + ";";
    config += "d3d9.deferSurfaceCreation=True";
    if (!SetEnvironmentVariableA("DXVK_CONFIG", config.c_str())) return 2;
    auto module = LoadLibraryA(version == 8 ? "d3d8.dll" : "d3d9.dll");
    auto create = reinterpret_cast<Api* (WINAPI*)(UINT)>(
        GetProcAddress(module, version == 8 ? "Direct3DCreate8" : "Direct3DCreate9"));
    auto api = create ? create(D3D_SDK_VERSION) : nullptr;
    if (!api) { std::fprintf(out, "FAIL D3D%u init\n", version); return 1; }

    constexpr UINT edge = 128, columns = 16, tile = edge / columns;
    constexpr DWORD fvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE;
    constexpr DWORD flags = D3DUSAGE_WRITEONLY | D3DUSAGE_DYNAMIC;
    auto window = GetDesktopWindow();
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.hDeviceWindow = window;
    pp.BackBufferWidth = pp.BackBufferHeight = edge;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    Device* d = nullptr;
    CHECK(api->CreateDevice(0, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &d));
    std::fprintf(out, "D3D%u %u-bit device created\n", version, unsigned(sizeof(void*) * 8));
    VertexBuffer* vb = nullptr;
    IndexBuffer* ib = nullptr;
    Surface* target = nullptr;
#ifdef TEST_D3D8
    CHECK(d->CreateVertexBuffer(4096, flags, fvf, D3DPOOL_DEFAULT, &vb));
    CHECK(d->CreateIndexBuffer(4096, flags, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib));
    CHECK(d->CreateRenderTarget(edge, edge, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, TRUE, &target));
    CHECK(d->SetRenderTarget(target, nullptr));
    CHECK(d->SetVertexShader(fvf));
#else
    CHECK(d->CreateVertexBuffer(4096, flags, fvf, D3DPOOL_DEFAULT, &vb, nullptr));
    CHECK(d->CreateIndexBuffer(4096, flags, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, nullptr));
    CHECK(d->CreateRenderTarget(edge, edge, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, TRUE, &target, nullptr));
    CHECK(d->SetRenderTarget(0, target));
    CHECK(d->SetFVF(fvf));
#endif
    CHECK(d->SetRenderState(D3DRS_ZENABLE, FALSE));
    CHECK(d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE));
    CHECK(d->SetRenderState(D3DRS_LIGHTING, FALSE));
    CHECK(d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1));
    CHECK(d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE));
    CHECK(d->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0));
    CHECK(d->BeginScene());
    DWORD expected[columns * columns];
    for (UINT i = 0; i < columns * columns; i++) {
        DWORD c = expected[i] = 0xff000000u | ((i * 0x5ca775u + 17u) & 0x00ffffffu);
        float x = float((i % columns) * tile) - 0.5f, y = float((i / columns) * tile) - 0.5f;
        Vertex v[] = {{x,y,0,1,c}, {x+tile,y,0,1,c}, {x,y+tile,0,1,c}, {x+tile,y+tile,0,1,c}};
        uint16_t indices[] = {0, 1, 2, 2, 1, 3};
        if (i >= columns * columns / 2) {
            if (i & 1)
                CHECK(d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(Vertex)));
            else
                CHECK(d->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, 4, 2, indices, D3DFMT_INDEX16, v, sizeof(Vertex)));
            continue;
        }
        // Each row starts with a non-zero DISCARD offset. The final
        // append fills the untouched gap at the start of the buffer.
        UINT slot = (i + 1) % columns;
        DWORD lock = i % columns ? D3DLOCK_NOOVERWRITE : D3DLOCK_DISCARD;
        Pointer data;
        CHECK(vb->Lock(slot * sizeof(v), sizeof(v), &data, lock));
        std::memcpy(data, v, sizeof(v));
        CHECK(vb->Unlock());
        for (auto& index : indices) index += uint16_t(4 * slot);
        CHECK(ib->Lock(slot * sizeof(indices), sizeof(indices), &data, lock));
        std::memcpy(data, indices, sizeof(indices));
        CHECK(ib->Unlock());
#ifdef TEST_D3D8
        CHECK(d->SetStreamSource(0, vb, sizeof(Vertex)));
        CHECK(d->SetIndices(ib, 0));
        CHECK(d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 4 * slot, 4, 6 * slot, 2));
#else
        CHECK(d->SetStreamSource(0, vb, 0, sizeof(Vertex)));
        CHECK(d->SetIndices(ib));
        CHECK(d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 4 * slot, 4, 6 * slot, 2));
#endif
    }
    CHECK(d->EndScene());
    D3DLOCKED_RECT pixels;
    CHECK(target->LockRect(&pixels, nullptr, D3DLOCK_READONLY));
    for (UINT i = 0; i < columns * columns; i++) {
        auto y = (i / columns) * tile + tile / 2;
        auto x = (i % columns) * tile + tile / 2;
        auto row = static_cast<const BYTE*>(pixels.pBits) + y * pixels.Pitch;
        auto c = reinterpret_cast<const DWORD*>(row)[x];
        if ((c ^ expected[i]) & 0xffffffu) {
            std::fprintf(out, "FAIL tile %u got %08lx expected %08lx\n", i, c, expected[i]);
            return 1;
        }
    }
    CHECK(target->UnlockRect());
    ib->Release();
    vb->Release();
    target->Release();
    d->Release();
    api->Release();
    std::fprintf(out, "PASS D3D%u 256 tiles, DISCARD, NOOVERWRITE, non-monotone append and UP\n", version);
    return 0;
}
