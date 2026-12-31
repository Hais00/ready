// SPDX-License-Identifier: GPL-3.0-only
// CPU-only. Exercise the x86-64 guest stubs and native decoder together.
// The low VA is a guest address. Only the test memory service translates it.
#undef NDEBUG
#include "../vulkan/ReadyLinuxFeatures.hpp"
#include "../vulkan/ReadyLinuxVulkan.hpp"
#include "../vulkan/ReadyVkCommands.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>

namespace {
constexpr uintptr_t low = 0x3240000;
constexpr size_t bytes = 65536;
uint8_t *shadow;
uint8_t native[bytes];
ReadyLinuxVulkan *decoder;
bool deny, failMap, mapped, released;
unsigned maps, unmaps, frees;
int protection;

void *translate(uint64_t a, size_t n)
{
    if (a > UINT32_MAX) return reinterpret_cast<void *>(a); // test structs, strings and ordinary maps
    if (deny || released || protection != (PROT_READ | PROT_WRITE) ||
        a < low || a - low >= bytes || n > bytes - (a - low)) return nullptr;
    return shadow + (a - low);
}
int copyIn(uint64_t a, void *target, size_t n)
{
    auto *p = translate(a, n);
    if (!p) return -1;
    std::memcpy(target, p, n);
    return 0;
}
int copyOut(uint64_t a, const void *value, size_t n)
{
    auto *p = translate(a, n);
    if (!p) return -1;
    std::memcpy(p, value, n);
    return 0;
}
int64_t copyString(uint64_t a, char *out, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (copyIn(a + i, out + i, 1)) return -1;
        if (!out[i]) return int64_t(i);
    }
    return -1;
}

// No placement support in the fake ICD. Only vkMapMemory may reach it.
VkResult extensions(VkPhysicalDevice, const char *, uint32_t *count, VkExtensionProperties *)
{
    *count = 0;
    return VK_SUCCESS;
}
void features(VkPhysicalDevice, VkPhysicalDeviceFeatures2 *info)
{
    for (auto *p = static_cast<VkBaseOutStructure *>(info->pNext); p; p = p->pNext)
        assert(p->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT);
}
void properties(VkPhysicalDevice, VkPhysicalDeviceProperties2 *info)
{
    assert(!info->pNext);
    info->properties.apiVersion = VK_API_VERSION_1_3;
}
PFN_vkVoidFunction instanceEntry(VkInstance, const char *name)
{
    assert(!std::strcmp(name, "vkGetPhysicalDeviceProperties2"));
    return reinterpret_cast<PFN_vkVoidFunction>(properties);
}
VkResult allocate(VkDevice, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *, VkDeviceMemory *out)
{
    assert(info->allocationSize == bytes);
    *out = reinterpret_cast<VkDeviceMemory>(native);
    return VK_SUCCESS;
}
VkResult map(VkDevice, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void **out)
{
    assert(!mapped && memory == reinterpret_cast<VkDeviceMemory>(native) && !flags && offset + size <= bytes);
    if (failMap) return VK_ERROR_MEMORY_MAP_FAILED;
    *out = native + offset;
    ++maps;
    mapped = true;
    return VK_SUCCESS;
}
void unmap(VkDevice, VkDeviceMemory)
{
    assert(mapped);
    ++unmaps;
    mapped = false;
}
void drop(VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) { assert(!mapped); ++frees; }
VkResult idle(VkDevice) { return VK_SUCCESS; }
PFN_vkVoidFunction deviceEntry(VkDevice, const char *name)
{
#define ENTRY(n, f) if (!std::strcmp(name, #n)) return reinterpret_cast<PFN_vkVoidFunction>(f)
    ENTRY(vkAllocateMemory, allocate);
    ENTRY(vkMapMemory, map);
    ENTRY(vkUnmapMemory, unmap);
    ENTRY(vkFreeMemory, drop);
    ENTRY(vkDeviceWaitIdle, idle);
#undef ENTRY
    return nullptr;
}
}

extern "C" void ready_vk_enter(ReadyLinuxMessage *message)
{
    const ReadyLinuxMemory access{copyIn, copyOut, copyString};
    if (message->value == RVK_MapMemory) assert(!message->args[4]); // placement is local to Linux
    message->status = decoder->dispatch(*message, access);
}

extern "C" int guest_protect(void *view, size_t n, int prot)
{
    if (uintptr_t(view) != low || n != bytes || released) return -1;
    protection = prot;
    return mprotect(shadow, n, prot);
}
extern "C" int guest_unmap(void *view, size_t n)
{
    if (uintptr_t(view) != low) return munmap(view, n);
    assert(n == bytes && !released && !mapped);
    released = true;
    return munmap(shadow, n);
}

