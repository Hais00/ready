// SPDX-License-Identifier: GPL-3.0-only
// Off-screen D3D11 probe. Run dxvk_dynamic.exe [OUTPUT] with and without
// DXVK_CONFIG=dxvk.enableDynamicBufferUploads=False. See the build guide.
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3d10.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;
static FILE* logFile;
static ComPtr<ID3D11Device> device;
static ComPtr<ID3D11DeviceContext> context;
static uint64_t checked;

static void check(HRESULT hr, const char* text, int line) {
    if (FAILED(hr)) {
        std::fprintf(logFile, "FAIL line %d %s HRESULT %08lx\n", line, text, hr);
        std::exit(1);
    }
}
#define CHECK(call) check((call), #call, __LINE__)

static ComPtr<ID3D11Buffer> buffer(UINT bytes, D3D11_USAGE usage, UINT bind = 0, UINT misc = 0) {
    D3D11_BUFFER_DESC desc = {};
    desc.ByteWidth = bytes;
    desc.Usage = usage;
    desc.BindFlags = bind;
    desc.MiscFlags = misc;
    if (usage == D3D11_USAGE_DYNAMIC) desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (usage == D3D11_USAGE_STAGING) desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (misc & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) desc.StructureByteStride = 4;
    ComPtr<ID3D11Buffer> result;
    CHECK(device->CreateBuffer(&desc, nullptr, &result));
    return result;
}

static void* map(ID3D11DeviceContext* ctx, ID3D11Buffer* b, D3D11_MAP mode) {
    D3D11_MAPPED_SUBRESOURCE sr = {};
    CHECK(ctx->Map(b, 0, mode, 0, &sr));
    return sr.pData;
}

static void compare(ID3D11Buffer* staging, const void* bytes, UINT count) {
    auto got = static_cast<const uint8_t*>(map(context.Get(), staging, D3D11_MAP_READ));
    auto expected = static_cast<const uint8_t*>(bytes);
    if (std::memcmp(got, expected, count)) {
        UINT i = 0;
        while (i < count && got[i] == expected[i]) ++i;
        std::fprintf(logFile, "FAIL after %llu bytes, offset %u of %u, got %02x expected %02x\n",
                     static_cast<unsigned long long>(checked), i, count, got[i], expected[i]);
        std::exit(1);
    }
    context->Unmap(staging, 0);
    checked += count;
}

static void copyRange(ID3D11Buffer* dst, UINT offset, ID3D11Buffer* src, UINT size) {
    D3D11_BOX box = {0, 0, 0, size, 1, 1};
    context->CopySubresourceRegion(dst, 0, offset, 0, 0, src, 0, &box);
}

