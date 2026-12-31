// SPDX-License-Identifier: GPL-3.0-only
// One native Vulkan probe. The Windows build uses vulkan-1.dll, without
// a surface, DXVK, vkd3d or a game. The Darwin build runs on SwiftShader.
#define VK_NO_PROTOTYPES
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif
#include <vulkan/vulkan.h>
#include <algorithm>
#include <chrono>
#include <memory>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static FILE *logFile;
#define REQUIRE(x)                                                                                                     \
    do {                                                                                                               \
        if (!(x)) {                                                                                                    \
            std::fprintf(logFile, "FAIL line=%u %s\n", __LINE__, #x);                                                  \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (0)
#define CHECK(x)                                                                                                       \
    do {                                                                                                               \
        auto status = (x);                                                                                             \
        if (status != VK_SUCCESS) {                                                                                    \
            std::fprintf(logFile, "FAIL line=%u result=%d %s\n", __LINE__, int(status), #x);                           \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (0)
#ifndef _WIN32
#include "upload-icd.hpp"
#ifdef READY_TEST_PRESENT
#include "../ReadyVulkanPresent.h"
#endif
#endif
namespace
{
constexpr VkDeviceSize MiB = 1024 * 1024;
constexpr VkDeviceSize Size = 24 * MiB;
VkInstance instance;
VkDevice device;
PFN_vkGetInstanceProcAddr gipa;
PFN_vkGetDeviceProcAddr gdpa;
VkPhysicalDevice gpu;
VkPhysicalDeviceMemoryProperties types;
VkQueue queue;
VkCommandPool pool;
VkCommandBuffer primary, secondary;
VkFence fence;
size_t compared;

#define I(fn) (reinterpret_cast<PFN_vk##fn>(gipa(instance, "vk" #fn)))
#ifdef _WIN32
#define D(fn) (reinterpret_cast<PFN_vk##fn>(gdpa(device, "vk" #fn)))
#define G(fn) I(fn)
#else
#define D(fn) (reinterpret_cast<PFN_vk##fn>(cpu::get("vk" #fn)))
#define G(fn) (reinterpret_cast<PFN_vk##fn>(cpu::get("vk" #fn, true)))
#endif

uint32_t findType(uint32_t bits, bool host)
{
    for (uint32_t i = 0; i < types.memoryTypeCount; ++i) {
        const auto flags = types.memoryTypes[i].propertyFlags;
        if (!(bits & (1u << i))) continue;
        if (host && (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) &&
            !(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            return i;
        if (!host && (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return i;
    }
    REQUIRE(false);
    return 0;
}

void setup()
{
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "Ready transfer test";
    app.pEngineName = "Native Vulkan";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.pApplicationInfo = &app;
    CHECK(I(CreateInstance)(&ci, nullptr, &instance));
    uint32_t count = 1;
    auto enumerated = I(EnumeratePhysicalDevices)(instance, &count, &gpu);
    REQUIRE(count == 1 && (enumerated == VK_SUCCESS || enumerated == VK_INCOMPLETE));
    VkPhysicalDeviceProperties props{};
    I(GetPhysicalDeviceProperties)(gpu, &props);
    std::fprintf(logFile, "Vulkan native %zu-bit %s\n", sizeof(void *) * 8, props.deviceName);
    float priority[2] = {1, 1};
    VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    q.queueCount = 1;
#ifndef _WIN32
    q.queueCount = 2;
#endif
    q.pQueuePriorities = priority;
    VkPhysicalDeviceVulkan13Features modern{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    modern.synchronization2 = VK_TRUE;
    VkPhysicalDeviceVulkan12Features timeline{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &modern};
    timeline.timelineSemaphore = VK_TRUE;
    VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &timeline};
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &q;
    gdpa = I(GetDeviceProcAddr);
#ifdef _WIN32
    I(GetPhysicalDeviceMemoryProperties)(gpu, &types);
    CHECK(I(CreateDevice)(gpu, &info, nullptr, &device));
#else
    cpu::instance = instance;
    if (cpu::frontDevice) {
        cpu::deviceProc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(cpu::driver(instance, "vkGetDeviceProcAddr"));
        I(GetPhysicalDeviceMemoryProperties)(gpu, &types);
        CHECK(I(CreateDevice)(gpu, &info, nullptr, &device));
    } else {
        cpu::deviceProc = gdpa;
        cpu::slot = ready_upload_open_instance(app.pEngineName, app.apiVersion);
        REQUIRE(cpu::slot);
        cpu::memory(gpu, &types);
        CHECK(ready_upload_create_device(instance, cpu::gipa, cpu::create, gpu, &info, nullptr, &device,
                                         app.pEngineName, app.apiVersion));
    }
    cpu::device = device;
    REQUIRE(ready_upload_linux_resolver(device, cpu::gdpa) != cpu::gdpa);
    REQUIRE(ready_upload_device_proc(device, "vkCmdCopyBuffer2KHR", nullptr) == nullptr);
#endif
    D(GetDeviceQueue)(device, 0, 0, &queue);
    VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    CHECK(D(CreateCommandPool)(device, &poolInfo, nullptr, &pool));
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = pool;
    alloc.commandBufferCount = 1;
    CHECK(D(AllocateCommandBuffers)(device, &alloc, &primary));
    alloc.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
    CHECK(G(AllocateCommandBuffers)(device, &alloc, &secondary));
    VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    CHECK(D(CreateFence)(device, &fenceInfo, nullptr, &fence));
}

struct Buffer {
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    uint8_t *map{};
    bool preference{};

    Buffer(VkBufferUsageFlags usage, bool dedicated, VkDeviceSize bytes = Size)
    {
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = bytes;
        info.usage = usage;
        CHECK(G(CreateBuffer)(device, &info, nullptr, &buffer));
        VkBufferMemoryRequirementsInfo2 in{VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2};
        in.buffer = buffer;
        VkMemoryDedicatedRequirements special{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
        VkMemoryRequirements2 req{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &special};
        D(GetBufferMemoryRequirements2)(device, &in, &req);
        preference = special.prefersDedicatedAllocation;
        VkMemoryDedicatedAllocateInfo owner{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        owner.buffer = buffer;
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        if (dedicated || special.requiresDedicatedAllocation) alloc.pNext = &owner;
        alloc.allocationSize = req.memoryRequirements.size;
        alloc.memoryTypeIndex = findType(req.memoryRequirements.memoryTypeBits, true);
        CHECK(D(AllocateMemory)(device, &alloc, nullptr, &memory));
        // VMA may map the allocation before binding the buffer.
        remap();
        VkBindBufferMemoryInfo bind{VK_STRUCTURE_TYPE_BIND_BUFFER_MEMORY_INFO};
        bind.buffer = buffer;
        bind.memory = memory;
        CHECK(D(BindBufferMemory2)(device, 1, &bind));
    }
    void remap(VkDeviceSize offset = 0)
    {
        void *ptr = nullptr;
        CHECK(D(MapMemory)(device, memory, offset, VK_WHOLE_SIZE, 0, &ptr));
        map = static_cast<uint8_t *>(ptr);
        REQUIRE(map);
    }
    void unmap()
    {
        G(UnmapMemory)(device, memory);
        map = nullptr;
    }
    ~Buffer()
    {
        if (map) unmap();
        D(DestroyBuffer)(device, buffer, nullptr);
        G(FreeMemory)(device, memory, nullptr);
    }
};

void begin(VkCommandBuffer cmd)
{
    VkCommandBufferInheritanceInfo inheritance{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
    VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    if (cmd == secondary) info.pInheritanceInfo = &inheritance;
    CHECK(D(BeginCommandBuffer)(cmd, &info));
}
void end()
{
    VkMemoryBarrier read{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    read.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    D(CmdPipelineBarrier)(primary, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &read, 0, nullptr,
                          0, nullptr);
    CHECK(D(EndCommandBuffer)(primary));
}

VkResult send(bool modern)
{
    if (modern) {
        VkCommandBufferSubmitInfo command{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        command.commandBuffer = primary;
        command.deviceMask = 1;
        VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        submit.commandBufferInfoCount = 1;
        submit.pCommandBufferInfos = &command;
        return D(QueueSubmit2)(queue, 1, &submit, fence);
    }
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &primary;
    return G(QueueSubmit)(queue, 1, &submit, fence);
}

void execute(bool modern = false)
{
    CHECK(send(modern));
    CHECK(D(WaitForFences)(device, 1, &fence, VK_TRUE, 15000000000ULL));
    CHECK(D(ResetFences)(device, 1, &fence));
}

void verify(const uint8_t *expected, const uint8_t *actual, size_t count)
{
    if (std::memcmp(expected, actual, count)) {
        for (size_t i = 0; i < count; ++i)
            if (expected[i] != actual[i]) {
                std::fprintf(logFile, "Mismatch at %zu expected=%02x got=%02x\n", i, expected[i], actual[i]);
                REQUIRE(false);
            }
    }
    compared += count;
}

#ifndef _WIN32
void testUnbound(Buffer &dst)
{
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = 4 * MiB;
    info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkBuffer src{};
    CHECK(D(CreateBuffer)(device, &info, nullptr, &src));
    VkBufferMemoryRequirementsInfo2 in{VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2};
    in.buffer = src;
    VkMemoryRequirements2 req{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
    D(GetBufferMemoryRequirements2)(device, &in, &req);
    auto alloc = VkMemoryAllocateInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    auto dedicated = VkMemoryDedicatedAllocateInfo{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.buffer = src;
    alloc.pNext = &dedicated;
    alloc.memoryTypeIndex = findType(req.memoryRequirements.memoryTypeBits, true);
    alloc.allocationSize = req.memoryRequirements.size;
    VkDeviceMemory abandoned{}, used{};
    CHECK(D(AllocateMemory)(device, &alloc, nullptr, &abandoned));
    alloc.pNext = nullptr;
    CHECK(D(AllocateMemory)(device, &alloc, nullptr, &used));
    CHECK(D(BindBufferMemory)(device, src, used, 0));
    void *p{};
    CHECK(D(MapMemory)(device, used, 0, VK_WHOLE_SIZE, 0, &p));
    memset(p, 0xb7, 4096);
    begin(primary);
    VkBufferCopy first{0, 0, 4096};
    D(CmdCopyBuffer)(primary, src, dst.buffer, 1, &first);
    end();
    D(FreeMemory)(device, abandoned, nullptr);
    execute();
    verify(static_cast<const uint8_t *>(p), dst.map, 4096);
    D(UnmapMemory)(device, used);
    D(DestroyBuffer)(device, src, nullptr);
    D(FreeMemory)(device, used, nullptr);
    std::fprintf(logFile, "PASS binding after abandoned dedicated allocation\n");
}

void testCrossQueue(Buffer &src, Buffer &dst, bool hostSignal)
{
    VkSemaphoreTypeCreateInfo timeline{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    timeline.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo create{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &timeline};
    CHECK(D(CreateSemaphore)(device, &create, nullptr, &cpu::gate));
    VkCommandBuffer cmd{};
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = pool;
    alloc.commandBufferCount = 1;
    CHECK(D(AllocateCommandBuffers)(device, &alloc, &cmd));

    begin(primary);
    auto region = VkBufferCopy{0, 0, 4096};
    D(CmdCopyBuffer)(primary, src.buffer, dst.buffer, 1, &region);
    end();
    begin(cmd);
    VkMemoryBarrier publish{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    publish.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
    publish.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    D(CmdPipelineBarrier)(cmd, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &publish, 0, nullptr,
                          0, nullptr);
    CHECK(D(EndCommandBuffer)(cmd));
    VkCommandBufferSubmitInfo consumer{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    consumer.commandBuffer = primary;
    consumer.deviceMask = 1;
    VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    wait.value = 1;
    wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    wait.semaphore = cpu::gate;
    VkSubmitInfo2 consume{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    consume.pCommandBufferInfos = &consumer;
    consume.commandBufferInfoCount = 1;
    consume.pWaitSemaphoreInfos = &wait;
    consume.waitSemaphoreInfoCount = 1;
    memset(src.map, 0x11, 4096);
    memset(dst.map, 0x00, 4096);
    cpu::defer = true;
    CHECK(D(QueueSubmit2)(queue, 1, &consume, fence));
    cpu::defer = false;
    memset(src.map, 0x55, 4096);
    if (hostSignal) {
        VkSemaphoreSignalInfo host{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
        host.semaphore = cpu::gate;
        host.value = 1;
        CHECK(D(SignalSemaphore)(device, &host));
    } else {
        VkCommandBufferSubmitInfo producer = consumer;
        producer.commandBuffer = cmd;
        VkSemaphoreSubmitInfo signal = wait;
        VkSubmitInfo2 publishSubmit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        publishSubmit.pCommandBufferInfos = &producer;
        publishSubmit.commandBufferInfoCount = 1;
        publishSubmit.pSignalSemaphoreInfos = &signal;
        publishSubmit.signalSemaphoreInfoCount = 1;
        CHECK(D(QueueSubmit2)(cpu::secondQueue(), 1, &publishSubmit, VK_NULL_HANDLE));
    }
    cpu::saved.run();
    CHECK(D(WaitForFences)(device, 1, &fence, VK_TRUE, 15000000000ULL));
    CHECK(D(ResetFences)(device, 1, &fence));
    verify(src.map, dst.map, 4096);
    std::fprintf(logFile, "PASS late host writes before %s signal\n", hostSignal ? "host" : "other queue");
    D(FreeCommandBuffers)(device, pool, 1, &cmd);
    D(DestroySemaphore)(device, cpu::gate, nullptr);
}

// Exercise the exact same guest access plan for both submit spellings.
// A failed guest copy must stop the operation without publishing any bytes.
void checkReadPlan(const Buffer &src, const Buffer &dst, size_t count, VkDeviceSize bytes)
{
    auto *api = ready_upload_guest_api(device);
    REQUIRE(api && api->managed(device, src.memory) && !api->managed(device, dst.memory));
    struct Probe {
        VkDeviceMemory expected;
        size_t count = 0;
        VkDeviceSize bytes = 0;
        bool reject = false;
    } probe{src.memory};
    const auto visit = [](void *user, VkDeviceMemory memory, VkDeviceSize first, VkDeviceSize end) -> VkResult {
        auto &p = *static_cast<Probe *>(user);
        REQUIRE(p.expected == memory && first < end && end <= Size);
        if (p.reject) return VK_ERROR_MEMORY_MAP_FAILED;
        ++p.count;
        p.bytes += end - first;
        return VK_SUCCESS;
    };
    VkSubmitInfo legacy{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    legacy.commandBufferCount = 1;
    legacy.pCommandBuffers = &primary;
    CHECK(api->ranges(device, queue, 1, &legacy, nullptr, &probe, visit));
    REQUIRE(probe.count == count && probe.bytes == bytes);
    VkCommandBufferSubmitInfo command{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    command.commandBuffer = primary;
    VkSubmitInfo2 modern{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    modern.commandBufferInfoCount = 1;
    modern.pCommandBufferInfos = &command;
    probe.reject = true;
    REQUIRE(api->ranges(device, queue, 1, nullptr, &modern, &probe, visit) ==
            (count ? VK_ERROR_MEMORY_MAP_FAILED : VK_SUCCESS));
    probe.reject = false;
    CHECK(api->ranges(device, queue, 1, nullptr, &modern, &probe, visit));
    REQUIRE(probe.count == 2 * count && probe.bytes == 2 * bytes);
}
#endif

void copies(Buffer &src, Buffer &dst)
{
    begin(primary);
    VkBufferCopy whole{0, 0, Size};
    G(CmdCopyBuffer)(primary, src.buffer, dst.buffer, 1, &whole);
    end();
#ifndef _WIN32
    checkReadPlan(src, dst, 1, Size);
#endif
    // Writes after recording, including zeroes, must be visible to the copy.
    for (size_t i = 0; i < Size; ++i)
        src.map[i] = uint8_t((i >> 11) * 29 + i);
    std::memset(dst.map, 0x7f, Size);
    VkMappedMemoryRange flush[2]{};
    for (auto &r : flush) {
        r.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        r.size = VK_WHOLE_SIZE;
    }
    flush[0].memory = src.memory;
    flush[1].memory = dst.memory;
    CHECK(D(FlushMappedMemoryRanges)(device, 2, flush));
    execute();
    CHECK(D(InvalidateMappedMemoryRanges)(device, 2, flush));
    verify(src.map, dst.map, Size);
#ifndef _WIN32
    REQUIRE(cpu::ring == ready_upload::SlotCount && cpu::uploads == Size / ready_upload::SlotBytes);
    REQUIRE(cpu::waits == 1);
    const auto initial = cpu::uploads;
#endif
    std::memset(dst.map, 0x3c, Size);
    execute(true);
    verify(src.map, dst.map, Size);
#ifndef _WIN32
    REQUIRE(cpu::uploads == initial);
#endif
    CHECK(D(ResetCommandPool)(device, pool, 0));
    begin(secondary);
    VkBufferCopy2 r[3]{};
    for (auto &one : r)
        one.sType = VK_STRUCTURE_TYPE_BUFFER_COPY_2;
    r[0].srcOffset = 13;
    r[0].dstOffset = 7;
    r[0].size = 4001;
    r[1].srcOffset = 17;
    r[1].dstOffset = 6000;
    r[1].size = 144;
    r[2].srcOffset = Size - 151;
    r[2].dstOffset = 12000;
    r[2].size = 151;
    VkCopyBufferInfo2 copy{VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2};
    copy.srcBuffer = src.buffer;
    copy.dstBuffer = dst.buffer;
    copy.regionCount = 3;
    copy.pRegions = r;
    D(CmdCopyBuffer2)(secondary, &copy);
    CHECK(D(EndCommandBuffer)(secondary));
    begin(primary);
    D(CmdExecuteCommands)(primary, 1, &secondary);
    end();
#ifndef _WIN32
    checkReadPlan(src, dst, 2, 4001 + 151);
#endif
    for (unsigned round = 0; round < 17; ++round) {
        src.map[17 + round] ^= 0x41;
        src.map[Size - 1 - round] ^= 0xa2;
        std::memset(dst.map, 0xba, 16384);
        execute(round & 1);
        for (const auto &one : r)
            verify(src.map + one.srcOffset, dst.map + one.dstOffset, one.size);
    }
    src.map[65549] = 0x76;
    src.unmap();
    src.remap(65536);
    REQUIRE(src.map[13] == 0x76);
    src.map[11] = 0x23;
    src.unmap();
    CHECK(D(ResetCommandBuffer)(primary, 0));
    begin(primary);
    VkBufferCopy part{65536, 0, 1024};
    D(CmdCopyBuffer)(primary, src.buffer, dst.buffer, 1, &part);
    end();
#ifndef _WIN32
    checkReadPlan(src, dst, 0, 0); // already unmapped
    cpu::failQueue = true;
    REQUIRE(send(false) == VK_ERROR_OUT_OF_HOST_MEMORY);
#endif
    execute();
    src.remap();
    verify(src.map + 65536, dst.map, part.size);
    std::fprintf(logFile, "PASS buffer copies, replay, secondary, remap, submit and submit2\n");
}

void image(Buffer &src, Buffer &dst)
{
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {37, 127, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 2;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImage target{};
    CHECK(D(CreateImage)(device, &ci, nullptr, &target));
    VkMemoryRequirements req{};
    D(GetImageMemoryRequirements)(device, target, &req);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.memoryTypeIndex = findType(3, false);
#ifdef _WIN32
    alloc.memoryTypeIndex = findType(req.memoryTypeBits, false);
#endif
    alloc.allocationSize = req.size;
    VkDeviceMemory memory{};
    CHECK(D(AllocateMemory)(device, &alloc, nullptr, &memory));
    CHECK(D(BindImageMemory)(device, target, memory, 0));
    VkBufferImageCopy copy{};
    copy.bufferOffset = 2 * MiB;
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 2};
    copy.imageExtent = ci.extent;
    copy.bufferRowLength = 64;
    copy.bufferImageHeight = 128;
    for (unsigned modern = 0; modern < 2; ++modern) {
        begin(primary);
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = target;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 2};
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        D(CmdPipelineBarrier)(primary, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                              0, nullptr, 1, &barrier);
        if (!modern) {
            D(CmdCopyBufferToImage)(primary, src.buffer, target, barrier.newLayout, 1, &copy);
        } else {
            VkBufferImageCopy2 r{VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2};
            r.bufferOffset = copy.bufferOffset;
            r.bufferRowLength = copy.bufferRowLength;
            r.bufferImageHeight = copy.bufferImageHeight;
            r.imageSubresource = copy.imageSubresource;
            r.imageExtent = copy.imageExtent;
            VkCopyBufferToImageInfo2 c{VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2};
            c.srcBuffer = src.buffer;
            c.dstImage = target;
            c.dstImageLayout = barrier.newLayout;
            c.regionCount = 1;
            c.pRegions = &r;
            G(CmdCopyBufferToImage2)(primary, &c);
        }
        barrier.oldLayout = barrier.newLayout;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        D(CmdPipelineBarrier)(primary, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                              nullptr, 1, &barrier);
        D(CmdCopyImageToBuffer)(primary, target, barrier.newLayout, dst.buffer, 1, &copy);
        end();
        for (size_t i = 0; i < 65536; ++i)
            src.map[copy.bufferOffset + i] = uint8_t(i * 19 + 17 + modern);
        execute(modern);
        for (size_t layer = 0; layer < 2; ++layer) {
            for (size_t row = 0; row < ci.extent.height; ++row) {
                const auto offset = copy.bufferOffset + (layer * 128 + row) * 256;
                verify(src.map + offset, dst.map + offset, ci.extent.width * 4);
            }
        }
    }
    D(DestroyImage)(device, target, nullptr);
    D(FreeMemory)(device, memory, nullptr);
    std::fprintf(logFile, "PASS array image copies with row and layer padding\n");
}

// Keep several streaming allocations alive. Every CPU write spans two MiB
// but this command list consumes just four KiB of it from each source.
[[maybe_unused]] void pressure(Buffer &dst)
{
    std::vector<std::unique_ptr<Buffer>> buffers;
    constexpr size_t count = 6, stride = 4096;
    for (size_t i = 0; i < count; ++i)
        buffers.push_back(std::make_unique<Buffer>(VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, 32 * MiB));
    begin(primary);
    for (size_t i = 0; i < count; ++i) {
        VkBufferCopy region{i * MiB + 8192, i * stride, stride};
        D(CmdCopyBuffer)(primary, buffers[i]->buffer, dst.buffer, 1, &region);
    }
    end();
    std::vector<double> samples;
    for (size_t frame = 0; frame < 64; ++frame) {
        for (size_t i = 0; i < count; ++i)
            std::memset(buffers[i]->map + i * MiB, int(1 + i * 31 + frame), 2 * MiB);
        const auto start = std::chrono::steady_clock::now();
        execute(frame & 1);
        const auto stop = std::chrono::steady_clock::now();
        if (frame >= 4) samples.push_back(std::chrono::duration<double, std::micro>(stop - start).count());
        for (size_t i = 0; i < count; ++i)
            verify(buffers[i]->map + i * MiB + 8192, dst.map + i * stride, stride);
    }
    std::sort(samples.begin(), samples.end());
    std::fprintf(logFile, "PASS 192 MiB live, 24 KiB read per submit, median %.2f us through fence\n", samples[30]);
}

void fallback(Buffer &dst)
{
    // A transfer-destination buffer must keep working in both directions.
    Buffer both(VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, 4 * MiB);
    Buffer anonymous(VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false, 4 * MiB);
    std::memset(anonymous.map, 0x6a, 32768);
    begin(primary);
    VkBufferCopy copy{0, 0, 32768};
    D(CmdCopyBuffer)(primary, anonymous.buffer, both.buffer, 1, &copy);
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    D(CmdPipelineBarrier)(primary, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0,
                          nullptr, 0, nullptr);
    D(CmdCopyBuffer)(primary, both.buffer, dst.buffer, 1, &copy);
    end();
    execute();
    verify(anonymous.map, both.map, copy.size);
    verify(anonymous.map, dst.map, copy.size);
#ifndef _WIN32
    cpu::failLocal = true;
    Buffer rejected(VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, 8 * MiB);
    cpu::failLocal = false;
    std::memset(rejected.map, 0x76, 32768);
    begin(primary);
    D(CmdCopyBuffer)(primary, rejected.buffer, dst.buffer, 1, &copy);
    end();
    const auto before = cpu::uploads;
    execute();
    REQUIRE(cpu::uploads == before);
    verify(rejected.map, dst.map, copy.size);
#endif
    std::fprintf(logFile, "PASS GPU writes, readback and ordinary memory\n");
}
} // namespace

int main(int argc, char **argv)
{
#ifdef _WIN32
    logFile = argc > 1 ? std::fopen(argv[1], "w") : stdout;
    if (!logFile) return 2;
    HMODULE loader = LoadLibraryW(L"vulkan-1.dll");
    REQUIRE(loader);
    gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr"));
#else
    logFile = stdout;
    REQUIRE(argc == 3);
    cpu::policy();
    cpu::load(argv[1]);
    cpu::linuxGuest = std::strcmp(argv[2], "linux") == 0;
    if (cpu::linuxGuest) cpu::model = VK_DRIVER_ID_MESA_RADV;
    gipa = cpu::driver;
#ifdef READY_TEST_PRESENT
    if (!std::strcmp(argv[2], "present")) {
        ReadyVulkanPresentFunctions layer{};
        CHECK(ready_vulkan_present_install(cpu::gipa, cpu::gdpa, &layer));
        gipa = cpu::frontInstance = layer.get_instance_proc_addr;
        cpu::frontDevice = layer.get_device_proc_addr;
    }
#endif
#endif
    std::setvbuf(logFile, nullptr, _IONBF, 0);
    REQUIRE(gipa);
    setup();
    {
        Buffer src(VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true);
        Buffer dst(VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
        std::fprintf(logFile, "Dedicated preference %d\n", int(src.preference));
#ifndef _WIN32
        REQUIRE(src.preference && cpu::local == 1);
#endif
        copies(src, dst);
        image(src, dst);
        fallback(dst);
#ifdef _WIN32
        if (argc > 2 && !std::strcmp(argv[2], "--pressure")) pressure(dst);
#else
        REQUIRE(!cpu::invalidFrees);
        testUnbound(dst);
        testCrossQueue(src, dst, true);
        testCrossQueue(src, dst, false);
#endif
    }
    D(DestroyFence)(device, fence, nullptr);
    D(FreeCommandBuffers)(device, pool, 1, &secondary);
    D(DestroyCommandPool)(device, pool, nullptr);
    CHECK(D(DeviceWaitIdle)(device));
#ifndef _WIN32
    if (!cpu::frontDevice) {
        ready_upload_release_device(device);
        ready_upload_close_instance(cpu::slot);
    }
    REQUIRE(cpu::wraps >= 3);
#endif
    gdpa = I(GetDeviceProcAddr);
    reinterpret_cast<PFN_vkDestroyDevice>(gdpa(device, "vkDestroyDevice"))(device, nullptr);
#ifndef _WIN32
    REQUIRE(ready_upload_linux_resolver(device, cpu::gdpa) == cpu::gdpa);
#endif
    I(DestroyInstance)(instance, nullptr);
    std::fprintf(logFile, "PASS Vulkan native %zu bytes\n", compared);
    return 0;
}
