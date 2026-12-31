// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <vulkan/vulkan_core.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>

// Coherent host reads must see every possible device write. Remember the
// enclosing byte interval over the allocation's entire lifetime, including
// aliases, repeated command buffers and submissions still in flight.
struct ReadyLinuxWrites {
    uint64_t first = UINT64_MAX;
    uint64_t end = 0;

    void all() { first = 0; end = UINT64_MAX; }

    void include(uint64_t binding, uint64_t bufferSize, uint64_t offset, uint64_t length)
    {
        if (bufferSize > UINT64_MAX - binding || offset >= bufferSize || !length) { all(); return; }
        if (length == VK_WHOLE_SIZE) length = bufferSize - offset;
        if (length > bufferSize - offset) { all(); return; }
        first = std::min(first, binding + offset);
        end = std::max(end, binding + offset + length);
    }

    // Clip to the actual vkMapMemory subrange. The result is relative
    // to the mapping, not to the start of the VkDeviceMemory allocation.
    bool intersect(uint64_t mapping, uint64_t bytes, uint64_t &offset, uint64_t &size) const
    {
        if (!bytes || first >= end || end <= mapping) return false;
        offset = std::max(first, mapping) - mapping;
        const auto limit = std::min(bytes, end - mapping);
        if (offset >= limit) return false;
        size = limit - offset;
        return true;
    }

    // Only tightly understood uncompressed 2D color layouts get a narrow
    // bound. Unknown formats, multiple layers and overflow cover the buffer.
    template<class Copy>
    static uint64_t imageBytes(VkFormat format, const Copy &copy)
    {
        if (copy.imageSubresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT ||
            copy.imageSubresource.layerCount != 1 || copy.imageExtent.depth != 1 ||
            !copy.imageExtent.width || !copy.imageExtent.height) return 0;
        unsigned texel;
        switch (format) {
        case VK_FORMAT_R8_UNORM: texel = 1; break;
        case VK_FORMAT_R8G8_UNORM:
        case VK_FORMAT_R16_SFLOAT: texel = 2; break;
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_B8G8R8A8_SRGB:
        case VK_FORMAT_R32_SFLOAT:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: texel = 4; break;
        case VK_FORMAT_R16G16B16A16_SFLOAT: texel = 8; break;
        case VK_FORMAT_R32G32B32A32_SFLOAT: texel = 16; break;
        default: return 0;
        }
        const uint64_t pitch = copy.bufferRowLength ? copy.bufferRowLength : copy.imageExtent.width;
        if (pitch < copy.imageExtent.width) return 0;
        const uint64_t count = (copy.imageExtent.height - 1) * pitch + copy.imageExtent.width;
        return count <= UINT64_MAX / texel ? count * texel : 0;
    }
};

// SPIR-V unified grammar from the pinned DXVK SPIRV-Headers dependency.
// SPV_KHR_physical_storage_buffer uses a hybrid addressing model.
// Only pointers in the PhysicalStorageBuffer class are physical. A
// declaration of the model alone is common even in simple pixel shaders.
// Treat ANY occurrence of the class operand as a possible write, including
// coincidental IDs and literals. This only selects readback bounds.
inline bool readyLinuxLogicalPointersOnly(const uint32_t *words, size_t count)
{
    constexpr uint32_t opMemoryModel = 14, opCapability = 17, physicalStorageBufferAddresses = 5347;
    constexpr uint32_t hybrid = 5348, physicalStorageBuffer = 5349;
    if (!words || count < 8 || words[0] != 0x07230203 || words[1] < 0x10000 || words[1] > 0x10600) return false;
    uint32_t model = UINT32_MAX;
    bool capability = false;
    for (size_t i = 5; i < count;) {
        const auto op = words[i] & 0xffff, length = words[i] >> 16;
        if (!length || length > count - i) return false;
        if (op == opMemoryModel) {
            if (model != UINT32_MAX || length != 3 || (words[i + 1] && words[i + 1] != hybrid)) return false;
            model = words[i + 1];
        }
        if (op == opCapability) {
            if (length != 2) return false;
            capability |= words[i + 1] == physicalStorageBufferAddresses;
        }
        if (std::find(words + i + 1, words + i + length, physicalStorageBuffer) != words + i + length) return false;
        i += length;
    }
    return model == (capability ? hybrid : 0u);
}