static void mappings() {
    // An implicit submit can take place while an application holds a map.
    // Two simultaneous maps also check that Unmap commits the right buffer.
    constexpr UINT n = 4099;
    auto a = buffer(n, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER);
    auto b = buffer(n, D3D11_USAGE_DYNAMIC, D3D11_BIND_INDEX_BUFFER);
    auto read = buffer(n, D3D11_USAGE_STAGING);
    auto prefix = buffer(64, D3D11_USAGE_STAGING);
    std::vector<uint8_t> expected(n, 0x37);
    std::vector<uint8_t> other(n, 0xa2);
    auto pa = static_cast<uint8_t*>(map(context.Get(), a.Get(), D3D11_MAP_WRITE_DISCARD));
    auto pb = map(context.Get(), b.Get(), D3D11_MAP_WRITE_DISCARD);
    std::memcpy(pa, expected.data(), 16);
    std::memcpy(pb, other.data(), n);
    context->Unmap(b.Get(), 0);
    context->CopyResource(read.Get(), b.Get());
    context->Flush();
    compare(read.Get(), other.data(), n);
    std::memcpy(pa + 16, expected.data() + 16, n - 16);
    context->Unmap(a.Get(), 0);
    copyRange(prefix.Get(), 0, a.Get(), 64);
    pa = static_cast<uint8_t*>(map(context.Get(), a.Get(), D3D11_MAP_WRITE_NO_OVERWRITE));
    std::memset(pa + 65, 0x9a, n - 68);
    context->Unmap(a.Get(), 0);
    std::memset(expected.data() + 65, 0x9a, n - 68);
    context->CopyResource(read.Get(), a.Get());
    compare(prefix.Get(), expected.data(), 64);
    compare(read.Get(), expected.data(), n);

    // Copy to an existing dynamic generation, then append. Restoring a stale
    // CPU snapshot here loses the bytes just written by the device.
    copyRange(b.Get(), 0, a.Get(), 64);
    pb = map(context.Get(), b.Get(), D3D11_MAP_WRITE_NO_OVERWRITE);
    std::memset(static_cast<uint8_t*>(pb) + n - 7, 0x4c, 7);
    context->Unmap(b.Get(), 0);
    std::memcpy(other.data(), expected.data(), 64);
    std::memset(other.data() + n - 7, 0x4c, 7);
    context->CopyResource(read.Get(), b.Get());
    compare(read.Get(), other.data(), n);

    auto oversized = buffer((4u << 20) + 1, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER);
    auto large = map(context.Get(), oversized.Get(), D3D11_MAP_WRITE_DISCARD);
    std::memset(large, 0x37, 64);
    context->Unmap(oversized.Get(), 0);
    copyRange(prefix.Get(), 0, oversized.Get(), 64);
    oversized.Reset();
    compare(prefix.Get(), expected.data(), 64);
    std::fprintf(logFile, "PASS discard, flush while mapped, no-overwrite, readback and size fallback\n");
}

static void replay() {
    constexpr UINT n = 1024;
    auto a = buffer(n, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER);
    auto read = buffer(n, D3D11_USAGE_STAGING);
    std::vector<uint8_t> expected(n, 0x38);
    std::memset(expected.data() + n / 2, 0xd8, n / 2);
    ComPtr<ID3D11DeviceContext> deferred;
    ComPtr<ID3D11CommandList> list;
    CHECK(device->CreateDeferredContext(0, &deferred));
    auto p = map(deferred.Get(), a.Get(), D3D11_MAP_WRITE_DISCARD);
    std::memset(p, 0x38, n / 2);
    deferred->Unmap(a.Get(), 0);
    p = map(deferred.Get(), a.Get(), D3D11_MAP_WRITE_NO_OVERWRITE);
    std::memset(static_cast<uint8_t*>(p) + n / 2, 0xd8, n / 2);
    deferred->Unmap(a.Get(), 0);
    CHECK(deferred->FinishCommandList(FALSE, &list));
    for (unsigned i = 0; i < 17; i++) {
        p = map(context.Get(), a.Get(), D3D11_MAP_WRITE_DISCARD);
        std::memset(p, i, n);
        context->Unmap(a.Get(), 0);
        context->ExecuteCommandList(list.Get(), i & 1);
        context->CopyResource(read.Get(), a.Get());
        compare(read.Get(), expected.data(), n);
    }
    std::fprintf(logFile, "PASS deferred list replay\n");
}

// Exercise DXVK's D3D10 map wrapper on the same virtual buffer.
static void d3d10() {
    auto a = buffer(512, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER);
    auto read = buffer(512, D3D11_USAGE_STAGING);
    ComPtr<ID3D10Buffer> legacy;
    CHECK(a.As(&legacy));
    void* ptr;
    uint8_t expected[512];
    std::memset(expected, 0x45, 256);
    std::memset(expected + 256, 0x6a, 256);
    CHECK(legacy->Map(D3D10_MAP_WRITE_DISCARD, 0, &ptr));
    std::memcpy(ptr, expected, 256);
    legacy->Unmap();
    CHECK(legacy->Map(D3D10_MAP_WRITE_NO_OVERWRITE, 0, &ptr));
    std::memcpy(static_cast<uint8_t*>(ptr) + 256, expected + 256, 256);
    legacy->Unmap();
    context->CopyResource(read.Get(), a.Get());
    compare(read.Get(), expected, 512);
    std::fprintf(logFile, "PASS D3D10 buffer wrapper\n");
}

