// SPDX-License-Identifier: GPL-3.0-only
// Build with vkd3d-proton's tests/shaders/descriptors/headers on the include path.
// See Docs/BUILD_READY_STACK.md for flags and the expected staging counters.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "update_root_descriptors.h"

using Microsoft::WRL::ComPtr;
using List = ID3D12GraphicsCommandList;
using Resource = ID3D12Resource;
constexpr unsigned MiB = 1u << 20, bytes = 2 * MiB;
static const D3D12_RANGE empty{};

#define CHECK(call) do { HRESULT hr_ = (call); if (FAILED(hr_)) { \
    std::fprintf(stderr, "D3D12 line %d failed %08lx\n", __LINE__, (unsigned long)hr_); \
    std::exit(1); } } while (0)

struct Recording {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<List> list;
    Recording(ID3D12Device *device, D3D12_COMMAND_LIST_TYPE type) {
        CHECK(device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator)));
        CHECK(device->CreateCommandList(0, type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
        CHECK(list->Close());
    }
    List *reset() {
        CHECK(allocator->Reset());
        CHECK(list->Reset(allocator.Get(), nullptr));
        return list.Get();
    }
};

static void transition(List *list, Resource *resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    list->ResourceBarrier(1, &b);
}

int main(int argc, char **argv)
{
    const bool pitched = argc == 2 && !std::strcmp(argv[1], "--pitched");
    if (argc != 1 && !pitched) return 5;
    ComPtr<ID3D12Device> device;
    CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
    Recording first(device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
    Recording second(device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
    Recording copy(device.Get(), D3D12_COMMAND_LIST_TYPE_COPY);
    ComPtr<ID3D12CommandQueue> direct, transfer;
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&direct)));
    desc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    CHECK(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&transfer)));
    ComPtr<ID3D12Fence> fence;
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!done) return 2;
    uint64_t serial = 0;
    auto finish = [&](ID3D12CommandQueue *queue) {
        CHECK(queue->Signal(fence.Get(), ++serial));
        CHECK(fence->SetEventOnCompletion(serial, done));
        if (WaitForSingleObject(done, 30000) != WAIT_OBJECT_0) std::exit(3);
        CHECK(device->GetDeviceRemovedReason());
    };
    auto execute = [&](bool pair = false) {
        ID3D12CommandList *lists[] = {first.list.Get(), second.list.Get()};
        direct->ExecuteCommandLists(pair ? 2 : 1, lists);
        finish(direct.Get());
    };

    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = bytes;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_DESC heap{};
    heap.SizeInBytes = 8 * MiB;
    heap.Properties.Type = D3D12_HEAP_TYPE_UPLOAD;
    heap.Properties.CreationNodeMask = heap.Properties.VisibleNodeMask = 1;
    heap.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    ComPtr<ID3D12Heap> backing;
    ComPtr<Resource> src, dst;
    CHECK(device->CreateHeap(&heap, IID_PPV_ARGS(&backing)));
    CHECK(device->CreatePlacedResource(backing.Get(), 4 * MiB, &buffer,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&src)));
    heap.Properties.Type = D3D12_HEAP_TYPE_READBACK;
    CHECK(device->CreateCommittedResource(&heap.Properties, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&dst)));
    std::vector<uint8_t> expected(bytes);
    uint8_t *mapped = nullptr;
    CHECK(src->Map(0, &empty, reinterpret_cast<void **>(&mapped)));
    size_t checked = 0;
    auto verify = [&](size_t out, size_t in, size_t size) {
        uint8_t *p = nullptr;
        D3D12_RANGE range{out, out + size};
        CHECK(dst->Map(0, &range, reinterpret_cast<void **>(&p)));
        if (std::memcmp(p + out, expected.data() + in, size)) {
            size_t i = 0;
            while (i < size && p[out + i] == expected[in + i]) ++i;
            std::fprintf(stderr, "Mismatch after fence %llu at UPLOAD byte %zu\n",
                    (unsigned long long)serial, in + i);
            std::exit(4);
        }
        dst->Unmap(0, &empty);
        checked += size;
    };

    if (pitched) {
        // Keep every footprint on different pages of the same placed
        // buffer. Fill padding too, then verify it in the final CopyResource.
        constexpr UINT width = 37, height = 512, line = 4 * width, stride = 256;
        for (size_t i = 0; i < bytes; ++i)
            expected[i] = static_cast<uint8_t>((i * 13 + 19) ^ (i >> 8));
        std::memcpy(mapped, expected.data(), bytes);

        D3D12_RESOURCE_DESC texture = buffer;
        texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texture.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        texture.Width = width;
        texture.Height = height;
        heap.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        ComPtr<Resource> image;
        CHECK(device->CreateCommittedResource(&heap.Properties, D3D12_HEAP_FLAG_NONE, &texture,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&image)));
        UINT offset = 0;
        for (UINT pitch : {256u, 512u, 1024u, 2048u}) {
            D3D12_TEXTURE_COPY_LOCATION in{}, mid{}, out{};
            in.pResource = src.Get();
            in.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            in.PlacedFootprint = {offset, {texture.Format, width, height, 1, pitch}};
            mid.pResource = image.Get();
            mid.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            out.pResource = dst.Get();
            out.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            out.PlacedFootprint = {0, {texture.Format, width, height, 1, stride}};
            List *a = first.reset();
            a->CopyTextureRegion(&mid, 0, 0, 0, &in, nullptr);
            transition(a, image.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
            a->CopyTextureRegion(&out, 0, 0, 0, &mid, nullptr);
            transition(a, image.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            CHECK(a->Close());

            // Original, identical, padding only, one changed row, identical.
            for (unsigned pass = 0; pass < 5; ++pass) {
                if (pass == 2 || pass == 3) {
                    const UINT byte = offset + (pass == 2 ? line : pitch + line - 1);
                    mapped[byte] = expected[byte] ^= 0x7d;
                }
                execute();
                uint8_t *p = nullptr;
                D3D12_RANGE range{0, height * stride};
                CHECK(dst->Map(0, &range, reinterpret_cast<void **>(&p)));
                for (UINT y = 0; y < height; ++y) {
                    if (std::memcmp(p + y * stride, expected.data() + offset + y * pitch, line)) {
                        std::fprintf(stderr, "Mismatch at pitch %u pass %u row %u\n", pitch, pass, y);
                        return 4;
                    }
                    checked += line;
                }
                dst->Unmap(0, &empty);
            }
            std::printf("UPLOAD pitch %u passed, 5 submissions\n", pitch);
            offset += pitch * height;
        }

        // Two single-byte intervals on the same naturally aligned page.
        List *a = first.reset();
        a->CopyBufferRegion(dst.Get(), 0, src.Get(), offset, 1);
        a->CopyBufferRegion(dst.Get(), 2, src.Get(), offset + 2, 1);
        CHECK(a->Close());
        for (unsigned pass = 0; pass < 3; ++pass) {
            if (pass == 1) mapped[offset + 1] = expected[offset + 1] ^= 0x51;
            execute();
            verify(0, offset, 1);
            verify(2, offset + 2, 1);
        }
        a = first.reset();
        a->CopyResource(dst.Get(), src.Get());
        CHECK(a->Close());
        execute();
        verify(0, 0, bytes);
        src->Unmap(0, nullptr);
        CloseHandle(done);
        std::printf("UPLOAD replay passed, %zu bytes checked, %llu signals\n", checked, (unsigned long long)serial);
        return 0;
    }

    // Replay the first closed list. Each 2 MiB CPU write needs only 4 KiB
    // of staging. The lists below must see the rest without a second write.
    List *a = first.reset();
    a->CopyBufferRegion(dst.Get(), 0, src.Get(), 0, 4096);
    CHECK(a->Close());
    for (unsigned pass = 0; pass < 6; ++pass) {
        for (size_t i = 0; i < bytes; ++i)
            expected[i] = static_cast<uint8_t>((i * 13 + pass * 11) ^ (i >> 12));
        std::memcpy(mapped, expected.data(), bytes);
        execute();
        verify(0, 0, 4096);
    }

    // One submission has overlapping source ranges and a gap in one
    // page. Re-recording the first list must discard its old range.
    a = first.reset();
    a->CopyBufferRegion(dst.Get(), 0, src.Get(), 4093, 173);
    CHECK(a->Close());
    List *b = second.reset();
    b->CopyBufferRegion(dst.Get(), 8192, src.Get(), 7101, 11);
    b->CopyBufferRegion(dst.Get(), 4096, src.Get(), 4192, 461);
    CHECK(b->Close());
    for (unsigned pass = 0; pass < 4; ++pass) {
        if (pass) {
            for (size_t i : {4095u, 4194u, 5291u, 7109u, bytes - 1})
                mapped[i] = expected[i] ^= 0xa5;
        }
        execute(true);
        verify(0, 4093, 173);
        verify(4096, 4192, 461);
        verify(8192, 7101, 11);
    }

    // A clipped 3D copy skips row padding and the unused rows between
    // slices. No shader can read the remaining bytes in this submission.
    constexpr UINT width = 37, height = 6, depth = 2, rows = 9, pitch = 4096, base = MiB / 4;
    D3D12_RESOURCE_DESC texture = buffer;
    texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texture.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    texture.Width = width;
    texture.Height = height;
    texture.DepthOrArraySize = depth;
    heap.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    ComPtr<Resource> image;
    CHECK(device->CreateCommittedResource(&heap.Properties, D3D12_HEAP_FLAG_NONE, &texture,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&image)));
    D3D12_TEXTURE_COPY_LOCATION in{}, mid{}, out{};
    in.pResource = src.Get();
    in.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    in.PlacedFootprint = {base, {texture.Format, 64, rows, 3, pitch}};
    mid.pResource = image.Get();
    mid.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    out.pResource = dst.Get();
    out.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    out.PlacedFootprint = {0, {texture.Format, width, height, depth, 256}};
    D3D12_BOX box{3, 1, 1, 3 + width, 1 + height, 1 + depth};
    a = first.reset();
    a->CopyTextureRegion(&mid, 0, 0, 0, &in, &box);
    transition(a, image.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    a->CopyTextureRegion(&out, 0, 0, 0, &mid, nullptr);
    CHECK(a->Close());
    execute();
    for (UINT z = 0; z < depth; ++z)
        for (UINT y = 0; y < height; ++y)
            verify((z * height + y) * 256, base + ((z + 1) * rows + y + 1) * pitch + 12, width * 4);

    // Hand off to COPY through a queue fence. Check the last byte, the
    // gap, both partial pages and every previously skipped texture row.
    a = first.reset();
    a->CopyBufferRegion(dst.Get(), 0, src.Get(), bytes - 1, 1);
    CHECK(a->Close());
    ID3D12CommandList *directList = a;
    direct->ExecuteCommandLists(1, &directList);
    CHECK(direct->Signal(fence.Get(), ++serial));
    CHECK(transfer->Wait(fence.Get(), serial));
    List *c = copy.reset();
    c->CopyResource(dst.Get(), src.Get());
    CHECK(c->Close());
    ID3D12CommandList *copyList = c;
    transfer->ExecuteCommandLists(1, &copyList);
    finish(transfer.Get());
    verify(0, 0, bytes);

    // The second list reads through a descriptor pointing outside all
    // explicit copies. Write the constant only after Close, then repeat
    // with an updated descriptor. The full submission must see both.
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    range.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {1, &range};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    D3D12_ROOT_SIGNATURE_DESC root{};
    root.NumParameters = 2;
    root.pParameters = params;
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3D12RootSignature> signature;
    CHECK(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
    CHECK(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&signature)));
    D3D12_COMPUTE_PIPELINE_STATE_DESC cs{};
    cs.pRootSignature = signature.Get();
    cs.CS = update_root_descriptors_dxbc;
    ComPtr<ID3D12PipelineState> pso;
    CHECK(device->CreateComputePipelineState(&cs, IID_PPV_ARGS(&pso)));
    D3D12_DESCRIPTOR_HEAP_DESC views{};
    views.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    views.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    views.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> visible;
    CHECK(device->CreateDescriptorHeap(&views, IID_PPV_ARGS(&visible)));
    ComPtr<Resource> result;
    buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    buffer.Width = 65536;
    CHECK(device->CreateCommittedResource(&heap.Properties, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&result)));

    a = first.reset();
    a->CopyBufferRegion(dst.Get(), 0, src.Get(), 0, 32);
    CHECK(a->Close());
    b = second.reset();
    b->CopyBufferRegion(dst.Get(), 32, src.Get(), 32, 32);
    b->SetPipelineState(pso.Get());
    b->SetComputeRootSignature(signature.Get());
    ID3D12DescriptorHeap *heaps[] = {visible.Get()};
    b->SetDescriptorHeaps(1, heaps);
    b->SetComputeRootDescriptorTable(0, visible->GetGPUDescriptorHandleForHeapStart());
    b->SetComputeRootUnorderedAccessView(1, result->GetGPUVirtualAddress());
    b->Dispatch(1, 1, 1);
    b->ClearState(nullptr);
    transition(b, result.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    b->CopyBufferRegion(dst.Get(), 256, result.Get(), 0, 4);
    transition(b, result.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    CHECK(b->Close());
    for (unsigned pass = 0; pass < 4; ++pass) {
        const unsigned offset = MiB + 4096 * pass;
        const uint32_t cb[] = {0, 0xdec00000u | pass};
        std::memcpy(expected.data() + offset, cb, sizeof(cb));
        std::memcpy(mapped + offset, cb, sizeof(cb));
        D3D12_CONSTANT_BUFFER_VIEW_DESC view{src->GetGPUVirtualAddress() + offset, 256};
        device->CreateConstantBufferView(&view, visible->GetCPUDescriptorHandleForHeapStart());
        execute(true);
        verify(0, 0, 64);
        verify(256, offset + 4, 4);
    }

    src->Unmap(0, nullptr);
    CloseHandle(done);
    std::printf("UPLOAD ranges passed, %zu bytes checked, %llu signals\n", checked, (unsigned long long)serial);
    return 0;
}
