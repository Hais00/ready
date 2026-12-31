// SPDX-License-Identifier: GPL-3.0-only
// Compile against the patched DXVK source and its pinned Vulkan headers.
// No Vulkan loader, driver, Wine installation or PCI access is required.
#include "dxvk_stream.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace dxvk::stream;

static void devices() {
    constexpr auto discrete = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    constexpr auto amd = VK_DRIVER_ID_MESA_RADV;
    constexpr auto nvidia = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
    VkPhysicalDeviceMemoryProperties m = {};
    m.memoryHeapCount = 2;
    m.memoryTypeCount = 2;
    m.memoryHeaps[0] = {11ull << 30, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
    m.memoryHeaps[1] = {2047ull << 20, 0};
    m.memoryTypes[0] = {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0};
    m.memoryTypes[1] = {VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1};
    assert(supported(m, discrete, nvidia));
    assert(supported(m, discrete, amd));
    assert(!supported(m, discrete, VK_DRIVER_ID_MESA_LLVMPIPE));
    assert(!supported(m, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, amd));
    auto other = m;
    other.memoryHeaps[1].size = (2ull << 30) + 1;
    assert(!supported(other, discrete, nvidia));
    other = m;
    other.memoryTypes[0].propertyFlags |= VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    assert(!supported(other, discrete, amd));
    other = m;
    other.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    assert(!supported(other, discrete, nvidia));
    other = m;
    other.memoryTypes[1].heapIndex = 0;
    assert(!supported(other, discrete, nvidia));
    other = m;
    other.memoryTypeCount = 3;
    other.memoryTypes[2] = {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0};
    assert(!supported(other, discrete, amd));
}

static void limits() {
    Budget b;
    assert(!b.fits(0) && !b.fits(MaxBufferSize + 1));
    while (b.fits(MaxBufferSize)) {
        b.bytes += MaxBufferSize;
        ++b.copies;
    }
    assert(b.bytes == MaxSubmissionSize && !b.fits(1));
    b = {};
    b.copies = MaxSubmissionCopies - 1;
    assert(b.fits(1));
    ++b.copies;
    assert(!b.fits(1));
}

static void locks() {
    Locks state;
    assert(!state.lock(1024, 192, 8, false, true, false));
    assert(!state.unlock().size); // An append with no DISCARD uses the direct binding.
    assert(!state.lock(1024, 32, 64, true, false, false));
    auto first = state.unlock();
    assert(first.start && first.offset == 32 && first.size == 64 && state.end == 96);
    assert(!state.lock(1024, 96, 7, false, true, false));
    auto next = state.unlock();
    assert(!next.start && next.size == 7 && state.end == 103);
    assert(state.lock(1024, 0, 7, false, true, false)); // Restore the direct binding before a gap fill.
    state = {};
    assert(!state.lock(1024, 1023, 0, true, false, false));
    assert(state.unlock().size == 1 && state.end == 1024);
    assert(state.lock(1024, 0, 16, false, false, false));
    assert(!state.lock(1024, 0, 32, true, false, false));
    assert(!state.unlock().offset && state.end == 32);
    assert(!state.lock(1024, 32, 8, false, true, false));
    assert(state.lock(1024, 48, 8, false, true, true));
    assert(!state.unlock().size);
    assert(!state.lock(1024, 0, UINT32_MAX, true, false, false));
    assert(!state.unlock().size && !state.end);
    assert(!state.lock(UINT32_MAX, UINT32_MAX - 2, 2, true, false, false));
    assert(state.unlock().size == 2 && state.end == UINT32_MAX);
    assert(state.lock(UINT32_MAX, UINT32_MAX, 1, false, true, false));
}

static void transfers() {
    constexpr uint32_t count = 1561, stride = 43;
    constexpr VkDeviceSize hostBase = (5ull << 30) + 512, gpuBase = (9ull << 30) + 256;
    std::vector<uint8_t> host(stride * count), gpu(host.size(), 0xab), expected(gpu);
    std::vector<Copy> copies;
    for (uint32_t i = 0; i < count; ++i) {
        VkDeviceSize offset = stride * i;
        VkDeviceSize size = i % (stride - 1) + 1;
        auto src = reinterpret_cast<VkBuffer>(uintptr_t(1 + i / 671));
        auto dst = reinterpret_cast<VkBuffer>(uintptr_t(4 + i / 513));
        copies.push_back({src, dst, hostBase + offset, gpuBase + offset, size});
        std::memset(host.data() + offset, i & 255, size);
        std::memcpy(expected.data() + offset, host.data() + offset, size);
    }
    uint32_t next = 0, commands = 0;
    auto submit = [&](const VkCopyBufferInfo2& batch) {
        assert(batch.sType == VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2 && !batch.pNext);
        assert(batch.regionCount && batch.regionCount <= 256);
        ++commands;
        for (uint32_t j = 0; j < batch.regionCount; ++j) {
            assert(next < copies.size());
            const auto& c = copies[next++];
            const auto& region = batch.pRegions[j];
            assert(region.sType == VK_STRUCTURE_TYPE_BUFFER_COPY_2 && !region.pNext);
            assert(batch.srcBuffer == c.srcBuffer && batch.dstBuffer == c.dstBuffer);
            assert(region.srcOffset == c.srcOffset && region.dstOffset == c.dstOffset && region.size == c.size);
            std::memcpy(gpu.data() + (region.dstOffset - gpuBase), host.data() + (region.srcOffset - hostBase), region.size);
        }
    };
    record(nullptr, 0, submit);
    record(copies.data(), count, submit);
    assert(commands < 12 && next == count && gpu == expected);
}

int main() {
    devices();
    limits();
    locks();
    transfers();
    std::puts("PASS DXVK dynamic buffer eligibility, limits, lock ranges and batched copies");
}
