// SPDX-License-Identifier: GPL-3.0-only
// Build with x86_64-w64-mingw32-clang++ -O2 -static upload_staging.cpp -ld3d12 -ldxguid -o upload.exe
// On discrete RADV or NVIDIA with a limited host heap, check the vkd3d log for
// the mapped UPLOAD (12288 KiB or 131072 KiB) and "Using exact UPLOAD comparisons".
#include <windows.h>
#include <d3d12.h>
#include <cstdio>
#include <cstdint>
#include <cstring>

#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    std::fprintf(stderr, "D3D12 line %d failed %08lx\n", __LINE__, (unsigned long)hr); return 1; } } while (0)

int main(int argc, char **argv)
{
    const bool pressure = argc == 2 && !std::strcmp(argv[1], "--pressure");
    const bool placed = pressure || (argc == 2 && !std::strcmp(argv[1], "--placed"));
    if (argc != 1 && !placed) return 5;
    constexpr size_t bytes = 12u << 20;
    ID3D12Device *device = nullptr;
    CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue *queue = nullptr;
    ID3D12CommandAllocator *allocator = nullptr;
    ID3D12GraphicsCommandList *list = nullptr;
    ID3D12Fence *fence = nullptr;
    CHECK(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)));
    CHECK(device->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(&allocator)));
    CHECK(device->CreateCommandList(0, desc.Type, allocator, nullptr, IID_PPV_ARGS(&list)));
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!done) return 2;

    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = bytes;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES heap{};
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    ID3D12Resource *src = nullptr, *dst = nullptr;
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    // Reserve 768 MiB in total with --pressure. Touch only the last 12 MiB.
    ID3D12Heap *reserve[5]{};
    ID3D12Heap *backing = nullptr;
    if (placed) {
        D3D12_HEAP_DESC h{};
        h.SizeInBytes = 128u << 20;
        h.Properties = heap;
        h.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
        if (pressure) {
            for (auto &entry : reserve)
                CHECK(device->CreateHeap(&h, IID_PPV_ARGS(&entry)));
        }
        CHECK(device->CreateHeap(&h, IID_PPV_ARGS(&backing)));
        // Write the last byte of a large heap and cross staging slot boundaries.
        CHECK(device->CreatePlacedResource(backing, h.SizeInBytes - bytes, &buffer,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&src)));
    } else {
        CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&src)));
    }
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&dst)));

    auto expected = new uint8_t[bytes];
    uint8_t *mapped = nullptr;
    D3D12_RANGE empty{};
    CHECK(src->Map(0, &empty, reinterpret_cast<void **>(&mapped)));
    constexpr unsigned quiet = 24, resume = quiet + 128, passes = resume + 5;
    for (unsigned pass = 0; pass < passes; pass++) {
        if (pass) {
            CHECK(allocator->Reset());
            CHECK(list->Reset(allocator, nullptr));
        }
        // Exceed one write-watch batch and one staging slot. Then wrap the
        // ring repeatedly with sparse writes and a submission with no changes.
        if (!pass) {
            for (size_t i = 0; i < bytes; i++)
                expected[i] = static_cast<uint8_t>((i * 13) ^ (i >> 12));
            std::memcpy(mapped, expected, bytes);
        } else if (pass == 6) {
            // Rewriting identical bytes must also leave the snapshot valid.
            std::memcpy(mapped, expected, bytes);
        } else if (pass == 7 || pass == resume) {
            // Different lines separated by an unchanged gap, including both
            // page edges. Change the same bytes after all cohorts have expired.
            const size_t offsets[] = {0, 63, 64, 273, 4095, 4096, bytes - 1};
            for (size_t i : offsets) mapped[i] = expected[i] ^= 0xa5;
        } else if (pass == 8 || pass == passes - 1) {
            for (size_t i = 0; i < 4096; i++)
                mapped[i] = expected[i] ^= 0x55;
        } else if ((pass > 1 && pass < quiet) || pass > resume) {
            for (size_t i = pass; i < bytes; i += 8192)
                mapped[i] = expected[i] ^= static_cast<uint8_t>(pass);
            mapped[bytes - 1] = expected[bytes - 1] = static_cast<uint8_t>(pass);
        }
        // The quiet interval outlasts the 48-poll timeout and all 64 cohorts.
        // Keep submitting a small copy to exercise the queue without a CPU write.
        size_t length = pass >= quiet && pass < resume ? 4096 : bytes;
        list->CopyBufferRegion(dst, 0, src, 0, length);
        CHECK(list->Close());
        ID3D12CommandList *submit[] = {list};
        queue->ExecuteCommandLists(1, submit);
        CHECK(queue->Signal(fence, pass + 1));
        CHECK(fence->SetEventOnCompletion(pass + 1, done));
        if (WaitForSingleObject(done, 30000) != WAIT_OBJECT_0) return 3;
        CHECK(device->GetDeviceRemovedReason());
        void *read = nullptr;
        D3D12_RANGE range{0, length};
        CHECK(dst->Map(0, &range, &read));
        if (std::memcmp(read, expected, length)) {
            std::fprintf(stderr, "Readback mismatch at pass %u\n", pass);
            return 4;
        }
        dst->Unmap(0, &empty);
    }
    src->Unmap(0, nullptr);
    delete[] expected;
    CloseHandle(done);
    list->Release();
    allocator->Release();
    fence->Release();
    src->Release();
    if (backing) backing->Release();
    for (auto entry : reserve) if (entry) entry->Release();
    dst->Release();
    queue->Release();
    device->Release();
    std::printf("%sUPLOAD readback passed, %u submissions, 12 MiB buffer\n",
        placed ? "Placed " : "", passes);
    return 0;
}
