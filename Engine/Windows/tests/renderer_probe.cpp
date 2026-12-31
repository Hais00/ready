// SPDX-License-Identifier: GPL-3.0-only
// One Windows program for every graphics API Ready has to serve:
//   renderer_probe.exe d3d8|d3d9|d3d10|d3d11|d3d12|vulkan [frames] [hidden]
// It draws one triangle, reads the picture back, presents it, and prints which
// libraries answered. The exit code is 0 only if every pixel checked is right.
#define WIN32_LEAN_AND_MEAN
#define INITGUID
#include <windows.h>
#include <psapi.h>
#include <d3d9.h>
#include <d3d10_1.h>
#include <d3d11.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static HWND window;
static unsigned frames = 60;
static const unsigned W = 640, H = 360;

#define CHECK(call) do { HRESULT hr_ = (call); if (FAILED(hr_)) { \
    std::printf("FAILED line %d %08lx %s\n", __LINE__, (unsigned long)hr_, #call); std::fflush(stdout); return 1; } } while (0)
#define NEED(value) do { if (!(value)) { std::printf("FAILED line %d %s\n", __LINE__, #value); std::fflush(stdout); return 1; } } while (0)

template <typename F> static F load(const char *library, const char *name)
{
    HMODULE module = LoadLibraryA(library);
    return module ? reinterpret_cast<F>(reinterpret_cast<void *>(GetProcAddress(module, name))) : nullptr;
}

static void pump()
{
    MSG message;
    while (PeekMessageA(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageA(&message);
}

// Which files are loaded: Wine's own libraries carry "Wine builtin DLL" after the DOS header.
static void report_libraries()
{
    static const char *const names[] = {"d3d8.dll", "d3d9.dll", "d3d10.dll", "d3d10_1.dll", "d3d10core.dll", "d3d11.dll",
                                        "d3d12.dll", "d3d12core.dll", "dxgi.dll", "wined3d.dll", "winevulkan.dll", "winemetal.dll"};
    for (const char *name : names) {
        HMODULE module = GetModuleHandleA(name);
        if (!module) continue;
        char path[MAX_PATH] = "";
        GetModuleFileNameA(module, path, sizeof(path));
        const bool builtin = !std::memcmp(reinterpret_cast<const char *>(module) + 0x40, "Wine builtin DLL", 16);
        std::printf("LIBRARY %s %s %s\n", name, builtin ? "builtin" : "native", path);
    }
}

// The triangle is magenta on the clear colour, which stays in the corners.
static int judge(const char *api, uint32_t middle, uint32_t corner, uint32_t triangle, uint32_t clear)
{
    const bool good = middle == triangle && corner == clear;
    std::printf("PIXELS %s middle=%08x corner=%08x %s\n", api, middle, corner, good ? "ok" : "WRONG");
    std::fflush(stdout);
    return good ? 0 : 1;
}

static ID3DBlob *compile(const char *entry, const char *profile)
{
    static const char source[] =
        "float4 vertex(uint id : SV_VertexID) : SV_Position {\n"
        "  if (id == 0) return float4(-0.75, -0.75, 0, 1);\n"
        "  if (id == 1) return float4(0, 0.75, 0, 1);\n"
        "  return float4(0.75, -0.75, 0, 1);\n"
        "}\n"
        "struct P { float4 p : SV_Position; };\n"
        "[maxvertexcount(3)] void widen(triangle P v[3], inout TriangleStream<P> o) {\n"
        "  for (int i = 0; i < 3; ++i) { P q; q.p = float4(v[i].p.xy * 1.2, v[i].p.zw); o.Append(q); } o.RestartStrip(); }\n"
        "float4 pixel() : SV_Target { return float4(1, 0, 1, 1); }\n"
        "struct T { float4 a : SV_Target0, b : SV_Target1; };\n"
        "T pixels() { T t; t.a = float4(1, 0, 1, 1); t.b = float4(0, 1, 0, 0); return t; }\n";
    auto build = load<HRESULT(WINAPI *)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT,
                                        ID3DBlob **, ID3DBlob **)>("d3dcompiler_47.dll", "D3DCompile");
    ID3DBlob *code = nullptr, *errors = nullptr;
    const HRESULT hr = build ? build(source + 0, sizeof(source) - 1, "probe", nullptr, nullptr, entry, profile, 0, 0, &code, &errors)
                             : E_NOINTERFACE;
    if (FAILED(hr)) std::printf("COMPILE %s %08lx %.300s\n", entry, (unsigned long)hr, errors ? (const char *)errors->GetBufferPointer() : "");
    return FAILED(hr) ? nullptr : code;
}

// --- Direct3D 9 (and 8, whose interfaces the MinGW headers do not have: device creation only) ---
static int run_d3d8()
{
    auto create = load<void *(WINAPI *)(UINT)>("d3d8.dll", "Direct3DCreate8");
    NEED(create);
    void *root = create(220);
    NEED(root);
    // IDirect3D8: 5 = GetAdapterIdentifier, 13 = GetDeviceCaps, 15 = CreateDevice. IDirect3DDevice8: 15 = Present, 36 = Clear.
    void **table = *static_cast<void ***>(root);
    struct { UINT width, height, format, count, samples, effect; HWND window; BOOL windowed, depth; UINT depthFormat, flags, rate, interval; }
        info{W, H, 22 /* X8R8G8B8 */, 1, 0, 1 /* discard */, window, TRUE, FALSE, 0, 0, 0, 0};
    void *device = nullptr;
    CHECK(reinterpret_cast<HRESULT(WINAPI *)(void *, UINT, UINT, HWND, DWORD, void *, void **)>(table[15])(
        root, 0, 1 /* HAL */, window, 0x40 /* hardware vertex processing */, &info, &device));
    void **methods = *static_cast<void ***>(device);
    for (unsigned i = 0; i < frames; ++i) {
        CHECK(reinterpret_cast<HRESULT(WINAPI *)(void *, DWORD, const void *, DWORD, DWORD, float, DWORD)>(methods[36])(
            device, 0, nullptr, 1 /* target */, 0xff204060, 1, 0));
        CHECK(reinterpret_cast<HRESULT(WINAPI *)(void *, const RECT *, const RECT *, HWND, const void *)>(methods[15])(
            device, nullptr, nullptr, nullptr, nullptr));
        pump();
    }
    std::printf("PRESENTED d3d8 %u\n", frames);
    return 0;
}

static int run_d3d9()
{
    auto create = load<IDirect3D9 *(WINAPI *)(UINT)>("d3d9.dll", "Direct3DCreate9");
    NEED(create);
    IDirect3D9 *root = create(D3D_SDK_VERSION);
    NEED(root);
    D3DADAPTER_IDENTIFIER9 id{};
    CHECK(root->GetAdapterIdentifier(0, 0, &id));
    std::printf("ADAPTER %s %04lx:%04lx\n", id.Description, id.VendorId, id.DeviceId);
    D3DPRESENT_PARAMETERS info{};
    info.BackBufferWidth = W, info.BackBufferHeight = H, info.BackBufferFormat = D3DFMT_X8R8G8B8, info.BackBufferCount = 1;
    info.SwapEffect = D3DSWAPEFFECT_DISCARD, info.hDeviceWindow = window, info.Windowed = TRUE;
    info.PresentationInterval = D3DPRESENT_INTERVAL_ONE;
    IDirect3DDevice9 *device = nullptr;
    CHECK(root->CreateDevice(0, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &info, &device));
    struct Vertex { float x, y, z, w; DWORD color; } triangle[] = {
        {W * 0.125f, H * 0.875f, 0, 1, 0xffff00ff}, {W * 0.5f, H * 0.125f, 0, 1, 0xffff00ff}, {W * 0.875f, H * 0.875f, 0, 1, 0xffff00ff}};
    IDirect3DSurface9 *back = nullptr, *copy = nullptr;
    CHECK(device->CreateOffscreenPlainSurface(W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &copy, nullptr));
    for (unsigned i = 0; i < frames; ++i) {
        CHECK(device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff204060, 1, 0));
        CHECK(device->BeginScene());
        CHECK(device->SetRenderState(D3DRS_LIGHTING, FALSE));
        CHECK(device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE));
        CHECK(device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE));
        CHECK(device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, triangle, sizeof(Vertex)));
        CHECK(device->EndScene());
        if (i + 1 == frames) {
            CHECK(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back));
            CHECK(device->GetRenderTargetData(back, copy));
        }
        CHECK(device->Present(nullptr, nullptr, nullptr, nullptr));
        pump();
    }
    std::printf("PRESENTED d3d9 %u\n", frames);
    D3DLOCKED_RECT lock{};
    CHECK(copy->LockRect(&lock, nullptr, D3DLOCK_READONLY));
    const auto at = [&](unsigned x, unsigned y) { return *(const uint32_t *)((const char *)lock.pBits + y * lock.Pitch + x * 4) | 0xff000000u; };
    return judge("d3d9", at(W / 2, H / 2), at(4, 4), 0xffff00ff, 0xff204060);
}

