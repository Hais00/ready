// SPDX-License-Identifier: GPL-3.0-only
#define COBJMACROS
#include <d3d11.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef READY_GUEST_TIMING
static int compare_ticks(const void *a, const void *b) {
    const LONGLONG lhs = *(const LONGLONG *)a, rhs = *(const LONGLONG *)b;
    return (lhs > rhs) - (lhs < rhs);
}
#endif
#ifdef READY_DRAW
#include "draw_probe.h"
#endif

#ifdef READY_INPUT
static unsigned keys, buttons;
static int click_x = -1, click_y = -1;
static LRESULT CALLBACK receive_input(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_KEYDOWN && w == 'A') keys |= 1;
    if (message == WM_KEYUP && w == 'A') keys |= 2;
    if (message == WM_LBUTTONDOWN) {
        buttons |= 1;
        click_x = (short)LOWORD(l);
        click_y = (short)HIWORD(l);
    }
    if (message == WM_LBUTTONUP) buttons |= 2;
    return DefWindowProcA(window, message, w, l);
}
#endif

#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    fprintf(stderr, #call " failed %08lx\n", hr); return 1; } } while (0)

int main(int argc, char **argv) {
    if (argc != 3 || strcmp(argv[1], "two words") || strcmp(argv[2], "a$b")) return 3;
#ifdef READY_INPUT
    WNDCLASSA input = {.lpfnWndProc = receive_input, .hInstance = GetModuleHandleA(NULL),
        .lpszClassName = "ReadyD3D11Input"};
    if (!RegisterClassA(&input)) return 2;
    HWND window = CreateWindowA(input.lpszClassName, "Ready D3D11 test", WS_POPUP | WS_VISIBLE,
                                0, 0, 640, 360, NULL, NULL, input.hInstance, NULL);
#else
    HWND window = CreateWindowA("STATIC", "Ready D3D11 test", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                0, 0, 640, 360, NULL, NULL, NULL, NULL);
#endif
    if (!window) return 2;
    DXGI_SWAP_CHAIN_DESC desc = {
        .BufferDesc = {.Width = 640, .Height = 360, .Format = DXGI_FORMAT_R8G8B8A8_UNORM},
        .SampleDesc = {.Count = 1}, .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
        .BufferCount = 2, .OutputWindow = window, .Windowed = TRUE,
        .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD
    };
    IDXGISwapChain *swap;
    ID3D11Device *device;
    ID3D11DeviceContext *ctx;
    D3D_FEATURE_LEVEL level;
    CHECK(D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0,
                                         D3D11_SDK_VERSION, &desc, &swap, &device, &level, &ctx));
    IDXGIDevice *dxgi;
    IDXGIAdapter *adapter;
    DXGI_ADAPTER_DESC gpu;
    CHECK(ID3D11Device_QueryInterface(device, &IID_IDXGIDevice, (void **)&dxgi));
    CHECK(IDXGIDevice_GetAdapter(dxgi, &adapter));
    CHECK(IDXGIAdapter_GetDesc(adapter, &gpu));
    printf("Adapter=%ls level=%x\n", gpu.Description, level);
    printf("READY_DXGI_ADAPTER gpu=%04x:%04x\n", gpu.VendorId, gpu.DeviceId);
    fflush(stdout);
    ID3D11Texture2D *buffer;
    ID3D11RenderTargetView *target;
    CHECK(IDXGISwapChain_GetBuffer(swap, 0, &IID_ID3D11Texture2D, (void **)&buffer));
    CHECK(ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)buffer, NULL, &target));
#ifdef READY_DRAW
    ID3DBlob *vertexCode = NULL, *pixelCode = NULL;
    CHECK(compile_probe("vertex", "vs_5_0", &vertexCode));
    CHECK(compile_probe("pixel", "ps_5_0", &pixelCode));
    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    CHECK(ID3D11Device_CreateVertexShader(device, ID3D10Blob_GetBufferPointer(vertexCode),
        ID3D10Blob_GetBufferSize(vertexCode), NULL, &vs));
    CHECK(ID3D11Device_CreatePixelShader(device, ID3D10Blob_GetBufferPointer(pixelCode),
        ID3D10Blob_GetBufferSize(pixelCode), NULL, &ps));
    ID3D10Blob_Release(pixelCode);
    ID3D10Blob_Release(vertexCode);
    D3D11_RASTERIZER_DESC raster = {.FillMode = D3D11_FILL_SOLID, .CullMode = D3D11_CULL_NONE, .DepthClipEnable = TRUE};
    ID3D11RasterizerState *state = NULL;
    CHECK(ID3D11Device_CreateRasterizerState(device, &raster, &state));
    ID3D11DeviceContext_RSSetState(ctx, state);
    ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D11_TEXTURE2D_DESC sample = {.Width = 2, .Height = 1, .MipLevels = 1, .ArraySize = 1,
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0}, .Usage = D3D11_USAGE_STAGING,
        .CPUAccessFlags = D3D11_CPU_ACCESS_READ};
    ID3D11Texture2D *readback = NULL;
    CHECK(ID3D11Device_CreateTexture2D(device, &sample, NULL, &readback));
    D3D11_VIEWPORT viewport = {0, 0, 640, 360, 0, 1};
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &viewport);
#ifdef READY_TEXTURE
    D3D11_TEXTURE2D_DESC paint = {.Width = 2, .Height = 2, .MipLevels = 1, .ArraySize = 1,
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0}, .Usage = D3D11_USAGE_DEFAULT,
        .BindFlags = D3D11_BIND_SHADER_RESOURCE};
    ID3D11Texture2D *texture = NULL;
    ID3D11ShaderResourceView *view = NULL;
    ID3D11SamplerState *sampler = NULL;
    D3D11_SAMPLER_DESC nearest = {.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT,
        .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
        .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP, .MaxAnisotropy = 1, .ComparisonFunc = D3D11_COMPARISON_NEVER};
    CHECK(ID3D11Device_CreateTexture2D(device, &paint, NULL, &texture));
    CHECK(ID3D11Device_CreateShaderResourceView(device, (ID3D11Resource *)texture, NULL, &view));
    CHECK(ID3D11Device_CreateSamplerState(device, &nearest, &sampler));
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &sampler);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &view);
#endif
#endif
#ifdef READY_GUEST_TIMING
    LARGE_INTEGER frequency, times[120];
    if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0) return 8;
