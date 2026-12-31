// SPDX-License-Identifier: GPL-3.0-only
// Test-only device client. A real Vulkan software driver executes the shader.
// Instead of DMA export a linear allocation exposes the finished BGRA bytes.
#include "ReadyDirectVulkanLibraryProbe.h"
#include "ReadyPagePort.h"
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <unistd.h>

namespace {
ReadyScanoutDevice device;
ReadyScanoutImage images[READY_PAGE_IMAGES];
uint32_t count, width, height, last, held;
uint64_t stream;
bool tenBit;
#define VK(name) reinterpret_cast<PFN_vk##name>(device.device_proc(device.device, "vk" #name))

int openStream(uint64_t *out)
{
    tenBit = false;
    *out = ++stream;
    last = held = count = 0;
    return 0;
}

int add(uint64_t id, const ReadyScanoutDevice *d, uint32_t w, uint32_t h, ReadyScanoutImage *out)
{
    if (std::getenv("REFUSE_ALLOCATION") || id != stream || count >= READY_PAGE_IMAGES) return -1;
    width = w;
    height = h;
    device = *d;
    const VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D, tenBit ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_B8G8R8A8_UNORM,
        {width, height, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_LINEAR, VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    if (VK(CreateImage)(device.device, &image, nullptr, &out->image)) return -1;
    VkMemoryRequirements needs;
    VK(GetImageMemoryRequirements)(device.device, out->image, &needs);
    VkPhysicalDeviceMemoryProperties memories;
    const auto get = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        device.instance_proc(device.instance, "vkGetPhysicalDeviceMemoryProperties"));
    get(device.physical, &memories);
    const uint32_t visible = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    for (uint32_t i = 0; i < memories.memoryTypeCount; ++i) {
        if (!(needs.memoryTypeBits & (1u << i)) || (memories.memoryTypes[i].propertyFlags & visible) != visible) continue;
        const VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size, i};
        if (VK(AllocateMemory)(device.device, &alloc, nullptr, &out->memory) ||
            VK(BindImageMemory)(device.device, out->image, out->memory, 0)) return -1;
        out->buffer = count + 1;
        images[count++] = *out;
        return 0;
    }
    return -1;
}

int show(uint64_t id, uint32_t buffer, uint32_t *busy)
{
    if (id != stream || !buffer || buffer > count || buffer == last || buffer == held || std::getenv("REFUSE_SHOW")) return -1;
    // Tests can keep show() pending until a control reply arrives. This
    // distinguishes real pipelining from a serial implementation by ordering.
    if (const auto gate = std::getenv("RASTER_TEST_GATE")) {
        unsigned tries = 0;
        while (access(gate, F_OK)) {
            if (++tries > 10000) return -1;
            usleep(3000);
        }
    }
    held = last;
    last = buffer;
    *busy = (1u << (buffer - 1)) | (held ? 1u << (held - 1) : 0u);
    const auto &picture = images[buffer - 1];
    VkImageSubresource plane{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout shape;
    VK(GetImageSubresourceLayout)(device.device, picture.image, &plane, &shape);
    void *base;
    if (VK(MapMemory)(device.device, picture.memory, 0, VK_WHOLE_SIZE, 0, &base)) return -1;
    auto file = std::fopen(std::getenv("RASTER_TEST_OUTPUT"), "ab");
    if (!file) return -1;
    for (uint32_t i = 0; i < height; ++i) {
        const auto row = static_cast<uint8_t *>(base) + shape.offset + i * shape.rowPitch;
        if (std::fwrite(row, 4, width, file) != width) return -1;
    }
    VK(UnmapMemory)(device.device, picture.memory);
    return std::fclose(file);
}
}

extern "C" VkResult ready_direct_vulkan_acquire_backend_v1(ReadyDirectVulkanBackendV1 *backend)
{
    auto library = dlopen(std::getenv("RASTER_TEST_ICD"), RTLD_LOCAL | RTLD_NOW);
    if (!library) return VK_ERROR_INITIALIZATION_FAILED;
    backend->icd_resolver = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vk_icdGetInstanceProcAddr"));
    backend->vendor_id = 0x1ae0;
    backend->device_id = 0xc0de;
    backend->release = [](void *) {};
    return backend->icd_resolver ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
}
extern "C" int ready_scanout_port_v1(ReadyScanoutPort *port)
{
    port->extension_count = 0;
    return 0;
}
extern "C" int ready_page_port_v1(ReadyPagePort *port)
{
    port->open = openStream;
    port->add = add;
    port->show = show;
    port->close = [](uint64_t) { return 0; };
    return 0;
}


extern "C" int ready_page_port_hdr_v1(ReadyPagePort *port)
{
    ready_page_port_v1(port);
    port->open = [](uint64_t *out) {
        if (!std::getenv("READY_TEST_HDR")) return -95;
        openStream(out);
        tenBit = true;
        return 0;
    };
    return 0;
}

extern "C" int ready_page_port_sdr10_v1(ReadyPagePort *port)
{
    ready_page_port_v1(port);
    port->open = [](uint64_t *out) {
        if (!std::getenv("READY_TEST_SDR10")) return -95;
        openStream(out);
        tenBit = true;
        return 0;
    };
    return 0;
}