// --- Direct3D 10 and 11: the same calls under two names ---
template <typename Device, typename Context, typename Texture, typename View, typename Desc, typename Map>
static int draw_1x(const char *api, Device *device, Context *context, IDXGISwapChain *swap, Map map, Desc readback)
{
    for (unsigned i = 0; i < frames; ++i) {
        Texture *back = nullptr;
        View *view = nullptr;
        CHECK(swap->GetBuffer(0, __uuidof(Texture), (void **)&back));
        CHECK(device->CreateRenderTargetView(back, nullptr, &view));
        const float clear[] = {0x20 / 255.f, 0x40 / 255.f, 0x60 / 255.f, 1};
        context->ClearRenderTargetView(view, clear);
        context->OMSetRenderTargets(1, &view, nullptr);
        context->Draw(3, 0);
        if (i + 1 == frames) {
            Texture *copy = nullptr;
            CHECK(device->CreateTexture2D(&readback, nullptr, &copy));
            context->CopyResource(copy, back);
            const int wrong = map(copy);
            copy->Release();
            if (wrong) return wrong;
        }
        view->Release();
        back->Release();
        CHECK(swap->Present(1, 0));
        pump();
    }
    std::printf("PRESENTED %s %u\n", api, frames);
    return 0;
}

static DXGI_SWAP_CHAIN_DESC chain_desc()
{
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferDesc.Width = W, desc.BufferDesc.Height = H, desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1, desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, desc.BufferCount = 2;
    desc.OutputWindow = window, desc.Windowed = TRUE, desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    return desc;
}