static void generations() {
    constexpr UINT slots = 2049, stride = 256;
    auto a = buffer(stride, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER);
    auto read = buffer(slots * stride, D3D11_USAGE_STAGING);
    std::vector<uint8_t> expected(slots * stride);
    for (unsigned i = 0; i < slots; i++) {
        auto p = map(context.Get(), a.Get(), D3D11_MAP_WRITE_DISCARD);
        std::memset(expected.data() + stride * i, (i * 13 + 19) & 255, stride);
        std::memcpy(p, expected.data() + stride * i, stride);
        context->Unmap(a.Get(), 0);
        copyRange(read.Get(), stride * i, a.Get(), stride);
        if (i % 523 == 521) context->Flush();
    }
    a.Reset();
    compare(read.Get(), expected.data(), UINT(expected.size()));
    std::fprintf(logFile, "PASS 2049 queued renames and release before submission\n");
}

// Keep the GPU generations live, then access one again from the CPU.
// The service's DMA high-water mark should reflect a bounded working set.
static void pressure() {
    constexpr UINT count = 48, bytes = 4u << 20;
    auto read = buffer(64, D3D11_USAGE_STAGING);
    std::vector<ComPtr<ID3D11Buffer>> live;
    uint8_t expected[64];
    for (unsigned i = 0; i < count; ++i) {
        auto a = buffer(bytes, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER);
        auto p = map(context.Get(), a.Get(), D3D11_MAP_WRITE_DISCARD);
        std::memset(p, 0x20 + i, bytes);
        context->Unmap(a.Get(), 0);
        copyRange(read.Get(), 0, a.Get(), sizeof(expected));
        std::memset(expected, 0x20 + i, sizeof(expected));
        compare(read.Get(), expected, sizeof(expected));
        live.push_back(a);
    }
    for (unsigned i = 0; i < count; ++i) {
        copyRange(read.Get(), 0, live[i].Get(), sizeof(expected));
        std::memset(expected, 0x20 + i, sizeof(expected));
        compare(read.Get(), expected, sizeof(expected));
    }
    auto p = static_cast<uint8_t*>(map(context.Get(), live[0].Get(), D3D11_MAP_WRITE_NO_OVERWRITE));
    std::memset(p + 64, 0x6a, 64);
    context->Unmap(live[0].Get(), 0);
    auto tail = buffer(128, D3D11_USAGE_STAGING);
    copyRange(tail.Get(), 0, live[0].Get(), 128);
    uint8_t both[128];
    std::memset(both, 0x20, 64);
    std::memset(both + 64, 0x6a, 64);
    compare(tail.Get(), both, sizeof(both));
    std::fprintf(logFile, "PASS 48 live 4 MiB buffers and late append\n");
}