#endif
    for (int i = 0; i < 120; ++i) {
        MSG msg;
        while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
#ifdef READY_DRAW
        const float rgba[4] = {0, 0, (float)(i & 1), 1};
#else
        const float rgba[4] = {0.1f, 0.4f, i / 120.f, 1.f};
#endif
        ID3D11DeviceContext_ClearRenderTargetView(ctx, target, rgba);
#ifdef READY_DRAW
#ifdef READY_TEXTURE
        const UINT texels[] = {0xff000000, 0xff0000ff, 0xff00ff00, probe_color(i)};
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)texture, 0, NULL, texels, 8, 16);
#endif
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &target, NULL);
        ID3D11DeviceContext_Draw(ctx, 3, 0);
        if (sample_frame(i)) {
            D3D11_BOX middle = {320, 180, 0, 321, 181, 1};
            D3D11_BOX corner = {0, 0, 0, 1, 1, 1};
            ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)readback, 0, 0, 0, 0,
                (ID3D11Resource *)buffer, 0, &middle);
            ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)readback, 0, 1, 0, 0,
                (ID3D11Resource *)buffer, 0, &corner);
            D3D11_MAPPED_SUBRESOURCE mapped;
            CHECK(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)readback, 0, D3D11_MAP_READ, 0, &mapped));
            const UINT *pixels = (const UINT *)mapped.pData;
            int valid = pixels[0] == probe_color(i) && pixels[1] == (i & 1 ? 0xffff0000 : 0xff000000);
            printf("READY_D3D11_PIXELS frame=%d center=%08x corner=%08x\n", i, pixels[0], pixels[1]);
            fflush(stdout);
            ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)readback, 0);
            if (!valid) return 7;
        }
#endif
        CHECK(IDXGISwapChain_Present(swap, 1, 0));
#ifdef READY_GUEST_TIMING
        if (!QueryPerformanceCounter(&times[i])) return 8;
#endif
#if !defined(READY_DRAW) || defined(READY_INPUT_PACING)
        // Give the AppKit input fixture time for its overlay round trip.
        Sleep(12);
#endif
    }
    puts("READY_D3D11_PRESENT=120");
#ifdef READY_INPUT
    printf("READY_D3D11_INPUT keys=%u buttons=%u x=%d y=%d\n", keys, buttons, click_x, click_y);
    fflush(stdout);
    const int input_ok = keys == 3 && buttons == 3 && abs(click_x - 320) <= 1 && abs(click_y - 180) <= 1;
#endif
#ifdef READY_GUEST_TIMING
    LONGLONG deltas[119];
    for (int i = 0; i < 119; i++)
        deltas[i] = (times[i + 1].QuadPart - times[i].QuadPart) * 1000000 / frequency.QuadPart;
    qsort(deltas, 119, sizeof(deltas[0]), compare_ticks);
    printf("READY_D3D11_TIMING intervals=119 elapsed_us=%lld p50_us=%lld p90_us=%lld max_us=%lld\n",
           (times[119].QuadPart - times[0].QuadPart) * 1000000 / frequency.QuadPart,
           deltas[59], deltas[107], deltas[118]);
#endif
#ifdef READY_DRAW
    ID3D11DeviceContext_ClearState(ctx);
#ifdef READY_TEXTURE
    ID3D11SamplerState_Release(sampler);
    ID3D11ShaderResourceView_Release(view);
    ID3D11Texture2D_Release(texture);
#endif
    ID3D11Texture2D_Release(readback);
    ID3D11RasterizerState_Release(state);
    ID3D11PixelShader_Release(ps);
    ID3D11VertexShader_Release(vs);
#endif
    ID3D11RenderTargetView_Release(target);
    ID3D11Texture2D_Release(buffer);
    IDXGIAdapter_Release(adapter);
    IDXGIDevice_Release(dxgi);
    IDXGISwapChain_Release(swap);
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(device);
    DestroyWindow(window);
#ifdef READY_INPUT
    if (!input_ok) return 9;
#endif
    return 0;
}