static int run_d3d10()
{
    auto create = load<HRESULT(WINAPI *)(IDXGIAdapter *, D3D10_DRIVER_TYPE, HMODULE, UINT, D3D10_FEATURE_LEVEL1, UINT, DXGI_SWAP_CHAIN_DESC *,
                                         IDXGISwapChain **, ID3D10Device1 **)>("d3d10_1.dll", "D3D10CreateDeviceAndSwapChain1");
    NEED(create);
    DXGI_SWAP_CHAIN_DESC desc = chain_desc();
    IDXGISwapChain *swap = nullptr;
    ID3D10Device1 *device = nullptr;
    CHECK(create(nullptr, D3D10_DRIVER_TYPE_HARDWARE, nullptr, 0, D3D10_FEATURE_LEVEL_10_1, D3D10_1_SDK_VERSION, &desc, &swap, &device));
    ID3DBlob *vs = compile("vertex", "vs_4_0"), *ps = compile("pixel", "ps_4_0"), *gs = compile("widen", "gs_4_0");
    NEED(vs && ps && gs);
    ID3D10VertexShader *vertex = nullptr;
    ID3D10PixelShader *pixel = nullptr;
    ID3D10GeometryShader *geometry = nullptr;
    CHECK(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), &vertex));
    CHECK(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), &pixel));
    CHECK(device->CreateGeometryShader(gs->GetBufferPointer(), gs->GetBufferSize(), &geometry));
    const D3D10_VIEWPORT area{0, 0, W, H, 0, 1};
    device->RSSetViewports(1, &area);
    device->VSSetShader(vertex);
    device->GSSetShader(geometry);
    device->PSSetShader(pixel);
    device->IASetPrimitiveTopology(D3D10_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D10_TEXTURE2D_DESC read{W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D10_USAGE_STAGING, 0, D3D10_CPU_ACCESS_READ, 0};
    return draw_1x<ID3D10Device1, ID3D10Device1, ID3D10Texture2D, ID3D10RenderTargetView>("d3d10", device, device, swap, [&](ID3D10Texture2D *copy) {
        D3D10_MAPPED_TEXTURE2D data{};
        CHECK(copy->Map(0, D3D10_MAP_READ, 0, &data));
        const auto at = [&](unsigned x, unsigned y) { return *(const uint32_t *)((const char *)data.pData + y * data.RowPitch + x * 4); };
        const int wrong = judge("d3d10+gs", at(W / 2, H / 2), at(4, 4), 0xffff00ff, 0xff604020);
        copy->Unmap(0);
        return wrong;
    }, read);
}