int main()
{
    ReadyLinuxFeatures profile;
    VkDeviceCreateInfo host{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    assert(profile.prepare({}, extensions, features, host) == VK_SUCCESS);
    assert(!host.enabledExtensionCount);
    ReadyLinuxTransfer gpu{};
    gpu.resolve = deviceEntry;
    gpu.memory.memoryTypeCount = 1;
    gpu.memory.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    ReadyLinuxVulkan bridge({}, instanceEntry, {}, gpu, [](auto work) { return work(); }, {}, &profile);
    decoder = &bridge;
    VkInstance instance;
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    assert(vkCreateInstance(&ci, nullptr, &instance) == VK_SUCCESS);
    uint32_t count = 1;
    VkPhysicalDevice physical;
    assert(vkEnumeratePhysicalDevices(instance, &count, &physical) == VK_SUCCESS);
    VkExtensionProperties names[2];
    count = 2;
    assert(vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, names) == VK_SUCCESS && count == 2);
    const char *wanted[] = {VK_KHR_MAP_MEMORY_2_EXTENSION_NAME, VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME};
    for (unsigned i = 0; i < count; ++i) assert(!std::strcmp(names[i].extensionName, wanted[i]));

    VkPhysicalDeviceMapMemoryPlacedFeaturesEXT f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 featureList{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f};
    vkGetPhysicalDeviceFeatures2(physical, &featureList);
    assert(f.memoryMapPlaced && !f.memoryMapRangePlaced && f.memoryUnmapReserve);
    VkPhysicalDeviceMapMemoryPlacedPropertiesEXT p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 propertyList{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &p};
    vkGetPhysicalDeviceProperties2(physical, &propertyList);
    assert(propertyList.pNext == &p && p.minPlacedMemoryMapAlignment == 4096);

    VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue.queueCount = 1;
    VkDeviceCreateInfo create{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f};
    create.pQueueCreateInfos = &queue;
    create.queueCreateInfoCount = 1;
    create.enabledExtensionCount = 2;
    create.ppEnabledExtensionNames = wanted;
    VkDevice device;
    f.memoryMapRangePlaced = VK_TRUE;
    assert(vkCreateDevice(physical, &create, nullptr, &device) == VK_ERROR_FEATURE_NOT_PRESENT);
    f.memoryMapRangePlaced = VK_FALSE;
    assert(vkCreateDevice(physical, &create, nullptr, &device) == VK_SUCCESS);
    assert(!vkGetInstanceProcAddr(nullptr, "vkMapMemory2KHR"));
    auto place = reinterpret_cast<PFN_vkMapMemory2KHR>(vkGetDeviceProcAddr(device, "vkMapMemory2KHR"));
    auto release = reinterpret_cast<PFN_vkUnmapMemory2KHR>(vkGetInstanceProcAddr(instance, "vkUnmapMemory2KHR"));
    assert(place && release);
    assert(vkGetInstanceProcAddr(instance, "vkMapMemory2") == reinterpret_cast<PFN_vkVoidFunction>(place));
    assert(vkGetDeviceProcAddr(device, "vkUnmapMemory2") == reinterpret_cast<PFN_vkVoidFunction>(release));

    VkDeviceMemory memory;
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, bytes};
    assert(vkAllocateMemory(device, &alloc, nullptr, &memory) == VK_SUCCESS);
    shadow = static_cast<uint8_t *>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
    assert(shadow != MAP_FAILED);
    VkMemoryMapPlacedInfoEXT address{VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT, nullptr, reinterpret_cast<void *>(low)};
    VkMemoryMapInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, &address, VK_MEMORY_MAP_PLACED_BIT_EXT, memory, 0, VK_WHOLE_SIZE};
    VkMemoryUnmapInfoKHR end{VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR, nullptr, VK_MEMORY_UNMAP_RESERVE_BIT_EXT, memory};
    void *view = nullptr;
    const auto rejected = [&] { assert(place(device, &info, &view) == VK_ERROR_MEMORY_MAP_FAILED && !released && !mapped); };
    info.offset = 4096;
    rejected();
    info.offset = 0;
    info.size = 4096;
    rejected();
    info.size = VK_WHOLE_SIZE;
    info.pNext = nullptr;
    rejected();
    info.pNext = &address;
    address.pNext = &address;
    rejected();
    address.pNext = nullptr;
    address.pPlacedAddress = reinterpret_cast<void *>(low + bytes);
    rejected();
    address.pPlacedAddress = reinterpret_cast<void *>(low + 1);
    rejected();
    address.pPlacedAddress = reinterpret_cast<void *>(UINTPTR_MAX - 4095);
    rejected();
    assert(!maps);
    address.pPlacedAddress = reinterpret_cast<void *>(low);
    failMap = true;
    rejected();
    failMap = false;
    deny = true;
    rejected();
    deny = false;
    assert(maps == 1 && unmaps == 1 && !view);
    for (unsigned i = 1; i <= 3; ++i) {
        native[bytes - 1] = uint8_t(i);
        assert(place(device, &info, &view) == VK_SUCCESS && mapped && uintptr_t(view) == low);
        assert(shadow[bytes - 1] == i);
        shadow[0] = uint8_t(i);
        assert(place(device, &info, &view) == VK_ERROR_MEMORY_MAP_FAILED);
        end.flags = 2;
        assert(release(device, &end) == VK_ERROR_MEMORY_MAP_FAILED && mapped && !released);
        end.flags = VK_MEMORY_UNMAP_RESERVE_BIT_EXT;
        assert(release(device, &end) == VK_SUCCESS && !mapped && !released && protection == PROT_NONE);
        assert(native[0] == i);
        info.size = bytes;
    }
    assert(place(device, &info, &view) == VK_SUCCESS);
    vkFreeMemory(device, memory, nullptr);
    assert(released && !mapped && frees == 1 && maps == unmaps);

    assert(vkAllocateMemory(device, &alloc, nullptr, &memory) == VK_SUCCESS);
    VkMemoryMapInfoKHR ordinary{VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, nullptr, 0, memory, 64, 4096};
    assert(place(device, &ordinary, &view) == VK_SUCCESS && view != address.pPlacedAddress);
    vkUnmapMemory(device, memory);
    vkFreeMemory(device, memory, nullptr);
    assert(!mapped && frees == 2 && maps == unmaps);
    vkDestroyDevice(device, nullptr);
    vkDestroyInstance(instance, nullptr);
    assert(!bridge.statistics().outstanding);
    std::puts("WoW64 placed guest mappings ok");
}