static void compute() {
    constexpr UINT words = 1u << 18, bytes = words * sizeof(uint32_t);
    constexpr UINT frames = 15;
    static constexpr char shader[] = R"(
        cbuffer Constants : register(b0) { uint seed; };
        Buffer<uint> data : register(t0);
        RWStructuredBuffer<uint> outputData : register(u0);
        [numthreads(128, 1, 1)]
        void main(uint3 id : SV_DispatchThreadID) {
            uint v = seed;
            [unroll] for (uint j = 0; j < 8; j++)
                v += data[(id.x * 17 + j * 4051 + seed) & 262143];
            outputData[id.x] = v;
        }
    )";
    ComPtr<ID3DBlob> code, error;
    HRESULT hr = D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0",
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &error);
    if (FAILED(hr) && error) std::fprintf(logFile, "%.800s\n", static_cast<const char*>(error->GetBufferPointer()));
    CHECK(hr);
    ComPtr<ID3D11ComputeShader> cs;
    CHECK(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs));
    auto data = buffer(bytes, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE);
    auto constants = buffer(256, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER);
    auto updated = buffer(256, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER);
    auto args = buffer(16, D3D11_USAGE_DYNAMIC, 0, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS);
    auto output = buffer(bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED);
    auto read = buffer(bytes, D3D11_USAGE_STAGING);
    D3D11_SHADER_RESOURCE_VIEW_DESC view = {};
    view.Format = DXGI_FORMAT_R32_UINT;
    view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    view.Buffer.NumElements = words;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    CHECK(device->CreateShaderResourceView(data.Get(), &view, &srv));
    CHECK(device->CreateUnorderedAccessView(output.Get(), nullptr, &uav));
    context->CSSetShader(cs.Get(), nullptr, 0);
    context->CSSetShaderResources(0, 1, srv.GetAddressOf());
    context->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
    LARGE_INTEGER hz, start, stop;
    QueryPerformanceFrequency(&hz);
    std::vector<double> milliseconds;
    std::vector<uint32_t> input(words), expected(words);
    for (UINT frame = 0; frame <= frames; frame++) {
        const UINT seed = 7 + frame * 11;
        for (UINT i = 0; i < words; i++) input[i] = (i ^ seed) * 0x93d765ddu;
        for (UINT i = 0; i < words; i++) {
            expected[i] = seed;
            for (UINT j = 0; j < 8; j++) expected[i] += input[(i * 17 + j * 4051 + seed) & (words - 1)];
        }
        QueryPerformanceCounter(&start);
        auto p = map(context.Get(), data.Get(), D3D11_MAP_WRITE_DISCARD);
        std::memcpy(p, input.data(), bytes);
        context->Unmap(data.Get(), 0);
        UINT values[64] = {seed};
        if (frame & 1) {
            context->UpdateSubresource(updated.Get(), 0, nullptr, values, 0, 0);
            context->CSSetConstantBuffers(0, 1, updated.GetAddressOf());
        } else {
            p = map(context.Get(), constants.Get(), D3D11_MAP_WRITE_DISCARD);
            std::memcpy(p, values, sizeof(values));
            context->Unmap(constants.Get(), 0);
            context->CSSetConstantBuffers(0, 1, constants.GetAddressOf());
        }
        UINT dispatch[] = {words / 128, 1, 1, 0};
        p = map(context.Get(), args.Get(), D3D11_MAP_WRITE_DISCARD);
        std::memcpy(p, dispatch, sizeof(dispatch));
        context->Unmap(args.Get(), 0);
        context->DispatchIndirect(args.Get(), 0);
        context->CopyResource(read.Get(), output.Get());
        compare(read.Get(), expected.data(), bytes);
        QueryPerformanceCounter(&stop);
        if (frame) milliseconds.push_back(double(stop.QuadPart - start.QuadPart) * 1000 / double(hz.QuadPart));
    }
    std::sort(milliseconds.begin(), milliseconds.end());
    std::fprintf(logFile, "PASS dynamic typed SRV, constants and indirect dispatch, 1 MiB, 8 loads/word, "
                 "median %.3f ms including map, dispatch, readback and compare\n", milliseconds[frames / 2]);
}

int main(int argc, char** argv) {
    logFile = argc > 1 ? std::fopen(argv[1], "w") : stdout;
    if (!logFile) return 2;
    std::setvbuf(logFile, nullptr, _IONBF, 0);
    CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                            &device, nullptr, &context));
    std::fprintf(logFile, "D3D11 %u-bit device created\n", unsigned(sizeof(void*) * 8));
    mappings();
    d3d10();
    replay();
    generations();
    compute();
    if (argc > 2 && !std::strcmp(argv[2], "--pressure")) pressure();
    context->ClearState();
    context->Flush();
    context.Reset();
    device.Reset();
    std::fprintf(logFile, "PASS %llu bytes\n", static_cast<unsigned long long>(checked));
    return 0;
}