static int run_d3d11()
{
    auto create = load<PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN>("d3d11.dll", "D3D11CreateDeviceAndSwapChain");
    NEED(create);
    DXGI_SWAP_CHAIN_DESC desc = chain_desc();
    IDXGISwapChain *swap = nullptr;
    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *context = nullptr;
    D3D_FEATURE_LEVEL level{};
    const D3D_FEATURE_LEVEL wanted[] = {D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    CHECK(create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, wanted, 6, D3D11_SDK_VERSION, &desc, &swap, &device, &level, &context));
    IDXGIDevice *dxgi = nullptr;
    IDXGIAdapter *adapter = nullptr;
    DXGI_ADAPTER_DESC about{};
    CHECK(device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi));
    CHECK(dxgi->GetAdapter(&adapter));
    CHECK(adapter->GetDesc(&about));
    std::printf("ADAPTER %ls %04x:%04x level=%04x\n", about.Description, about.VendorId, about.DeviceId, level);
    ID3DBlob *vs = compile("vertex", "vs_5_0"), *ps = compile("pixel", "ps_5_0"), *gs = compile("widen", "gs_5_0");
    NEED(vs && ps && gs);
    ID3D11VertexShader *vertex = nullptr;
    ID3D11PixelShader *pixel = nullptr;
    ID3D11GeometryShader *geometry = nullptr;
    CHECK(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vertex));
    CHECK(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &pixel));
    CHECK(device->CreateGeometryShader(gs->GetBufferPointer(), gs->GetBufferSize(), nullptr, &geometry));
    const D3D11_VIEWPORT area{0, 0, (float)W, (float)H, 0, 1};
    context->RSSetViewports(1, &area);
    context->VSSetShader(vertex, nullptr, 0);
    context->GSSetShader(geometry, nullptr, 0);
    context->PSSetShader(pixel, nullptr, 0);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D11_TEXTURE2D_DESC read{W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
    return draw_1x<ID3D11Device, ID3D11DeviceContext, ID3D11Texture2D, ID3D11RenderTargetView>("d3d11", device, context, swap, [&](ID3D11Texture2D *copy) {
        D3D11_MAPPED_SUBRESOURCE data{};
        CHECK(context->Map(copy, 0, D3D11_MAP_READ, 0, &data));
        const auto at = [&](unsigned x, unsigned y) { return *(const uint32_t *)((const char *)data.pData + y * data.RowPitch + x * 4); };
        const int wrong = judge("d3d11+gs", at(W / 2, H / 2), at(4, 4), 0xffff00ff, 0xff604020);
        context->Unmap(copy, 0);
        return wrong;
    }, read);
}

