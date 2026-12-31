// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <vulkan/vulkan.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <strings.h>
#include <limits>
#include <vector>

namespace ready_upload {

constexpr VkDeviceSize MiB = 1024 * 1024;
constexpr VkDeviceSize MinBytes = 4 * MiB;
constexpr VkDeviceSize MaxBytes = 512 * MiB;
constexpr VkDeviceSize MaxResident = 1024 * MiB;
constexpr uint32_t SlotCount = 8;
constexpr VkDeviceSize SlotBytes = MiB;

inline bool native(const char *engine)
{
    return !engine || (strcasecmp(engine, "vkd3d") && strcasecmp(engine, "vkd3d-proton") &&
                       strcasecmp(engine, "DXVK"));
}

inline bool supported(VkPhysicalDeviceType type, VkDriverId driver)
{
    return type == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU &&
           (driver == VK_DRIVER_ID_NVIDIA_PROPRIETARY || driver == VK_DRIVER_ID_MESA_RADV);
}

inline bool source(const VkBufferCreateInfo &info)
{
    if (info.flags || info.size < MinBytes || info.size > MaxBytes) return false;
    VkBufferUsageFlags2 usage = info.usage;
    for (auto *p = static_cast<const VkBaseInStructure *>(info.pNext); p; p = p->pNext) {
        if (p->sType != VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO) return false;
        usage = reinterpret_cast<const VkBufferUsageFlags2CreateInfo *>(p)->usage;
    }
    // No GPU writes, shader addresses, external handles or sparse bindings.
    return usage == VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
}

inline VkBuffer dedicated(const VkMemoryAllocateInfo &info, const VkPhysicalDeviceMemoryProperties &types)
{
    if (info.memoryTypeIndex >= types.memoryTypeCount || info.allocationSize < MinBytes ||
        info.allocationSize > MaxBytes) return VK_NULL_HANDLE;
    const auto flags = types.memoryTypes[info.memoryTypeIndex].propertyFlags;
    constexpr auto coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if ((flags & coherent) != coherent || (flags & ~(coherent | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)))
        return VK_NULL_HANDLE;
    VkBuffer chosen{};
    bool hadFlags = false, hadPriority = false;
    for (auto *p = static_cast<const VkBaseInStructure *>(info.pNext); p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO) {
            if (hadFlags || (reinterpret_cast<const VkMemoryAllocateFlagsInfo *>(p)->flags &
                             ~VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT)) return VK_NULL_HANDLE;
            hadFlags = true;
        } else if (p->sType == VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT) {
            if (hadPriority) return VK_NULL_HANDLE;
            hadPriority = true;
        } else if (p->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO) {
            const auto &resource = *reinterpret_cast<const VkMemoryDedicatedAllocateInfo *>(p);
            if (resource.image || !resource.buffer || chosen) return VK_NULL_HANDLE;
            chosen = resource.buffer;
        } else {
            // Imported, exported, protected and capture/replay allocations keep
            // the driver's mapping and object identity.
            return VK_NULL_HANDLE;
        }
    }
    return chosen;
}

inline uint32_t memoryType(const VkPhysicalDeviceMemoryProperties &types, uint32_t bits, bool local)
{
    const VkMemoryPropertyFlags wanted = local ? VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
        : VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    const auto skip = local ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    for (uint32_t i = 0; i < types.memoryTypeCount; ++i) {
        const auto flags = types.memoryTypes[i].propertyFlags;
        if ((bits & (1u << i)) && (flags & wanted) == wanted &&
            !(flags & (skip | VK_MEMORY_PROPERTY_PROTECTED_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT |
                       VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD))) return i;
    }
    return UINT32_MAX;
}

struct Interval {
    VkDeviceSize begin, end;
    bool contains(Interval r) const { return begin <= r.begin && r.end <= end; }
    bool overlaps(Interval r) const { return begin < r.end && r.begin < end; }
};

// A sorted union with no holes filled between disjoint reads.
inline void include(std::vector<Interval> &set, Interval r)
{
    if (r.begin >= r.end) return;
    if (set.empty() || set.back().end < r.begin) { set.push_back(r); return; }
    auto first = std::lower_bound(set.begin(), set.end(), r.begin,
        [](Interval i, VkDeviceSize v) { return i.end < v; });
    if (first == set.end() || first->begin > r.end) { set.insert(first, r); return; }
    first->begin = std::min(first->begin, r.begin);
    first->end = std::max(first->end, r.end);
    auto last = first + 1;
    while (last != set.end() && last->begin <= first->end) {
        first->end = std::max(first->end, last->end);
        ++last;
    }
    set.erase(first + 1, last);
}

inline bool contains(const std::vector<Interval> &set, Interval r)
{
    auto found = std::lower_bound(set.begin(), set.end(), r.begin,
        [](Interval i, VkDeviceSize v) { return i.end <= v; });
    return found != set.end() && found->contains(r);
}

struct ImageRows {
    VkDeviceSize width{}, stride{}, height{}, rows{}, slices{};
};

// Return the envelope and, if known, the separate rows and layers it contains.
// Unknown aspects and extension-defined layouts use the rest of the source.
template<typename Region>
Interval footprint(const Region &r, VkDeviceSize capacity, std::array<uint8_t, 3> block, uint32_t bytes,
                   ImageRows *layout = nullptr)
{
    if (layout) *layout = {};
    const Interval rest{std::min(capacity, r.bufferOffset), capacity};
    if (!bytes || !block[0] || !block[1] || !block[2] ||
        r.imageSubresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT || !r.imageSubresource.layerCount ||
        r.imageSubresource.layerCount == VK_REMAINING_ARRAY_LAYERS || !r.imageExtent.width ||
        !r.imageExtent.height || !r.imageExtent.depth) return rest;
    auto blocks = [](VkDeviceSize n, unsigned k) { return (n + k - 1) / k; };
    const auto width = blocks(r.imageExtent.width, block[0]);
    const auto height = blocks(r.imageExtent.height, block[1]);
    const auto row = r.bufferRowLength ? blocks(r.bufferRowLength, block[0]) : width;
    const auto rows = r.bufferImageHeight ? blocks(r.bufferImageHeight, block[1]) : height;
    const auto slices = blocks(r.imageExtent.depth, block[2]) * r.imageSubresource.layerCount;
    if (row < width || rows < height) return rest;
    // Bound every intermediate by the number of blocks left in the allocation.
    const VkDeviceSize limit = (rest.end - rest.begin) / bytes;
    if (slices - 1 > limit / rows) return rest;
    const VkDeviceSize lines = (slices - 1) * rows + height - 1;
    if (width > limit || lines > (limit - width) / row) return rest;
    if (layout) *layout = {width * bytes, row * bytes, height, rows, slices};
    return {rest.begin, rest.begin + (lines * row + width) * bytes};
}

} // namespace ready_upload
