// SPDX-License-Identifier: GPL-3.0-only
// CPU-only. An owner that serves one process opens an instance with the name that the
// guest gave its own, and a new device for each device of the guest. The device has a
// second queue that only copies, where the card has one.
#undef NDEBUG
#include "../vulkan/ReadyLinuxFeatures.hpp"
#include "../vulkan/ReadyLinuxVulkan.hpp"
#include "../vulkan/ReadyVkCommands.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {
constexpr uint64_t base = 0x100000; // guest addresses are not host addresses
uint8_t data[4096];
int copyIn(uint64_t guest, void *target, size_t length)
{
    if (guest < base || guest - base > sizeof(data) || length > sizeof(data) - (guest - base)) return -1;
    std::memcpy(target, data + (guest - base), length);
    return 0;
}
int copyOut(uint64_t guest, const void *source, size_t length)
{
    if (guest < base || guest - base > sizeof(data) || length > sizeof(data) - (guest - base)) return -1;
    std::memcpy(data + (guest - base), source, length);
    return 0;
}
int64_t copyString(uint64_t guest, char *target, size_t length)
{
    for (size_t i = 0; i < length; ++i) {
        if (copyIn(guest + i, target + i, 1)) return -1;
        if (!target[i]) return int64_t(i);
    }
    return -1;
}
template<typename T> void put(uint64_t offset, const T &value) { assert(!copyOut(base + offset, &value, sizeof(value))); }
template<typename T> T read(uint64_t offset)
{
    T value;
    assert(!copyIn(base + offset, &value, sizeof(value)));
    return value;
}
template<typename H> H handle(uintptr_t value) { return reinterpret_cast<H>(value); }

// The driver. A device is its number, and the engine of the instance decides the size.
VkDevice device;
unsigned fences;
VkResult makeFence(VkDevice on, const VkFenceCreateInfo *, const VkAllocationCallbacks *, VkFence *out)
{
    assert(on == device);
    *out = handle<VkFence>(0x5000 + ++fences);
    return VK_SUCCESS;
}
VkResult idle(VkDevice on) { assert(on == device); return VK_SUCCESS; }
void destroyFence(VkDevice on, VkFence, const VkAllocationCallbacks *) { assert(on == device); --fences; }

// Its families, as an NVIDIA card has them: the guest sees the first and the third.
constexpr VkQueueFamilyProperties cardFamilies[] = {
    {VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT | VK_QUEUE_SPARSE_BINDING_BIT, 16, 64, {1, 1, 1}},
    {VK_QUEUE_VIDEO_DECODE_BIT_KHR | VK_QUEUE_TRANSFER_BIT, 1, 32, {1, 1, 1}},
    {VK_QUEUE_TRANSFER_BIT | VK_QUEUE_SPARSE_BINDING_BIT, 2, 48, {2, 2, 1}}};