// --- Direct3D 12 ---
static int run_d3d12()
{
    auto factory2 = load<HRESULT(WINAPI *)(UINT, REFIID, void **)>("dxgi.dll", "CreateDXGIFactory2");
    auto create = load<PFN_D3D12_CREATE_DEVICE>("d3d12.dll", "D3D12CreateDevice");
    auto serialize = load<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>("d3d12.dll", "D3D12SerializeRootSignature");
    NEED(factory2 && create && serialize);
    IDXGIFactory4 *factory = nullptr;
    IDXGIAdapter1 *adapter = nullptr;
    CHECK(factory2(0, __uuidof(IDXGIFactory4), (void **)&factory));
    CHECK(factory->EnumAdapters1(0, &adapter));
    DXGI_ADAPTER_DESC1 about{};
    CHECK(adapter->GetDesc1(&about));
    ID3D12Device *device = nullptr;
    CHECK(create(adapter, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&device));
    const D3D_FEATURE_LEVEL wanted[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_12_1};
    D3D12_FEATURE_DATA_FEATURE_LEVELS levels{4, wanted, D3D_FEATURE_LEVEL_11_0};
    CHECK(device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels)));
    D3D12_FEATURE_DATA_SHADER_MODEL model{(D3D_SHADER_MODEL)0x66};
    while (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model))) && model.HighestShaderModel > 0x51)
        model.HighestShaderModel = (D3D_SHADER_MODEL)(model.HighestShaderModel == 0x60 ? 0x51 : model.HighestShaderModel - 1);
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)));
    std::printf("ADAPTER %ls %04x:%04x level=%04x model=%02x binding=%d tiled=%d typed=%d\n", about.Description, about.VendorId, about.DeviceId,
                levels.MaxSupportedFeatureLevel, model.HighestShaderModel, options.ResourceBindingTier, options.TiledResourcesTier,
                options.TypedUAVLoadAdditionalFormats);
    std::fflush(stdout);
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ID3D12CommandQueue *queue = nullptr;
    CHECK(device->CreateCommandQueue(&queueDesc, __uuidof(ID3D12CommandQueue), (void **)&queue));
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = W, desc.Height = H, desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM, desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, desc.BufferCount = 2, desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1 *first = nullptr;
    IDXGISwapChain3 *swap = nullptr;
    CHECK(factory->CreateSwapChainForHwnd(queue, window, &desc, nullptr, nullptr, &first));
    CHECK(first->QueryInterface(__uuidof(IDXGISwapChain3), (void **)&swap));
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    ID3DBlob *blob = nullptr, *errors = nullptr, *vs = compile("vertex", "vs_5_0"), *ps = compile("pixels", "ps_5_0");
    CHECK(serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors));
    NEED(vs && ps);
    ID3D12RootSignature *root = nullptr;
    CHECK(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), (void **)&root));
    D3D12_GRAPHICS_PIPELINE_STATE_DESC state{};
    state.pRootSignature = root;
    state.VS = {vs->GetBufferPointer(), vs->GetBufferSize()}, state.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    state.BlendState.RenderTarget[0].RenderTargetWriteMask = 15;
    state.SampleMask = ~0u, state.SampleDesc.Count = 1;
    state.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID, state.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    state.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    // Direct3D 12 lets a command list bind less than the pipeline declares: here neither the second target nor the depth.
    state.BlendState.RenderTarget[1].RenderTargetWriteMask = 15;
    state.NumRenderTargets = 2, state.RTVFormats[0] = desc.Format, state.RTVFormats[1] = DXGI_FORMAT_R32G32B32A32_FLOAT;
    state.DSVFormat = DXGI_FORMAT_D32_FLOAT, state.DepthStencilState = {TRUE, D3D12_DEPTH_WRITE_MASK_ALL, D3D12_COMPARISON_FUNC_LESS};
    ID3D12PipelineState *pipeline = nullptr;
    CHECK(device->CreateGraphicsPipelineState(&state, __uuidof(ID3D12PipelineState), (void **)&pipeline));
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ID3D12DescriptorHeap *heap = nullptr;
    CHECK(device->CreateDescriptorHeap(&heapDesc, __uuidof(ID3D12DescriptorHeap), (void **)&heap));
    D3D12_CPU_DESCRIPTOR_HANDLE start;
    start = heap->GetCPUDescriptorHandleForHeapStart();
    const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    ID3D12Resource *buffers[2]{}, *read = nullptr;
    for (UINT i = 0; i < 2; ++i) {
        CHECK(swap->GetBuffer(i, __uuidof(ID3D12Resource), (void **)&buffers[i]));
        D3D12_CPU_DESCRIPTOR_HANDLE at{start.ptr + i * step};
        device->CreateRenderTargetView(buffers[i], nullptr, at);
    }
    const UINT pitch = (W * 4 + 255) & ~255u;
    D3D12_HEAP_PROPERTIES readHeap{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    D3D12_RESOURCE_DESC readDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, (UINT64)pitch * H, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    CHECK(device->CreateCommittedResource(&readHeap, D3D12_HEAP_FLAG_NONE, &readDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          __uuidof(ID3D12Resource), (void **)&read));
    ID3D12CommandAllocator *allocator = nullptr;
    ID3D12GraphicsCommandList *list = nullptr;
    ID3D12Fence *fence = nullptr;
    CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&allocator));
    CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, pipeline, __uuidof(ID3D12GraphicsCommandList), (void **)&list));
    CHECK(list->Close());
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence));
    HANDLE event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    for (unsigned i = 0; i < frames; ++i) {
        const UINT index = swap->GetCurrentBackBufferIndex();
        CHECK(allocator->Reset());
        CHECK(list->Reset(allocator, pipeline));
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition = {buffers[index], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PRESENT,
                              D3D12_RESOURCE_STATE_RENDER_TARGET};
        list->ResourceBarrier(1, &barrier);
        D3D12_CPU_DESCRIPTOR_HANDLE target{start.ptr + index * step};
        const float clear[] = {0x20 / 255.f, 0x40 / 255.f, 0x60 / 255.f, 1};
        const D3D12_VIEWPORT area{0, 0, (float)W, (float)H, 0, 1};
        const D3D12_RECT cut{0, 0, (LONG)W, (LONG)H};
        list->ClearRenderTargetView(target, clear, 0, nullptr);
        list->OMSetRenderTargets(1, &target, FALSE, nullptr);
        list->SetGraphicsRootSignature(root);
        list->RSSetViewports(1, &area);
        list->RSSetScissorRects(1, &cut);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3, 1, 0, 0);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET, barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &barrier);
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.pResource = buffers[index], from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.pResource = read, to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint.Footprint = {desc.Format, W, H, 1, pitch};
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE, barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        list->ResourceBarrier(1, &barrier);
        CHECK(list->Close());
        ID3D12CommandList *work = list;
        queue->ExecuteCommandLists(1, &work);
        CHECK(swap->Present(1, 0));
        CHECK(queue->Signal(fence, i + 1));
        CHECK(fence->SetEventOnCompletion(i + 1, event));
        NEED(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
        pump();
    }
    std::printf("PRESENTED d3d12 %u\n", frames);
    const char *data = nullptr;
    CHECK(read->Map(0, nullptr, (void **)&data));
    const auto at = [&](unsigned x, unsigned y) { return *(const uint32_t *)(data + y * pitch + x * 4); };
    return judge("d3d12", at(W / 2, H / 2), at(4, 4), 0xffff00ff, 0xff604020);
}

