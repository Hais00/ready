// SPDX-License-Identifier: GPL-3.0-only
// How a guest imports a decoded picture (ReadyLinuxVulkan::imports), against a
// driver that records what reaches it.
#include "../vulkan/ReadyLinuxVulkan.hpp"
#include "../vulkan/ReadyVkCommands.h"
#include <vulkan/vulkan.h>
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace {
uint8_t data[8192];
int copyIn(uint64_t guest, void *target, size_t length)
{
    if (guest > sizeof data || length > sizeof data - guest) return -1;
    std::memcpy(target, data + guest, length);
    return 0;
}
int copyOut(uint64_t guest, const void *source, size_t length)
{
    if (guest > sizeof data || length > sizeof data - guest) return -1;
    std::memcpy(data + guest, source, length);
    return 0;
}
int64_t copyString(uint64_t guest, char *target, size_t length) { return copyIn(guest, target, length) ? -1 : int64_t(strnlen(target, length)); }
template<typename T> uint64_t put(uint64_t guest, const T &value) { assert(!copyOut(guest, &value, sizeof value)); return guest; }
template<typename T> T read(uint64_t guest) { T value; assert(!copyIn(guest, &value, sizeof value)); return value; }

constexpr VkFormat picture = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
constexpr uint64_t pitch = 1280, chroma = 1280 * 720, size = chroma * 3 / 2;
constexpr VkFormat page = VK_FORMAT_B8G8R8A8_UNORM;
constexpr uint64_t tiles = 0x0300000000606014;
uint64_t modifier, askedModifier;
VkImageAspectFlags aspect;
VkImageCreateInfo created;
VkPhysicalDeviceImageFormatInfo2 asked;
VkDeviceSize boundAt;
VkImageMemoryBarrier barrier;
unsigned frees, allocations;

VKAPI_ATTR VkResult VKAPI_CALL createImage(VkDevice, const VkImageCreateInfo *info, const VkAllocationCallbacks *, VkImage *image)
{
    created = *info;
    modifier = 0;
    if (info->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) {
        const auto *told = static_cast<const VkImageDrmFormatModifierExplicitCreateInfoEXT *>(info->pNext);
        assert(told->sType == VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT && !told->pNext);
        assert(told->drmFormatModifierPlaneCount == 1 && told->pPlaneLayouts->rowPitch == pitch);
        modifier = told->drmFormatModifier;
    }
    *image = reinterpret_cast<VkImage>(uintptr_t(0x51));
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroyImage(VkDevice, VkImage, const VkAllocationCallbacks *) {}
VKAPI_ATTR void VKAPI_CALL requirements(VkDevice, VkImage, VkMemoryRequirements *out) { *out = {size, 256, 0b101}; }
VKAPI_ATTR void VKAPI_CALL layout(VkDevice, VkImage, const VkImageSubresource *plane, VkSubresourceLayout *out)
{
    aspect = plane->aspectMask;
    *out = {plane->aspectMask == VK_IMAGE_ASPECT_PLANE_1_BIT ? chroma : 0, chroma, pitch, 0, 0};
}
VKAPI_ATTR VkResult VKAPI_CALL bindImage(VkDevice, VkImage, VkDeviceMemory memory, VkDeviceSize offset)
{
    assert(memory == reinterpret_cast<VkDeviceMemory>(uintptr_t(0x77)));
    boundAt = offset;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL allocate(VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *) { ++allocations; return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
VKAPI_ATTR void VKAPI_CALL release(VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) { ++frees; }
VKAPI_ATTR VkResult VKAPI_CALL waitIdle(VkDevice) { return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL createPool(VkDevice, const VkCommandPoolCreateInfo *, const VkAllocationCallbacks *, VkCommandPool *pool) { *pool = reinterpret_cast<VkCommandPool>(uintptr_t(0x61)); return VK_SUCCESS; }
VKAPI_ATTR void VKAPI_CALL destroyPool(VkDevice, VkCommandPool, const VkAllocationCallbacks *) {}
VKAPI_ATTR VkResult VKAPI_CALL commandBuffers(VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *out) { *out = reinterpret_cast<VkCommandBuffer>(uintptr_t(0x62)); return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL beginCommands(VkCommandBuffer, const VkCommandBufferBeginInfo *) { return VK_SUCCESS; }
VKAPI_ATTR void VKAPI_CALL pipelineBarrier(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags, uint32_t,
    const VkMemoryBarrier *, uint32_t, const VkBufferMemoryBarrier *, uint32_t count, const VkImageMemoryBarrier *images)
{
    assert(count == 1);
    barrier = *images;
}
VKAPI_ATTR void VKAPI_CALL formatProperties(VkPhysicalDevice, VkFormat, VkFormatProperties *out) { *out = {VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT, 0, 0}; }
VKAPI_ATTR void VKAPI_CALL formatProperties2(VkPhysicalDevice, VkFormat, VkFormatProperties2 *out)
{
    out->formatProperties = {VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT, 0, 0};
    auto *list = static_cast<VkDrmFormatModifierPropertiesListEXT *>(out->pNext);
    if (!list || list->sType != VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT) return;
    const VkDrmFormatModifierPropertiesEXT all[]{{0, 1, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
        {tiles, 1, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT}, {tiles + 1, 2, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT}};
    list->drmFormatModifierCount = 3;
    if (list->pDrmFormatModifierProperties) std::copy_n(all, 3, list->pDrmFormatModifierProperties);
}
VKAPI_ATTR VkResult VKAPI_CALL imageFormat2(VkPhysicalDevice, const VkPhysicalDeviceImageFormatInfo2 *info, VkImageFormatProperties2 *out)
{
    asked = *info;
    askedModifier = 0;
    if (const auto *drm = static_cast<const VkPhysicalDeviceImageDrmFormatModifierInfoEXT *>(info->pNext)) {
        assert(drm->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT && !drm->pNext);
        askedModifier = drm->drmFormatModifier;
    }
    for (auto *next = static_cast<VkBaseOutStructure *>(out->pNext); next; next = next->pNext)
        assert(next->sType != VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES); // it was not told of the import
    out->imageFormatProperties = {{16384, 16384, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, 1u << 31};
    return VK_SUCCESS;
}

PFN_vkVoidFunction find(const char *name)
{
#define F(vk, fn) if (!std::strcmp(name, vk)) return reinterpret_cast<PFN_vkVoidFunction>(fn);
    F("vkCreateImage", createImage) F("vkDestroyImage", destroyImage) F("vkGetImageMemoryRequirements", requirements)
    F("vkGetImageSubresourceLayout", layout) F("vkBindImageMemory", bindImage) F("vkAllocateMemory", allocate)
    F("vkFreeMemory", release) F("vkDeviceWaitIdle", waitIdle) F("vkCreateCommandPool", createPool)
    F("vkDestroyCommandPool", destroyPool) F("vkAllocateCommandBuffers", commandBuffers) F("vkCmdPipelineBarrier", pipelineBarrier)
    F("vkBeginCommandBuffer", beginCommands)
    F("vkGetPhysicalDeviceFormatProperties", formatProperties) F("vkGetPhysicalDeviceFormatProperties2", formatProperties2)
    F("vkGetPhysicalDeviceImageFormatProperties2", imageFormat2)
#undef F
    return nullptr;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL deviceProc(VkDevice, const char *name) { return find(name); }
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL instanceProc(VkInstance, const char *name) { return find(name); }

struct Guest {
    ReadyLinuxVulkan state;
    ReadyLinuxMemory memory{copyIn, copyOut, copyString};
    uint64_t physical = 0, device = 0;

    explicit Guest(const ReadyLinuxTransfer &gpu, bool pictures, std::weak_ptr<int> *lease = nullptr, bool tiled = false)
        : state(reinterpret_cast<VkInstance>(uintptr_t(1)), instanceProc, {}, gpu, [](auto work) { return work(); })
    {
        if (pictures) state.imports([lease](uint64_t id) {
            if (id != 9) return ReadyLinuxVulkan::Import{};
            const auto held = std::make_shared<int>(0);
            if (lease) *lease = held;
            return ReadyLinuxVulkan::Import{reinterpret_cast<VkDeviceMemory>(uintptr_t(0x77)), size + 4096, 0b100, held};
        }, tiled);
        put(256, VkInstanceCreateInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO});
        assert(!call(RVK_CreateInstance, {256, 0, 64}));
        put(80, uint32_t(1));
        assert(!call(RVK_EnumeratePhysicalDevices, {read<uint64_t>(64), 80, 88}));
        physical = read<uint64_t>(88);
        const float priority = 1;
        VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queue.queueCount = 1;
        queue.pQueuePriorities = reinterpret_cast<const float *>(put(512, priority));
        VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        info.queueCreateInfoCount = 1;
        info.pQueueCreateInfos = reinterpret_cast<const VkDeviceQueueCreateInfo *>(put(576, queue));
        if (pictures) {
            std::strcpy(reinterpret_cast<char *>(data + 920), VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
            info.enabledExtensionCount = 1;
            info.ppEnabledExtensionNames = reinterpret_cast<const char *const *>(put(900, uint64_t(920)));
        }
        assert(!call(RVK_CreateDevice, {physical, put(640, info), 0, 96}));
        device = read<uint64_t>(96);
    }
    int32_t call(uint32_t op, std::initializer_list<uint64_t> args)
    {
        ReadyLinuxMessage request{sizeof request, READY_LINUX_VULKAN, -1, op};
        std::copy(args.begin(), args.end(), request.args);
        return state.dispatch(request, memory);
    }
    uint32_t extensions()
    {
        put(80, uint32_t(0));
        assert(!call(RVK_EnumerateDeviceExtensionProperties, {physical, 0, 80, 0}));
        return read<uint32_t>(80);
    }
    // The image as ANGLE makes it: tiling by modifier, with the layout it was told.
    int32_t image(uint64_t rowPitch, uint64_t start, uint64_t modifier = 0, VkFormat format = picture, VkExtent3D extent = {1280, 720, 1})
    {
        const VkSubresourceLayout planes[2]{{start, 0, rowPitch, 0, 0}, {start + chroma, 0, rowPitch, 0, 0}};
        VkImageDrmFormatModifierExplicitCreateInfoEXT layout{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT};
        layout.drmFormatModifier = modifier;
        layout.drmFormatModifierPlaneCount = format == picture ? 2 : 1;
        layout.pPlaneLayouts = reinterpret_cast<const VkSubresourceLayout *>(put(1024, planes));
        VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        external.pNext = reinterpret_cast<const void *>(put(1152, layout));
        external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.pNext = reinterpret_cast<const void *>(put(1216, external));
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = extent;
        info.mipLevels = info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        return call(RVK_CreateImage, {device, put(1280, info), 0, 104});
    }
    int32_t import(uint64_t id, uint32_t type = 2)
    {
        VkImportMemoryFdInfoKHR fd{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
        fd.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        fd.fd = 40;
        VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        info.pNext = reinterpret_cast<const void *>(put(1024, fd));
        info.allocationSize = size;
        info.memoryTypeIndex = type;
        return call(RVK_AllocateMemory, {device, put(1100, info), 0, 112, id});
    }
    int32_t bind() { return call(RVK_BindImageMemory, {device, read<uint64_t>(104), read<uint64_t>(112), 0}); }
    int32_t families(uint32_t from, uint32_t to)
    {
        VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        assert(!call(RVK_CreateCommandPool, {device, put(1024, pool), 0, 120}));
        VkCommandBufferAllocateInfo buffers{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        std::memcpy(&buffers.commandPool, data + 120, 8);
        buffers.commandBufferCount = 1;
        assert(!call(RVK_AllocateCommandBuffers, {device, put(1024, buffers), 128}));
        assert(!call(RVK_BeginCommandBuffer, {read<uint64_t>(128), put(1024, VkCommandBufferBeginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO})}));
        VkImageMemoryBarrier image{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        image.srcQueueFamilyIndex = from;
        image.dstQueueFamilyIndex = to;
        std::memcpy(&image.image, data + 104, 8);
        image.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        return call(RVK_CmdPipelineBarrier, {read<uint64_t>(128), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                             0, 0, 0, 0, 0, 1, put(1024, image)});
    }
    int32_t query(VkFormat format, uint64_t modifier, bool empty)
    {
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT drm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT};
        drm.drmFormatModifier = modifier;
        if (empty) drm.pNext = reinterpret_cast<const void *>(put(1400, VkBaseInStructure{}));
        VkPhysicalDeviceExternalImageFormatInfo external{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
        external.pNext = reinterpret_cast<const void *>(put(1024, drm));
        external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkPhysicalDeviceImageFormatInfo2 info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
        info.pNext = reinterpret_cast<const void *>(put(1100, external));
        info.format = format;
        info.type = VK_IMAGE_TYPE_2D;
        info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        VkImageFormatProperties2 out{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
        out.pNext = reinterpret_cast<void *>(put(1200, VkExternalImageFormatProperties{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES}));
        return call(RVK_GetPhysicalDeviceImageFormatProperties2, {physical, put(1150, info), put(1250, out)});
    }
};
}

int main()
{
    ReadyLinuxTransfer gpu{};
    gpu.resolve = deviceProc;
    gpu.family = 3;
    gpu.memory.memoryTypeCount = 3;
    gpu.memory.memoryTypes[2].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    {
        // Without pictures the guest sees nothing of this and cannot use it.
        Guest guest(gpu, false);
        assert(guest.extensions() == 0);
        assert(guest.image(pitch, 0) < 0 && guest.import(9) < 0 && guest.query(picture, 0, false) < 0);
    }
    std::weak_ptr<int> lease;
    {
        Guest guest(gpu, true, &lease);
        assert(guest.extensions() == 4);

        assert(!guest.query(picture, 0, true) && asked.tiling == VK_IMAGE_TILING_LINEAR && !asked.pNext);
        const auto answer = read<VkExternalImageFormatProperties>(1200);
        assert(answer.externalMemoryProperties.externalMemoryFeatures == VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT);
        assert(answer.externalMemoryProperties.compatibleHandleTypes == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);
        assert(guest.query(picture, 5, false) == VK_ERROR_FORMAT_NOT_SUPPORTED);
        assert(guest.query(VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16, 0, false) == VK_ERROR_FORMAT_NOT_SUPPORTED);

        VkDrmFormatModifierPropertiesListEXT list{VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
        list.drmFormatModifierCount = 4;
        list.pDrmFormatModifierProperties = reinterpret_cast<VkDrmFormatModifierPropertiesEXT *>(uintptr_t(1500));
        VkFormatProperties2 properties{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2};
        properties.pNext = reinterpret_cast<void *>(put(1450, list));
        assert(!guest.call(RVK_GetPhysicalDeviceFormatProperties2, {guest.physical, picture, put(1600, properties)}));
        assert(read<decltype(list)>(1450).drmFormatModifierCount == 1);
        const auto linear = read<VkDrmFormatModifierPropertiesEXT>(1500);
        assert(linear.drmFormatModifier == 0 && linear.drmFormatModifierPlaneCount == 2 &&
               linear.drmFormatModifierTilingFeatures == VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
        put(1450, list);
        assert(!guest.call(RVK_GetPhysicalDeviceFormatProperties2, {guest.physical, VK_FORMAT_R8G8B8A8_UNORM, put(1600, properties)}));
        assert(read<decltype(list)>(1450).drmFormatModifierCount == 0);

        assert(guest.import(8) == VK_ERROR_INVALID_EXTERNAL_HANDLE); // no such picture
        assert(guest.import(9, 0) < 0);                              // memory of another type
        assert(!guest.import(9) && !lease.expired() && !allocations);
        assert(guest.image(pitch, 0, 5) < 0 && guest.image(pitch, 0, 0, VK_FORMAT_R8_UNORM) < 0);

        assert(!guest.image(pitch, 0) && created.tiling == VK_IMAGE_TILING_LINEAR && !created.pNext);
        assert(!guest.bind() && boundAt == 0);
        assert(!guest.image(pitch, 256) && !guest.bind() && boundAt == 256); // a picture inside the memory
        assert(!guest.image(pitch, 8192) && guest.bind() < 0);               // past its end
        assert(!guest.image(pitch, 0, 0, picture, {1279, 719, 1}) && created.extent.width == 1280 && created.extent.height == 720);
        assert(!guest.image(pitch + 64, 0) && guest.bind() == VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT);

        assert(!guest.families(VK_QUEUE_FAMILY_FOREIGN_EXT, 0));
        assert(barrier.srcQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED && barrier.dstQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED);
        assert(!guest.families(0, 0) && barrier.srcQueueFamilyIndex == 3);
        assert(guest.families(7, 0) < 0);

        // Mapped memory is copied through the guest: a picture never is.
        assert(guest.call(RVK_MapMemory, {guest.device, read<uint64_t>(112), 0, VK_WHOLE_SIZE, 0, 136}) < 0);
        guest.call(RVK_FreeMemory, {guest.device, read<uint64_t>(112), 0});
        assert(lease.expired() && !frees); // the owner's memory is the owner's to free
        assert(!guest.import(9) && !lease.expired());
    }
    assert(lease.expired() && !frees);
    {
        // The driver of the card draws pages into images with its own modifier.
        Guest guest(gpu, true, &lease, true);
        VkDrmFormatModifierPropertiesListEXT list{VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
        VkFormatProperties2 properties{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2};
        const auto offers = [&](VkFormat format, uint32_t room) {
            list.drmFormatModifierCount = room;
            list.pDrmFormatModifierProperties = room ? reinterpret_cast<VkDrmFormatModifierPropertiesEXT *>(uintptr_t(1500)) : nullptr;
            properties.pNext = reinterpret_cast<void *>(put(1450, list));
            assert(!guest.call(RVK_GetPhysicalDeviceFormatProperties2, {guest.physical, format, put(1600, properties)}));
            return read<decltype(list)>(1450).drmFormatModifierCount;
        };
        assert(offers(page, 0) == 2 && offers(page, 1) == 1 && offers(page, 4) == 2 && offers(picture, 4) == 1);
        assert(offers(page, 4) == 2 && read<VkDrmFormatModifierPropertiesEXT>(1500 + sizeof(VkDrmFormatModifierPropertiesEXT)).drmFormatModifier == tiles);
        assert(!guest.query(page, tiles, true) && asked.tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT && askedModifier == tiles);
        assert(!guest.query(page, 0, true) && asked.tiling == VK_IMAGE_TILING_LINEAR && !askedModifier);
        assert(guest.query(picture, tiles, false) == VK_ERROR_FORMAT_NOT_SUPPORTED);

        assert(!guest.import(9) && guest.image(pitch, 0, tiles) < 0); // a decoded picture is linear
        assert(!guest.image(pitch, 0, tiles, page) && created.tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT && modifier == tiles);
        assert(!guest.bind() && !boundAt && aspect == VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT);
        put(1700, VkImageDrmFormatModifierPropertiesEXT{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT});
        assert(!guest.call(RVK_GetImageDrmFormatModifierPropertiesEXT, {guest.device, read<uint64_t>(104), 1700}));
        assert(read<VkImageDrmFormatModifierPropertiesEXT>(1700).drmFormatModifier == tiles);
        assert(!guest.image(pitch, 0, 0, page) && created.tiling == VK_IMAGE_TILING_LINEAR && !guest.bind() && aspect == VK_IMAGE_ASPECT_COLOR_BIT);
    }
    {
        Guest guest(gpu, true, &lease);
        assert(guest.query(page, tiles, false) == VK_ERROR_FORMAT_NOT_SUPPORTED && guest.image(pitch, 0, tiles, page) < 0);
    }
    std::puts("PASS: picture import");
}