void queueFamilies(VkPhysicalDevice, uint32_t *count, VkQueueFamilyProperties *out)
{
    if (out) std::copy_n(cardFamilies, *count, out);
    *count = 3;
}
const auto draws = handle<VkQueue>(0x71), copies = handle<VkQueue>(0x72);
VkQueue used;
VkResult submitResult = VK_SUCCESS;
const auto binary = handle<VkSemaphore>(0x7501), timeline = handle<VkSemaphore>(0x7502);
constexpr uint64_t ticket = (uint64_t(1) << 40) + 7;
VkResult makeSemaphore(VkDevice, const VkSemaphoreCreateInfo *info, const VkAllocationCallbacks *, VkSemaphore *out)
{
    const auto *type = static_cast<const VkSemaphoreTypeCreateInfo *>(info->pNext);
    *out = type && type->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE ? timeline : binary;
    return VK_SUCCESS;
}
void destroySemaphore(VkDevice, VkSemaphore, const VkAllocationCallbacks *) {}
std::vector<uint32_t> named; // the families in the last call
unsigned pools, buffers, images;
std::atomic<bool> stuck, waiting; // a queue that waits for what the other one brings
VkResult submit(VkQueue queue, uint32_t count, const VkSubmitInfo *list, VkFence)
{
    used = queue;
    if (count == 2) {
        const auto *signal = static_cast<const VkTimelineSemaphoreSubmitInfo *>(list[0].pNext);
        const auto *wait = static_cast<const VkTimelineSemaphoreSubmitInfo *>(list[1].pNext);
        assert(signal && !signal->pNext && signal->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
        assert(wait && !wait->pNext && wait->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
        assert(!signal->pWaitSemaphoreValues && !wait->pSignalSemaphoreValues);
        assert(list[0].signalSemaphoreCount == 2 && signal->signalSemaphoreValueCount == 2);
        assert(list[0].pSignalSemaphores[0] == binary && list[0].pSignalSemaphores[1] == timeline);
        assert(list[1].waitSemaphoreCount == 2 && wait->waitSemaphoreValueCount == 2);
        assert(list[1].pWaitSemaphores[0] == binary && list[1].pWaitSemaphores[1] == timeline);
        assert(signal->pSignalSemaphoreValues[1] == ticket && wait->pWaitSemaphoreValues[1] == ticket);
        assert(list[1].pWaitDstStageMask[1] == VK_PIPELINE_STAGE_TRANSFER_BIT);
    }
    if (count) stuck = false;
    return submitResult;
}
VkResult submit2(VkQueue queue, uint32_t, const VkSubmitInfo2 *, VkFence) { used = queue; return submitResult; }
VkResult waitFences(VkDevice, uint32_t count, const VkFence *list, VkBool32, uint64_t)
{
    assert(count == 1 && *list && fences);
    waiting = true;
    for (int i = 0; stuck && i < 5000; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    waiting = false;
    return stuck ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
}
VkResult makePool(VkDevice, const VkCommandPoolCreateInfo *info, const VkAllocationCallbacks *, VkCommandPool *out)
{
    named = {info->queueFamilyIndex};
    *out = handle<VkCommandPool>(0x6000 + ++pools);
    return VK_SUCCESS;
}
std::vector<VkCommandBufferLevel> levels;
unsigned executions, releases, transfers;
VkResult resetResult = VK_SUCCESS;
VkResult makeCommands(VkDevice, const VkCommandBufferAllocateInfo *info, VkCommandBuffer *out)
{
    assert(info->commandBufferCount == 1 && uintptr_t(info->commandPool) < base);
    levels.push_back(info->level);
    *out = handle<VkCommandBuffer>(0x8000 + levels.size());
    return VK_SUCCESS;
}
VkResult beginCommands(VkCommandBuffer cmd, const VkCommandBufferBeginInfo *info)
{
    assert(bool(info->pInheritanceInfo) == (levels.at(uintptr_t(cmd) - 0x8001) == VK_COMMAND_BUFFER_LEVEL_SECONDARY));
    if (auto *inherit = info->pInheritanceInfo) {
        assert(inherit->sType == VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO);
        assert(!inherit->renderPass && !inherit->framebuffer && !inherit->pNext);
    }
    return VK_SUCCESS;
}
VkResult endCommands(VkCommandBuffer) { return VK_SUCCESS; }
VkResult resetCommands(VkCommandBuffer, VkCommandBufferResetFlags) { return resetResult; }
VkResult resetPool(VkDevice, VkCommandPool, VkCommandPoolResetFlags) { return resetResult; }
void releaseCommands(VkDevice, VkCommandPool, uint32_t count, const VkCommandBuffer *list)
{
    assert(count == 1 && levels.at(uintptr_t(list[0]) - 0x8001) == VK_COMMAND_BUFFER_LEVEL_SECONDARY);
    ++releases;
}
void executeCommands(VkCommandBuffer cmd, uint32_t count, const VkCommandBuffer *list)
{
    assert(levels.at(uintptr_t(cmd) - 0x8001) == VK_COMMAND_BUFFER_LEVEL_PRIMARY && count && list);
    for (uint32_t i = 0; i < count; ++i)
        assert(levels.at(uintptr_t(list[i]) - 0x8001) == VK_COMMAND_BUFFER_LEVEL_SECONDARY);
    ++executions;
}
void copyCommands(VkCommandBuffer cmd, const VkCopyBufferInfo2 *info)
{
    assert(levels.at(uintptr_t(cmd) - 0x8001) == VK_COMMAND_BUFFER_LEVEL_SECONDARY);
    assert(info->srcBuffer == handle<VkBuffer>(0x7001) && info->dstBuffer == handle<VkBuffer>(0x7002));
    assert(info->regionCount == 1 && !info->pNext && !info->pRegions->pNext && info->pRegions->size == 16);
    ++transfers;
}
void destroyPool(VkDevice, VkCommandPool, const VkAllocationCallbacks *) { --pools; }
VkResult makeBuffer(VkDevice, const VkBufferCreateInfo *info, const VkAllocationCallbacks *, VkBuffer *out)
{
    assert((info->sharingMode == VK_SHARING_MODE_CONCURRENT) == (info->queueFamilyIndexCount == 2));
    named.assign(info->pQueueFamilyIndices, info->pQueueFamilyIndices + info->queueFamilyIndexCount);
    *out = handle<VkBuffer>(0x7000 + ++buffers);
    return VK_SUCCESS;
}
VkResult makeImage(VkDevice, const VkImageCreateInfo *info, const VkAllocationCallbacks *, VkImage *out)
{
    assert((info->sharingMode == VK_SHARING_MODE_CONCURRENT) == (info->queueFamilyIndexCount > 1));
    named.assign(info->pQueueFamilyIndices, info->pQueueFamilyIndices + info->queueFamilyIndexCount);
    *out = handle<VkImage>(0x9000 + ++images);
    return VK_SUCCESS;
}
void destroyImage(VkDevice, VkImage, const VkAllocationCallbacks *) { --images; }
void imageNeeds(VkDevice, VkImage, VkMemoryRequirements *out) { *out = {4096, 4096, 1}; }
VkResult makeMemory(VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *out) { *out = handle<VkDeviceMemory>(0xa000); return VK_SUCCESS; }
void freeMemory(VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) {}
VkResult bindImage(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) { return VK_SUCCESS; }
void destroyBuffer(VkDevice, VkBuffer, const VkAllocationCallbacks *) { --buffers; }
void barrier(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags, uint32_t, const VkMemoryBarrier *,
             uint32_t count, const VkBufferMemoryBarrier *list, uint32_t, const VkImageMemoryBarrier *)
{
    assert(count == 1);
    named = {list->srcQueueFamilyIndex, list->dstQueueFamilyIndex};
}
PFN_vkVoidFunction deviceFunction(VkDevice on, const char *name)
{
    assert(on == device);
#define ENTRY(vk, fn) if (!std::strcmp(name, #vk)) return reinterpret_cast<PFN_vkVoidFunction>(fn)
    ENTRY(vkQueueSubmit, submit);
    ENTRY(vkCreateSemaphore, makeSemaphore);
    ENTRY(vkDestroySemaphore, destroySemaphore);
    ENTRY(vkQueueSubmit2, submit2);
    ENTRY(vkWaitForFences, waitFences);
    ENTRY(vkCreateImage, makeImage);
    ENTRY(vkDestroyImage, destroyImage);
    ENTRY(vkGetImageMemoryRequirements, imageNeeds);
    ENTRY(vkAllocateMemory, makeMemory);
    ENTRY(vkFreeMemory, freeMemory);
    ENTRY(vkBindImageMemory, bindImage);
    ENTRY(vkCreateCommandPool, makePool);
    ENTRY(vkDestroyCommandPool, destroyPool);
    ENTRY(vkAllocateCommandBuffers, makeCommands);
    ENTRY(vkBeginCommandBuffer, beginCommands);
    ENTRY(vkEndCommandBuffer, endCommands);
    ENTRY(vkResetCommandBuffer, resetCommands);
    ENTRY(vkResetCommandPool, resetPool);
    ENTRY(vkFreeCommandBuffers, releaseCommands);
    ENTRY(vkCmdExecuteCommands, executeCommands);
    ENTRY(vkCmdCopyBuffer2, copyCommands);
    ENTRY(vkCreateBuffer, makeBuffer);
    ENTRY(vkDestroyBuffer, destroyBuffer);
    ENTRY(vkCmdPipelineBarrier, barrier);
#undef ENTRY
    if (!std::strcmp(name, "vkCreateFence")) return reinterpret_cast<PFN_vkVoidFunction>(makeFence);
    if (!std::strcmp(name, "vkDeviceWaitIdle")) return reinterpret_cast<PFN_vkVoidFunction>(idle);
    if (!std::strcmp(name, "vkDestroyFence")) return reinterpret_cast<PFN_vkVoidFunction>(destroyFence);
    return nullptr;
}
VkDeviceSize sizeOf(VkPhysicalDevice card, VkDescriptorType) { return card == handle<VkPhysicalDevice>(0x24) ? 24 : 16; }
PFN_vkVoidFunction instanceFunction(VkInstance instance, const char *name)
{
    assert(instance);
    if (!std::strcmp(name, "vkGetPhysicalDeviceQueueFamilyProperties")) return reinterpret_cast<PFN_vkVoidFunction>(queueFamilies);
    return std::strcmp(name, "vkGetPhysicalDeviceDescriptorSizeEXT") ? nullptr : reinterpret_cast<PFN_vkVoidFunction>(sizeOf);
}
}

int main()
{
    ReadyLinuxFeatures profile;
    profile.heap.descriptorHeap = VK_TRUE;
    std::vector<std::string> opened;
    VkResult answer = VK_SUCCESS;
    bool second = false; // the owner has a queue that only copies
    unsigned shown = 0;
    ReadyLinuxVulkan state({}, nullptr, {}, {}, [](auto work) { return work(); }, [&](VkImage image, VkFormat, VkExtent2D) { shown += image != VK_NULL_HANDLE; return VK_SUCCESS; });
    state.opens([&](const ReadyLinuxVulkan::Application &guest, bool wanted, ReadyLinuxVulkan::Native &native) {
        opened.push_back(guest.engine + (wanted ? " device" : ""));
        assert(guest.engine.empty() || (guest.name == "game.exe" && guest.version == 7 && guest.engineVersion == 9 && guest.api == VK_API_VERSION_1_3));
        assert(!fences); // the guest's objects are gone before their device
        if (answer) return answer;
        native.instance = handle<VkInstance>(1);
        native.resolve = instanceFunction;
        native.physical = handle<VkPhysicalDevice>(guest.engine == "vkd3d" ? 0x24 : 0x16);
        native.features = &profile;
        native.gpu.resolve = deviceFunction;
        native.gpu.queue = draws;
        native.gpu.memory.memoryTypeCount = 1;
        native.gpu.memory.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        if (second) native.gpu.copyFamily = ReadyLinuxTransfer::copyOnly(cardFamilies, 3);
        if (wanted) native.gpu.device = device = handle<VkDevice>(uintptr_t(device) + 1);
        if (wanted && second) native.gpu.copy = copies;
        return VK_SUCCESS;
    });
    const ReadyLinuxMemory memory{copyIn, copyOut, copyString};
    uint64_t first = 0, instance = 0;
    const auto call = [&](uint32_t op, std::initializer_list<uint64_t> args) {
        ReadyLinuxMessage request{sizeof(request), READY_LINUX_VULKAN, -1, op};
        std::copy(args.begin(), args.end(), request.args);
        const auto status = state.dispatch(request, memory);
        first = request.args[0];
        return status;
    };
    const auto card = [&](const std::string &engine) {
        std::vector<char> text(engine.begin(), engine.end());
        text.push_back(0);
        assert(!copyOut(base + 1024, text.data(), text.size()));
        put(512, std::array<char, 9>{"game.exe"});
        put(256, VkApplicationInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, reinterpret_cast<const char *>(base + 512), 7,
                                   reinterpret_cast<const char *>(base + 1024), 9, VK_API_VERSION_1_3});
        VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        info.pApplicationInfo = reinterpret_cast<const VkApplicationInfo *>(base + 256);
        put(0, info);
        assert(call(RVK_CreateInstance, {base, 0, base + 128}) == VK_SUCCESS);
        put(136, uint32_t(1));
        assert(call(RVK_EnumeratePhysicalDevices, {read<uint64_t>(128), base + 136, base + 144}) == VK_SUCCESS);
        instance = read<uint64_t>(128);
        return read<uint64_t>(144);
    };
    const auto size = [&](uint64_t physical) {
        assert(call(RVK_GetPhysicalDeviceDescriptorSizeEXT, {physical, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}) == VK_SUCCESS);
        return first;
    };
    const auto open = [&](uint64_t physical, std::vector<uint32_t> wanted = {0}) {
        for (size_t i = 0; i < wanted.size(); ++i) {
            VkDeviceQueueCreateInfo family{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
            family.queueFamilyIndex = wanted[i];
            family.queueCount = 1;
            put(256 + i * sizeof(family), family);
        }
        VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        info.queueCreateInfoCount = uint32_t(wanted.size());
        info.pQueueCreateInfos = reinterpret_cast<const VkDeviceQueueCreateInfo *>(base + 256);
        put(0, info);
        return call(RVK_CreateDevice, {physical, base, 0, base + 128});
    };
    const auto told = [&](std::initializer_list<const char *> expected) {
        const bool same = std::equal(opened.begin(), opened.end(), expected.begin(), expected.end());
        opened.clear();
        return same;
    };
    const auto fence = [&](uint64_t on) {
        put(0, VkFenceCreateInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO});
        return call(RVK_CreateFence, {on, base, 0, base + 136});
    };

    // As a Direct3D 12 game starts: DXGI first, then vkd3d-proton. Each hears its own driver.
    const auto dxgi = card("DXVK"), direct3d = card("vkd3d");
    assert(dxgi != direct3d && told({}));
    assert(size(dxgi) == 16 && size(dxgi) == 16 && told({"DXVK"}));
    assert(size(direct3d) == 24 && told({"vkd3d"}));
    assert(call(RVK_GetPhysicalDeviceDescriptorSizeEXT, {direct3d + 1000, 0}) < 0 && told({}));

    assert(open(direct3d) == VK_SUCCESS && told({"vkd3d device"}));
    const auto one = read<uint64_t>(128);
    const auto native = device;
    assert(fence(one) == VK_SUCCESS && fences == 1);
    assert(size(dxgi) == 24 && told({})); // the device's instance answers, there is no other
    assert(open(dxgi) == VK_ERROR_FEATURE_NOT_PRESENT && told({}));

    // It closes that one, still with a fence, and opens another. Then a Direct3D 11 one.
    assert(call(RVK_DestroyDevice, {one}) == VK_SUCCESS && !fences && told({}));
    assert(open(direct3d) == VK_SUCCESS && told({"vkd3d device"}) && device != native);
    const auto two = read<uint64_t>(128);
    assert(fence(one) < 0 && fence(two) == VK_SUCCESS);
    assert(call(RVK_DestroyDevice, {two}) == VK_SUCCESS);
    assert(open(dxgi) == VK_SUCCESS && told({"DXVK", "DXVK device"}) && size(dxgi) == 16);
    assert(call(RVK_DestroyDevice, {read<uint64_t>(128)}) == VK_SUCCESS);

    // A driver that fails leaves no device, and the next question opens it again.
    answer = VK_ERROR_INITIALIZATION_FAILED;
    assert(open(dxgi) == VK_ERROR_INITIALIZATION_FAILED && told({"DXVK device"}));
    assert(call(RVK_GetPhysicalDeviceDescriptorSizeEXT, {dxgi, 0}) == VK_ERROR_INITIALIZATION_FAILED && told({"DXVK"}));
    answer = VK_SUCCESS;
    assert(size(dxgi) == 16 && told({"DXVK"}) && open(dxgi) == VK_SUCCESS && told({"DXVK device"}));
    assert(call(RVK_DestroyDevice, {read<uint64_t>(128)}) == VK_SUCCESS);

    // Without a queue of its own for copies there is one family, as before.
    const auto families = [&](uint64_t physical, bool newer) {
        std::vector<VkQueueFamilyProperties> list;
        const auto op = newer ? RVK_GetPhysicalDeviceQueueFamilyProperties2 : RVK_GetPhysicalDeviceQueueFamilyProperties;
        assert(call(op, {physical, base + 136, 0}) == VK_SUCCESS);
        const auto count = read<uint32_t>(136);
        for (unsigned room : {0u, 1u, 5u}) {
            for (unsigned i = 0; i < 5; ++i) put(256 + i * sizeof(VkQueueFamilyProperties2), VkQueueFamilyProperties2{VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2});
            put(136, room);
            assert(call(op, {physical, base + 136, base + 256}) == VK_SUCCESS && read<uint32_t>(136) == std::min(room, count));
        }
        for (unsigned i = 0; i < count; ++i)
            list.push_back(newer ? read<VkQueueFamilyProperties2>(256 + i * sizeof(VkQueueFamilyProperties2)).queueFamilyProperties
                                 : read<VkQueueFamilyProperties>(256 + i * sizeof(VkQueueFamilyProperties)));
        return list;
    };
    const auto queue = [&](uint64_t on, uint32_t family) {
        put(136, uint64_t(0));
        const auto status = call(RVK_GetDeviceQueue, {on, family, 0, base + 136});
        const auto id = read<uint64_t>(136);
        VkDeviceQueueInfo2 info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2};
        info.queueFamilyIndex = family;
        put(0, info);
        assert(call(RVK_GetDeviceQueue2, {on, base, base + 136}) == status && read<uint64_t>(136) == id);
        return id;
    };
    const auto pool = [&](uint64_t on, uint32_t family) {
        VkCommandPoolCreateInfo info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        info.queueFamilyIndex = family;
        put(0, info);
        return call(RVK_CreateCommandPool, {on, base, 0, base + 136});
    };
    const auto shared = [&](uint64_t on, std::vector<uint32_t> list, VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT) {
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = 16;
        info.usage = usage;
        info.sharingMode = list.empty() ? VK_SHARING_MODE_EXCLUSIVE : VK_SHARING_MODE_CONCURRENT;
        info.queueFamilyIndexCount = list.empty() ? 7 : uint32_t(list.size()); // ignored, as Vulkan says
        info.pQueueFamilyIndices = reinterpret_cast<const uint32_t *>(list.empty() ? 3 : base + 256);
        if (!list.empty()) assert(!copyOut(base + 256, list.data(), list.size() * 4));
        put(0, info);
        return call(RVK_CreateBuffer, {on, base, 0, base + 136});
    };
    for (bool newer : {false, true}) {
        const auto only = families(dxgi, newer);
        assert(only.size() == 1 && only[0].queueFlags == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT) && only[0].queueCount == 1);
    }
    assert(told({}) && open(dxgi, {0, 1}) == VK_ERROR_FEATURE_NOT_PRESENT && open(dxgi, {1}) == VK_ERROR_FEATURE_NOT_PRESENT);
    assert(open(dxgi) == VK_SUCCESS && told({"DXVK device"}));
    auto now = read<uint64_t>(128);
    assert(queue(now, 0) && !queue(now, 1) && pool(now, 1) < 0 && shared(now, {0, 1}) < 0 && shared(now, {}) == VK_SUCCESS && named.empty());
    assert(call(RVK_DestroyDevice, {now}) == VK_SUCCESS);

    // With one, the guest's second family is the card's third: everything that names it
    // arrives there, and nothing else does.
    second = true;
    const auto copying = card("DXVK 2");
    for (bool newer : {false, true}) {
        const auto both = families(copying, newer);
        assert(both.size() == 2 && both[0].timestampValidBits == 64 && both[1].timestampValidBits == 48);
        assert(both[1].queueFlags == VK_QUEUE_TRANSFER_BIT && both[1].queueCount == 1 && both[1].minImageTransferGranularity.width == 2);
    }
    assert(told({"DXVK 2"}));
    for (const auto &wrong : std::vector<std::vector<uint32_t>>{{}, {1, 1}, {0, 2}, {0, 1, 0}}) assert(open(copying, wrong) < 0);
    assert(open(copying) == VK_SUCCESS); // one that asks for the first queue alone has no other
    now = read<uint64_t>(128);
    assert(queue(now, 0) && !queue(now, 1) && pool(now, 1) < 0);
    assert(call(RVK_DestroyDevice, {now}) == VK_SUCCESS && open(copying, {1, 0}) == VK_SUCCESS);
    now = read<uint64_t>(128);
    const auto drawing = queue(now, 0), beside = queue(now, 1);
    assert(drawing && beside && drawing != beside && !queue(now, 2));
    for (auto [id, native] : {std::pair{drawing, draws}, std::pair{beside, copies}}) {
        for (auto op : {RVK_QueueSubmit, RVK_QueueSubmit2, RVK_QueueWaitIdle, RVK_QueueBindSparse}) {
            used = VK_NULL_HANDLE;
            assert(call(op, {id, 0, 0, 0}) == VK_SUCCESS && used == native);
        }
    }
    assert(call(RVK_QueueSubmit, {now, 0, 0, 0}) < 0 && call(RVK_QueueSubmit2, {0, 0, 0, 0}) < 0 && call(RVK_QueueWaitIdle, {beside + 1}) < 0);
    const auto begin = [&](uint64_t id, bool secondary = false, VkCommandBufferUsageFlags usage = 0) {
        VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        info.flags = usage;
        // A primary's ignored pointer need not even be readable.
        info.pInheritanceInfo = handle<const VkCommandBufferInheritanceInfo *>(secondary ? base + 512 : 1);
        put(0, info);
        put(512, VkCommandBufferInheritanceInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO});
        assert(call(RVK_BeginCommandBuffer, {id, base}) == VK_SUCCESS);
    };
    const auto end = [&](uint64_t id) { assert(call(RVK_EndCommandBuffer, {id}) == VK_SUCCESS); };
    const auto record = [&](uint64_t on, uint32_t family, bool secondary = false) {
        assert(pool(on, family) == VK_SUCCESS);
        VkCommandBufferAllocateInfo request{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        request.commandPool = handle<VkCommandPool>(read<uint64_t>(136));
        request.level = secondary ? VK_COMMAND_BUFFER_LEVEL_SECONDARY : VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        request.commandBufferCount = 1;
        put(0, request);
        assert(call(RVK_AllocateCommandBuffers, {on, base, base + 144}) == VK_SUCCESS);
        const auto id = read<uint64_t>(144);
        begin(id, secondary);
        end(id);
        return id;
    };
    const auto draw = record(now, 0);
    assert(named == std::vector<uint32_t>{0} && pool(now, 2) < 0);
    const auto commands = record(now, 1);
    assert(named == std::vector<uint32_t>{2});

    // The legacy upload path signals a 64-bit ticket, then waits for it.
    // Use guest-only addresses so that forwarding any raw pointer fails.
    {
        VkSemaphoreCreateInfo create{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        put(0, create);
        assert(!call(RVK_CreateSemaphore, {now, base, 0, base + 768}));
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        create.pNext = handle<void *>(base + 512);
        put(0, create);
        put(512, type);
        assert(!call(RVK_CreateSemaphore, {now, base, 0, base + 776}));
        const auto id = read<uint64_t>(776);
        put(800, std::array<uint64_t, 2>{0, ticket});
        put(832, std::array<VkPipelineStageFlags, 2>{VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT});
        VkTimelineSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        signal.signalSemaphoreValueCount = 2;
        signal.pSignalSemaphoreValues = handle<uint64_t *>(base + 800);
        signal.pWaitSemaphoreValues = handle<uint64_t *>(1); // ignored
        VkTimelineSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        wait.waitSemaphoreValueCount = 2;
        wait.pWaitSemaphoreValues = signal.pSignalSemaphoreValues;
        VkSubmitInfo batch[2]{{VK_STRUCTURE_TYPE_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_SUBMIT_INFO}};
        batch[0].pNext = handle<void *>(base + 512);
        batch[0].signalSemaphoreCount = 2;
        batch[0].pSignalSemaphores = handle<VkSemaphore *>(base + 768);
        batch[1].pNext = handle<void *>(base + 640);
        batch[1].waitSemaphoreCount = 2;
        batch[1].pWaitSemaphores = batch[0].pSignalSemaphores;
        batch[1].pWaitDstStageMask = handle<VkPipelineStageFlags *>(base + 832);
        const auto submitLegacy = [&] {
            put(0, batch);
            put(512, signal);
            put(640, wait);
            used = VK_NULL_HANDLE;
            const auto result = call(RVK_QueueSubmit, {beside, 2, base, 0});
            assert((used == copies) == (result == VK_SUCCESS));
            return result;
        };
        assert(!submitLegacy());
        signal.signalSemaphoreValueCount = 1;
        assert(submitLegacy() < 0);
        signal.signalSemaphoreValueCount = 2;
        wait.waitSemaphoreValueCount = 0;
        assert(submitLegacy() < 0);
        wait.waitSemaphoreValueCount = UINT32_MAX;
        assert(submitLegacy() < 0);
        wait.waitSemaphoreValueCount = 2;
        wait.pWaitSemaphoreValues = handle<uint64_t *>(base + sizeof(data) - 8);
        assert(submitLegacy() < 0);
        wait.pWaitSemaphoreValues = signal.pSignalSemaphoreValues;
        signal.pSignalSemaphoreValues = nullptr;
        assert(submitLegacy() < 0);
        signal.pSignalSemaphoreValues = wait.pWaitSemaphoreValues;
        wait.pNext = batch[1].pNext;
        assert(submitLegacy() < 0);
        wait.pNext = nullptr;
        wait.sType = VK_STRUCTURE_TYPE_PROTECTED_SUBMIT_INFO;
        assert(submitLegacy() == VK_ERROR_FEATURE_NOT_PRESENT);
        wait.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        batch[1].pNext = nullptr;
        assert(submitLegacy() < 0);
        batch[1].pNext = handle<void *>(base + 640);
        put(776, commands);
        assert(submitLegacy() < 0);
        put(776, id);
        assert(!submitLegacy());
        assert(!call(RVK_DestroySemaphore, {now, id, 0}));
        assert(submitLegacy() < 0);
        assert(!call(RVK_DestroySemaphore, {now, read<uint64_t>(768), 0}));
    }

    // Commands reach the queue they are for, and no other one.
    const auto send = [&](uint64_t queue, uint64_t id, bool modern) {
        used = VK_NULL_HANDLE;
        if (!modern) {
            put(256, id);
            VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            info.commandBufferCount = 1;
            info.pCommandBuffers = reinterpret_cast<const VkCommandBuffer *>(base + 256);
            put(0, info);
            return call(RVK_QueueSubmit, {queue, 1, base, 0});
        }
        VkCommandBufferSubmitInfo one{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        one.commandBuffer = handle<VkCommandBuffer>(id);
        put(256, one);
        VkSubmitInfo2 newer{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        newer.commandBufferInfoCount = 1;
        newer.pCommandBufferInfos = reinterpret_cast<const VkCommandBufferSubmitInfo *>(base + 256);
        put(0, newer);
        return call(RVK_QueueSubmit2, {queue, 1, base, 0});
    };
    const auto run = [&](uint64_t queue, uint64_t id) {
        const auto status = send(queue, id, false);
        assert((used != VK_NULL_HANDLE) == (status == VK_SUCCESS));
        assert(send(queue, id, true) == status);
        assert((used != VK_NULL_HANDLE) == (status == VK_SUCCESS));
        return status;
    };
    assert(run(drawing, draw) == VK_SUCCESS && run(beside, commands) == VK_SUCCESS && run(drawing, commands) < 0 && run(beside, draw) < 0);

    // One queue can wait for work that is not submitted yet. Who waits for that
    // queue to be idle must not keep the other thread from submitting it.
    stuck = true;
    VkResult idle = VK_NOT_READY;
    std::thread patient([&] {
        ReadyLinuxMessage request{sizeof(request), READY_LINUX_VULKAN, -1, RVK_QueueWaitIdle};
        request.args[0] = beside;
        idle = VkResult(state.dispatch(request, memory));
    });
    while (!waiting) std::this_thread::yield();
    assert(run(drawing, draw) == VK_SUCCESS && !stuck);
    patient.join();
    assert(idle == VK_SUCCESS && !fences);

    // Both queues can execute secondaries, including from another pool in the
    // same family. Only primaries may cross the queue submission boundary.
    const auto secondary = record(now, 1, true);
    const auto secondPool = read<uint64_t>(136);
    const auto other = record(now, 0, true);
    const auto otherPool = read<uint64_t>(136);
    const auto execute = [&](uint64_t primary, std::initializer_list<uint64_t> ids) {
        const auto before = executions;
        if (ids.size()) assert(!copyOut(base + 256, ids.begin(), ids.size() * sizeof(uint64_t)));
        const auto status = call(RVK_CmdExecuteCommands, {primary, ids.size(), base + 256});
        assert(executions == before + (status == VK_SUCCESS));
        return status;
    };
    const auto link = [&](uint64_t primary, uint64_t child) {
        begin(primary);
        assert(execute(primary, {child}) == VK_SUCCESS);
        end(primary);
    };
    link(commands, secondary);
    link(draw, other);
    assert(!run(beside, commands) && !run(drawing, draw));
    assert(run(beside, secondary) < 0 && run(drawing, other) < 0);
    assert(run(drawing, commands) < 0 && run(beside, draw) < 0);
    for (auto wrong : {uint64_t(0), now, secondPool, commands, draw, other, uint64_t(UINT64_MAX)}) {
        begin(commands);
        assert(execute(commands, {secondary, wrong}) < 0);
        assert(call(RVK_EndCommandBuffer, {commands}) < 0 && run(beside, commands) < 0);
        assert(!run(drawing, draw)); // the error belongs only to commands
    }
    begin(commands);
    assert(execute(commands, {}) < 0 && call(RVK_ResetCommandBuffer, {commands}) == VK_SUCCESS);
    begin(commands);
    assert(execute(commands, {secondary, secondary}) < 0);
    begin(secondary, true);
    assert(execute(secondary, {secondary}) < 0 && call(RVK_EndCommandBuffer, {secondary}) < 0);
    begin(secondary, true, VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT);
    begin(commands);
    assert(execute(commands, {secondary}) < 0); // still recording
    end(secondary);
    begin(commands);
    assert(!execute(commands, {secondary, secondary}));
    end(commands);
    assert(!run(beside, commands) && !run(beside, commands));

    // Recording a copy once is enough for replay. If either the primary or
    // secondary was declared one-time, only a successful submit consumes it.
    VkCopyBufferInfo2 copy{VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2};
    assert(!shared(now, {}, VK_BUFFER_USAGE_TRANSFER_SRC_BIT));
    copy.srcBuffer = handle<VkBuffer>(read<uint64_t>(136));
    assert(!shared(now, {}));
    copy.dstBuffer = handle<VkBuffer>(read<uint64_t>(136));
    copy.regionCount = 1;
    copy.pRegions = handle<VkBufferCopy2 *>(base + 896);
    put(768, copy);
    put(896, VkBufferCopy2{VK_STRUCTURE_TYPE_BUFFER_COPY_2, nullptr, 0, 0, 16});
    for (bool once : {false, true}) {
        begin(secondary, true, once ? VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT : 0);
        assert(!call(RVK_CmdCopyBuffer2, {secondary, base + 768}));
        end(secondary);
        begin(commands, false, once ? 0 : VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
        assert(!execute(commands, {secondary}));
        end(commands);
        submitResult = VK_ERROR_OUT_OF_HOST_MEMORY;
        assert(send(beside, commands, !once) == submitResult && used == copies);
        submitResult = VK_SUCCESS;
        assert(!send(beside, commands, once) && used == copies);
        assert(run(beside, commands) < 0);
    }
    begin(secondary, true);
    assert(!call(RVK_CmdCopyBuffer2, {secondary, base + 768}));
    end(secondary);
    link(commands, secondary);
    assert(!run(beside, commands) && !run(beside, commands) && transfers == 3);

    // A failed reset keeps the native recording. A successful reset, a new
    // begin, free or pool destruction must make an old primary invalid.
    resetResult = VK_ERROR_OUT_OF_HOST_MEMORY;
    assert(call(RVK_ResetCommandBuffer, {secondary}) == resetResult);
    assert(call(RVK_ResetCommandPool, {now, secondPool}) == resetResult && !run(beside, commands));
    resetResult = VK_SUCCESS;
    assert(!call(RVK_ResetCommandBuffer, {secondary}) && run(beside, commands) < 0);
    assert(call(RVK_CmdCopyBuffer2, {secondary, base + 768}) < 0 && transfers == 3);
    begin(secondary, true);
    end(secondary);
    assert(run(beside, commands) < 0);
    link(commands, secondary);
    assert(!run(beside, commands));
    assert(!call(RVK_ResetCommandPool, {now, secondPool}) && run(beside, commands) < 0);
    begin(secondary, true);
    end(secondary);
    assert(run(beside, commands) < 0);
    link(commands, secondary);
    begin(secondary, true);
    end(secondary);
    assert(run(beside, commands) < 0);
    link(commands, secondary);
    put(256, secondary);
    put(264, secondary);
    assert(call(RVK_FreeCommandBuffers, {now, otherPool, 1, base + 256}) < 0);
    assert(call(RVK_FreeCommandBuffers, {now, secondPool, 2, base + 256}) < 0 && !releases);
    assert(!call(RVK_FreeCommandBuffers, {now, secondPool, 1, base + 256}) && releases == 1);
    assert(run(beside, commands) < 0 && !run(drawing, draw));
    assert(!call(RVK_DestroyCommandPool, {now, otherPool}) && run(drawing, draw) < 0);
    begin(commands);
    end(commands);
    assert(!run(beside, commands));

    // The pictures of a swapchain too can be for both. Only the first queue presents.
    put(0, VkHeadlessSurfaceCreateInfoEXT{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT});
    const auto swapchain = [&](uint64_t on, std::vector<uint32_t> list) {
        VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        info.surface = handle<VkSurfaceKHR>(read<uint64_t>(152));
        info.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
        info.minImageCount = 3;
        info.imageExtent = {64, 64};
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        info.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        info.imageSharingMode = list.empty() ? VK_SHARING_MODE_EXCLUSIVE : VK_SHARING_MODE_CONCURRENT;
        info.queueFamilyIndexCount = uint32_t(list.size());
        info.pQueueFamilyIndices = reinterpret_cast<const uint32_t *>(base + 256);
        if (!list.empty()) assert(!copyOut(base + 256, list.data(), list.size() * 4));
        put(0, info);
        return call(RVK_CreateSwapchainKHR, {on, base, 0, base + 160});
    };
    const auto acquire = [&](uint64_t on) {
        assert(fence(on) == VK_SUCCESS);
        return call(RVK_AcquireNextImageKHR, {on, read<uint64_t>(160), 0, 0, read<uint64_t>(136), base + 168});
    };
    const auto present = [&](uint64_t queue) {
        VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        info.swapchainCount = 1;
        info.pSwapchains = reinterpret_cast<const VkSwapchainKHR *>(base + 160);
        info.pImageIndices = reinterpret_cast<const uint32_t *>(base + 168);
        put(0, info);
        return call(RVK_QueuePresentKHR, {queue, base});
    };
    assert(call(RVK_CreateHeadlessSurfaceEXT, {instance, base, 0, base + 152}) == VK_SUCCESS);
    assert(swapchain(now, {0}) < 0 && swapchain(now, {1, 1}) < 0 && swapchain(now, {0, 2}) < 0);
    assert(swapchain(now, {1, 0}) == VK_SUCCESS && images >= 3 && named == (std::vector<uint32_t>{2, 0}));
    assert(call(RVK_DestroySwapchainKHR, {now, read<uint64_t>(160), 0}) == VK_SUCCESS && !images);
    assert(swapchain(now, {}) == VK_SUCCESS && named.empty());
    assert(acquire(now) == VK_SUCCESS);
    assert(present(beside) < 0 && present(0) < 0 && !shown && present(drawing) == VK_SUCCESS && shown == 1);
    assert(shared(now, {}) == VK_SUCCESS && named.empty());
    assert(shared(now, {0}) < 0 && shared(now, {0, 0}) < 0 && shared(now, {0, 2}) < 0 && shared(now, {1, 0, 1}) < 0);
    assert(shared(now, {1, 0}) == VK_SUCCESS && named == (std::vector<uint32_t>{2, 0}));
    const auto moved = [&](uint32_t from, uint32_t to) {
        VkBufferMemoryBarrier info{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        info.srcQueueFamilyIndex = from;
        info.dstQueueFamilyIndex = to;
        info.buffer = handle<VkBuffer>(read<uint64_t>(136));
        info.size = VK_WHOLE_SIZE;
        put(0, info);
        return call(RVK_CmdPipelineBarrier, {commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, 0, 1, base, 0, 0});
    };
    begin(commands);
    assert(moved(0, 1) == VK_SUCCESS && named == (std::vector<uint32_t>{0, 2}));
    assert(moved(1, 0) == VK_SUCCESS && named == (std::vector<uint32_t>{2, 0}));
    assert(moved(VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED) == VK_SUCCESS && named[0] == VK_QUEUE_FAMILY_IGNORED);
    assert(moved(0, 2) < 0);
    assert(call(RVK_DestroyDevice, {now}) == VK_SUCCESS && !pools && !buffers && !queue(now, 1));

    // With the second queue alone there is none that presents.
    assert(open(copying, {1}) == VK_SUCCESS);
    now = read<uint64_t>(128);
    assert(!queue(now, 0) && queue(now, 1) && swapchain(now, {}) == VK_SUCCESS);
    assert(acquire(now) == VK_SUCCESS);
    assert(present(0) < 0 && shown == 1 && call(RVK_QueueSubmit, {0, 0, 0, 0}) < 0);
    assert(call(RVK_DestroyDevice, {now}) == VK_SUCCESS);

    // An owner whose device has no such queue after all gives none.
    opened.clear();
    state.opens([&](const ReadyLinuxVulkan::Application &, bool, ReadyLinuxVulkan::Native &native) {
        native.instance = handle<VkInstance>(1);
        native.resolve = instanceFunction;
        native.features = &profile;
        native.gpu.resolve = deviceFunction;
        native.gpu.device = device;
        return VK_SUCCESS;
    });
    assert(open(copying, {0, 1}) == VK_ERROR_INITIALIZATION_FAILED && open(copying) == VK_SUCCESS);
    assert(call(RVK_DestroyDevice, {read<uint64_t>(128)}) == VK_SUCCESS);
    state.opens([&](const ReadyLinuxVulkan::Application &guest, bool wanted, ReadyLinuxVulkan::Native &native) {
        opened.push_back(guest.engine + (wanted ? " device" : ""));
        native.instance = handle<VkInstance>(1);
        native.resolve = instanceFunction;
        native.physical = handle<VkPhysicalDevice>(0x16);
        native.features = &profile;
        native.gpu.resolve = deviceFunction;
        return VK_SUCCESS;
    });

    // A name that is too long is left out. The title starts all the same.
    assert(size(card(std::string(300, 'x'))) == 16 && told({""}));
    std::puts("guest devices ok");
}