// --- Vulkan: instance, device and its name. The Direct3D layers exercise the rest. ---
static int run_vulkan()
{
    using Function = void(WINAPI *)();
    auto get = load<Function(WINAPI *)(void *, const char *)>("vulkan-1.dll", "vkGetInstanceProcAddr");
    NEED(get);
    struct { int type; const void *next; const char *app; uint32_t appVersion; const char *engine; uint32_t engineVersion, api; }
        application{0, nullptr, "renderer_probe", 1, "probe", 1, (1u << 22) | (3u << 12)};
    struct { int type; const void *next; uint32_t flags; const void *application; uint32_t layers; const char *const *layerNames;
             uint32_t extensions; const char *const *extensionNames; } info{1, nullptr, 0, &application, 0, nullptr, 0, nullptr};
    void *instance = nullptr;
    auto create = reinterpret_cast<int(WINAPI *)(const void *, const void *, void **)>(get(nullptr, "vkCreateInstance"));
    NEED(create);
    const int made = create(&info, nullptr, &instance);
    if (made) { std::printf("FAILED vkCreateInstance %d\n", made); return 1; }
    auto list = reinterpret_cast<int(WINAPI *)(void *, uint32_t *, void **)>(get(instance, "vkEnumeratePhysicalDevices"));
    auto about = reinterpret_cast<void(WINAPI *)(void *, void *)>(get(instance, "vkGetPhysicalDeviceProperties"));
    uint32_t count = 8;
    void *devices[8]{};
    const int listed = list(instance, &count, devices);
    std::printf("VULKAN devices=%u result=%d\n", count, listed);
    NEED(count);
    for (uint32_t i = 0; i < count; ++i) {
        alignas(16) char data[4096]{};
        about(devices[i], data);
        const uint32_t *head = (const uint32_t *)data;
        std::printf("ADAPTER %s %04x:%04x api=%u.%u.%u\n", data + 20, head[2], head[3], head[0] >> 22, head[0] >> 12 & 1023, head[0] & 4095);
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *api = argc > 1 ? argv[1] : "";
    if (argc > 2) frames = (unsigned)std::atoi(argv[2]);
    if (!frames) frames = 1;
    const bool hidden = argc > 3 && !std::strcmp(argv[3], "hidden");
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("PROBE %s %u-bit\n", api, (unsigned)sizeof(void *) * 8);
    window = CreateWindowA("STATIC", "Ready renderer probe", WS_POPUP | (hidden ? 0 : WS_VISIBLE), 0, 0, W, H, nullptr, nullptr,
                           GetModuleHandleA(nullptr), nullptr);
    if (!window) return 2;
    const struct { const char *name; int (*run)(); } probes[] = {
        {"d3d8", run_d3d8}, {"d3d9", run_d3d9}, {"d3d10", run_d3d10}, {"d3d11", run_d3d11}, {"d3d12", run_d3d12}, {"vulkan", run_vulkan}};
    for (const auto &probe : probes)
        if (!std::strcmp(api, probe.name)) {
            const int result = probe.run();
            report_libraries();
            std::printf("RESULT %s %s\n", api, result ? "FAILED" : "PASSED");
            std::fflush(stdout);
            ExitProcess((UINT)result);
        }
    return 3;
}
