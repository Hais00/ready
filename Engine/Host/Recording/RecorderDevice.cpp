// SPDX-License-Identifier: GPL-3.0-only
#include "RecorderDevice.h"
#include "ReadyDirectVulkanLibraryProbe.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>

void fail(const std::string &what) { throw std::runtime_error(what); }
void good(VkResult result, const char *what)
{
    if (result != VK_SUCCESS) fail(std::string(what) + " (VkResult " + std::to_string(result) + ")");
}

static void *load(const std::string &path)
{
    void *image = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (!image) fail("load " + path.substr(path.rfind('/') + 1));
    return image; // for the life of the process, like every thread a driver starts
}
template<class Fn> static Fn symbol(void *image, const char *name)
{
    const auto fn = reinterpret_cast<Fn>(dlsym(image, name));
    if (!fn) fail(std::string("missing export ") + name);
    return fn;
}

Gpu::Gpu(const std::string &loader, const std::string &path, bool wantVideo)
{
    device.instance_proc = symbol<PFN_vkGetInstanceProcAddr>(load(loader), "vkGetInstanceProcAddr");
    client = load(path);
    port.version = READY_SCANOUT_VERSION;
    port.size = sizeof(port);
    if (symbol<ReadyOpenScanoutPort>(client, READY_SCANOUT_PORT_SYMBOL)(&port)) fail("scanout port version");
    backend.version = READY_DIRECT_VULKAN_BACKEND_VERSION;
    backend.size = sizeof(backend);
    good(symbol<ReadyDirectVulkanAcquireBackendV1>(client, READY_DIRECT_VULKAN_ACQUIRE_SYMBOL)(&backend), "join the card's owner");
    open();
    start(wantVideo);
}

void Gpu::open()
{
    // The one driver of the bundled backend, never a driver of this system.
    const VkDirectDriverLoadingInfoLUNARG driver{VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_INFO_LUNARG, nullptr, 0, backend.icd_resolver};
    const VkDirectDriverLoadingListLUNARG drivers{VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_LIST_LUNARG, nullptr,
                                                  VK_DIRECT_DRIVER_LOADING_MODE_EXCLUSIVE_LUNARG, 1, &driver};
    const char *extension = VK_LUNARG_DIRECT_DRIVER_LOADING_EXTENSION_NAME;
    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.pApplicationName = "Ready Recorder";
    application.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, &drivers};
    info.pApplicationInfo = &application;
    info.enabledExtensionCount = 1;
    info.ppEnabledExtensionNames = &extension;
    const auto create = reinterpret_cast<PFN_vkCreateInstance>(device.instance_proc(nullptr, "vkCreateInstance"));
    if (!create) fail("missing Vulkan loader entry point");
    good(create(&info, nullptr, &device.instance), "create the recorder's Vulkan instance");
#define X(name) name = reinterpret_cast<PFN_vk##name>(device.instance_proc(device.instance, "vk" #name));
    READY_RECORDER_INSTANCE(X) READY_RECORDER_INSTANCE_VIDEO(X)
#undef X
    uint32_t count = 1;
    const VkResult found = EnumeratePhysicalDevices(device.instance, &count, &device.physical);
    VkPhysicalDeviceProperties properties{};
    if (count && (found == VK_SUCCESS || found == VK_INCOMPLETE)) GetPhysicalDeviceProperties(device.physical, &properties);
    if (properties.vendorID != backend.vendor_id || properties.deviceID != backend.device_id) fail("the Vulkan driver does not show the owner's card");
    name = properties.deviceName;
    timestampPeriod = properties.limits.timestampPeriod;
    GetPhysicalDeviceMemoryProperties(device.physical, &memories);
}

void Gpu::start(bool wantVideo)
{
    uint32_t count = 0;
    EnumerateDeviceExtensionProperties(device.physical, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> offered(count);
    good(EnumerateDeviceExtensionProperties(device.physical, nullptr, &count, offered.data()), "list device extensions");
    std::vector<const char *> extensions;
    const auto take = [&](const char *wanted) {
        for (const auto *already : extensions) if (!std::strcmp(already, wanted)) return true;
        for (const auto &e : offered) if (!std::strcmp(e.extensionName, wanted)) { extensions.push_back(wanted); return true; }
        return false;
    };
    for (uint32_t i = 0; i < port.extension_count; ++i) take(port.extensions[i]);
    buffersLeave = take(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) && take(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    const size_t baseExtensions = extensions.size();
    // Recorder and web compositor have independent feature profiles.
    // In particular an AMD UVD device need not have an encode queue.
    const bool video = !wantVideo && take(VK_KHR_VIDEO_QUEUE_EXTENSION_NAME) && take(VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME);
    const bool h264 = video && take(VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME), h265 = video && take(VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME);
    const struct { const char *name; VkVideoCodecOperationFlagBitsKHR op; } profiles[] = {
        {VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR},
        {VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR},
        {VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR},
        {VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR}
    };
    VkPhysicalDeviceVideoDecodeVP9FeaturesKHR vp9{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR};
    VkVideoCodecOperationFlagsKHR decoding = 0;
    if (wantVideo && take(VK_KHR_VIDEO_QUEUE_EXTENSION_NAME) && take(VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME)) {
        for (const auto &profile : profiles) {
            if (std::none_of(offered.begin(), offered.end(), [&](const auto &e) { return !std::strcmp(e.extensionName, profile.name); }))
                continue;
            if (profile.op == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) {
                const auto features = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
                    device.instance_proc(device.instance, "vkGetPhysicalDeviceFeatures2"));
                if (!features) continue;
                VkPhysicalDeviceFeatures2 ask{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &vp9};
                features(device.physical, &ask);
                if (!vp9.videoDecodeVP9) continue;
            }
            decoding |= profile.op;
        }
    }

    GetPhysicalDeviceQueueFamilyProperties2(device.physical, &count, nullptr);
    std::vector<VkQueueFamilyVideoPropertiesKHR> videos(count, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR});
    std::vector<VkQueueFamilyProperties2> all(count, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2});
    std::vector<VkQueueFamilyQueryResultStatusPropertiesKHR> results(count, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_QUERY_RESULT_STATUS_PROPERTIES_KHR});
    for (uint32_t i = 0; i < count && (video || decoding); ++i) {
        all[i].pNext = &videos[i];
        if (decoding) videos[i].pNext = &results[i];
    }
    GetPhysicalDeviceQueueFamilyProperties2(device.physical, &count, all.data());
    uint32_t computing = UINT32_MAX, copying = UINT32_MAX, encoding = UINT32_MAX;
    for (uint32_t i = 0; i < count; ++i) {
        const VkQueueFlags flags = all[i].queueFamilyProperties.queueFlags;
        if (!all[i].queueFamilyProperties.queueCount) continue;
        const auto supported = videos[i].videoCodecOperations & decoding;
        if ((flags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) && supported)
            decoders.push_back({i, supported, results[i].queryResultStatusSupport != 0, {},
                                all[i].queueFamilyProperties.timestampValidBits});
        const bool draws = flags & VK_QUEUE_GRAPHICS_BIT, computes = flags & VK_QUEUE_COMPUTE_BIT;
        if (computes && (computing == UINT32_MAX || !draws)) computing = i;
        if (!draws && !computes && flags & VK_QUEUE_TRANSFER_BIT &&
            !(flags & (VK_QUEUE_VIDEO_DECODE_BIT_KHR | VK_QUEUE_VIDEO_ENCODE_BIT_KHR)) && copying == UINT32_MAX) copying = i;
        const auto usable = videos[i].videoCodecOperations & ((h264 ? VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR : 0) |
                                                              (h265 ? VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR : 0));
        if (flags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR && usable && encoding == UINT32_MAX) { encoding = i; codecs = usable; }
    }
    if (computing == UINT32_MAX) fail("the driver has no compute queue");

    computeTimestampBits = all[computing].queueFamilyProperties.timestampValidBits;
    const float priority = 0.5f; // among this process's own queues only
    std::vector<VkDeviceQueueCreateInfo> queues;
    for (const uint32_t family : {computing, copying, encoding}) {
        if (family == UINT32_MAX || std::find(families.begin(), families.end(), family) != families.end()) continue;
        families.push_back(family);
        queues.push_back({VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, family, 1, &priority});
    }
    // Recorder and compositor buffers never need access from decode-only
    // families. Decode images declare their sharing independently.
    const size_t baseQueues = queues.size();
    for (const auto &decoder : decoders) {
        if (std::find(families.begin(), families.end(), decoder.family) == families.end())
            queues.push_back({VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, decoder.family, 1, &priority});
    }
    VkVideoCodecOperationFlagsKHR enabled = 0;
    for (const auto &decoder : decoders) enabled |= decoder.operations;
    if (wantVideo && !enabled) extensions.resize(baseExtensions);
    for (const auto &profile : profiles) if (enabled & profile.op) take(profile.name);
    VkPhysicalDeviceVulkan12Features later{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    if (enabled & VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) later.pNext = &vp9;
    later.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceVulkan13Features latest{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &later};
    latest.synchronization2 = VK_TRUE;
    VkPhysicalDeviceVulkan11Features planes{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    if (enabled) {
        const auto features = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
            device.instance_proc(device.instance, "vkGetPhysicalDeviceFeatures2"));
        VkPhysicalDeviceVulkan11Features support{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
        VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &support};
        if (features) features(device.physical, &query);
        VkPhysicalDeviceProperties props{};
        GetPhysicalDeviceProperties(device.physical, &props);
        const auto &limits = props.limits;
        // Eight optional pairs of planes, eight storage frames, two work buffers.
        samplePlanes = support.samplerYcbcrConversion &&
            limits.maxPerStageDescriptorSampledImages >= 16 && limits.maxDescriptorSetSampledImages >= 16 &&
            limits.maxPerStageDescriptorStorageBuffers >= 10 && limits.maxDescriptorSetStorageBuffers >= 10 &&
            limits.maxPerStageResources >= 26;
        if (samplePlanes) {
            planes.samplerYcbcrConversion = VK_TRUE;
            planes.pNext = later.pNext;
            later.pNext = &planes;
        }
    }
    VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &latest};
    info.queueCreateInfoCount = uint32_t(queues.size());
    info.pQueueCreateInfos = queues.data();
    info.enabledExtensionCount = uint32_t(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();
    auto created = CreateDevice(device.physical, &info, nullptr, &device.device);
    if (created != VK_SUCCESS && samplePlanes) {
        samplePlanes = false;
        later.pNext = planes.pNext;
        device.device = VK_NULL_HANDLE;
        created = CreateDevice(device.physical, &info, nullptr, &device.device);
    }
    if (created != VK_SUCCESS && wantVideo && extensions.size() > baseExtensions) {
        // Video support is optional. A refused feature chain must not
        // prevent the owner from painting pages without a decoder.
        decoders.clear();
        codecs = 0;
        encoding = UINT32_MAX;
        later.pNext = nullptr;
        info.queueCreateInfoCount = uint32_t(baseQueues);
        info.enabledExtensionCount = uint32_t(baseExtensions);
        device.device = VK_NULL_HANDLE;
        created = CreateDevice(device.physical, &info, nullptr, &device.device);
    }
    good(created, "create the recorder's Vulkan device");
    device.device_proc = GetDeviceProcAddr;
#define X(name) name = reinterpret_cast<PFN_vk##name>(GetDeviceProcAddr(device.device, "vk" #name));
    READY_RECORDER_DEVICE(X) READY_RECORDER_DEVICE_COMPUTE(X) READY_RECORDER_DEVICE_VIDEO(X)
#undef X
    for (auto &decoder : decoders) GetDeviceQueue(device.device, decoder.family, 0, &decoder.queue);
    lane(compute, computing);
    if (copying != UINT32_MAX) lane(copy, copying);
    if (encoding != UINT32_MAX) lane(encode, encoding);
    std::fprintf(stderr, "READY_RECORDER gpu=%04x:%04x name=\"%s\" compute=%d copy=%d encode=%d codecs=%#x\n", backend.vendor_id,
                 backend.device_id, name.c_str(), int(computing), int(copying), int(encoding), codecs);
}

void Gpu::lane(Lane &lane, uint32_t family)
{
    lane.family = family;
    GetDeviceQueue(device.device, family, 0, &lane.queue);
    const VkCommandPoolCreateInfo info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                       VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
    good(CreateCommandPool(device.device, &info, nullptr, &lane.pool), "command pool");
}

Gpu::~Gpu()
{
    if (device.device) {
        DeviceWaitIdle(device.device);
        for (Lane *l : {&compute, &copy, &encode}) if (l->pool) DestroyCommandPool(device.device, l->pool, nullptr);
        DestroyDevice(device.device, nullptr);
    }
    if (device.instance) DestroyInstance(device.instance, nullptr);
    if (backend.release) backend.release(backend.context);
}

uint32_t Gpu::memoryType(uint32_t bits, VkMemoryPropertyFlags wanted, VkMemoryPropertyFlags liked) const
{
    uint32_t best = UINT32_MAX;
    for (uint32_t i = 0; i < memories.memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags flags = memories.memoryTypes[i].propertyFlags;
        if (!(bits & 1u << i) || (flags & wanted) != wanted) continue;
        if ((flags & liked) == liked) return i;
        if (best == UINT32_MAX) best = i;
    }
    if (best == UINT32_MAX) fail("no memory of the kind the recorder needs");
    return best;
}

Buffer Gpu::buffer(VkDeviceSize size, VkBufferUsageFlags usage, Place place, const void *next)
{
    Buffer b{.size = size};
    const VkExternalMemoryBufferCreateInfo leaves{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, next,
                                                  VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, place == asFile ? &leaves : next, 0, size, usage};
    if (families.size() > 1) {
        info.sharingMode = VK_SHARING_MODE_CONCURRENT;
        info.queueFamilyIndexCount = uint32_t(families.size());
        info.pQueueFamilyIndices = families.data();
    }
    good(CreateBuffer(device.device, &info, nullptr, &b.buffer), "create a buffer");
    VkMemoryRequirements needs;
    GetBufferMemoryRequirements(device.device, b.buffer, &needs);
    const VkMemoryPropertyFlags visible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, cached = VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                coherent = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, local = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const uint32_t type = place == forReading ? memoryType(needs.memoryTypeBits, visible, cached | coherent) :
        place == forWriting ? memoryType(needs.memoryTypeBits, visible | coherent, 0) : memoryType(needs.memoryTypeBits, local, 0);
    b.coherent = memories.memoryTypes[type].propertyFlags & coherent;
    const VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, nullptr, VK_NULL_HANDLE, b.buffer};
    const VkExportMemoryAllocateInfo exported{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &dedicated,
                                              VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    const VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, place == asFile ? &exported : nullptr, needs.size, type};
    good(AllocateMemory(device.device, &allocation, nullptr, &b.memory), "memory for a buffer");
    good(BindBufferMemory(device.device, b.buffer, b.memory, 0), "bind a buffer");
    if (place == forReading || place == forWriting) {
        void *at = nullptr;
        good(MapMemory(device.device, b.memory, 0, VK_WHOLE_SIZE, 0, &at), "map a buffer");
        b.map = static_cast<uint8_t *>(at);
    }
    return b;
}

void Gpu::read(const Buffer &b) const
{
    if (b.coherent) return;
    const VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, b.memory, 0, VK_WHOLE_SIZE};
    good(InvalidateMappedMemoryRanges(device.device, 1, &range), "read a buffer");
}

Image Gpu::image(VkImageCreateInfo info, VkImageUsageFlags viewUsage, VkImageViewType view)
{
    Image i;
    info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.imageType = VK_IMAGE_TYPE_2D;
    info.extent.depth = info.mipLevels = 1;
    if (!info.arrayLayers) info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    if (families.size() > 1) {
        info.sharingMode = VK_SHARING_MODE_CONCURRENT;
        info.queueFamilyIndexCount = uint32_t(families.size());
        info.pQueueFamilyIndices = families.data();
    }
    good(CreateImage(device.device, &info, nullptr, &i.image), "create an image");
    VkMemoryRequirements needs;
    GetImageMemoryRequirements(device.device, i.image, &needs);
    const VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size,
                                          memoryType(needs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0)};
    good(AllocateMemory(device.device, &allocation, nullptr, &i.memory), "memory for an image");
    good(BindImageMemory(device.device, i.image, i.memory, 0), "bind an image");
    const VkImageViewUsageCreateInfo used{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, nullptr, viewUsage};
    const VkImageViewCreateInfo seen{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, &used, 0, i.image, view, info.format, {},
                                     {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, info.arrayLayers}};
    good(CreateImageView(device.device, &seen, nullptr, &i.view), "view an image");
    return i;
}

VkDeviceMemory Gpu::memory(const VkMemoryRequirements &needs)
{
    const VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size,
                                    memoryType(needs.memoryTypeBits, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VkDeviceMemory made;
    good(AllocateMemory(device.device, &info, nullptr, &made), "memory for the card's own use");
    return made;
}

void Gpu::destroy(Buffer &b)
{
    if (b.buffer) DestroyBuffer(device.device, b.buffer, nullptr);
    if (b.memory) FreeMemory(device.device, b.memory, nullptr);
    b = {};
}
void Gpu::destroy(Image &i)
{
    if (i.view) DestroyImageView(device.device, i.view, nullptr);
    if (i.image) DestroyImage(device.device, i.image, nullptr);
    if (i.memory) FreeMemory(device.device, i.memory, nullptr);
    i = {};
}

VkCommandBuffer Gpu::commands(const Lane &lane)
{
    const VkCommandBufferAllocateInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, lane.pool,
                                           VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer made;
    good(AllocateCommandBuffers(device.device, &info, &made), "command buffer");
    return made;
}

void Gpu::begin(VkCommandBuffer commands)
{
    const VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    good(BeginCommandBuffer(commands, &info), "begin commands");
}

void Gpu::submit(const Lane &lane, VkCommandBuffer commands, VkSemaphore done, uint64_t value, VkSemaphore wait, uint64_t after, VkFence fence)
{
    const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    submitAfter(lane, commands, done, value, wait ? 1u : 0u, &wait, &after, &all, fence);
}

void Gpu::submitAfter(const Lane &lane, VkCommandBuffer commands, VkSemaphore done, uint64_t value,
                      uint32_t count, const VkSemaphore *waits, const uint64_t *after,
                      const VkPipelineStageFlags *stages, VkFence fence)
{
    const VkTimelineSemaphoreSubmitInfo values{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr, count, after,
                                               done ? 1u : 0u, &value};
    VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO, &values};
    info.waitSemaphoreCount = count;
    info.pWaitSemaphores = waits;
    info.pWaitDstStageMask = stages;
    info.commandBufferCount = 1;
    info.pCommandBuffers = &commands;
    info.signalSemaphoreCount = done ? 1 : 0;
    info.pSignalSemaphores = &done;
    const std::lock_guard guard(turn);
    good(QueueSubmit(lane.queue, 1, &info, fence), "submit to the card");
}

VkSemaphore Gpu::timeline()
{
    const VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    const VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
    VkSemaphore made;
    good(CreateSemaphore(device.device, &info, nullptr, &made), "timeline semaphore");
    return made;
}

void Gpu::reached(VkSemaphore timeline, uint64_t value)
{
    const VkSemaphoreWaitInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &timeline, &value};
    const VkResult got = WaitSemaphores(device.device, &info, 10000000000ull);
    if (got == VK_TIMEOUT) fail("the card did not answer the recorder for ten seconds");
    good(got, "wait for the card");
}

void Gpu::barrier(VkCommandBuffer commands, VkImage image, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 before,
                  VkAccessFlags2 written, VkPipelineStageFlags2 after, VkAccessFlags2 access, uint32_t fromFamily, uint32_t toFamily)
{
    const VkImageMemoryBarrier2 one{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr, before, written, after, access, from, to,
                                    fromFamily, toFamily, image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS}};
    VkDependencyInfo all{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    all.imageMemoryBarrierCount = 1;
    all.pImageMemoryBarriers = &one;
    CmdPipelineBarrier2(commands, &all);
}

void Gpu::barrier(VkCommandBuffer commands, VkPipelineStageFlags2 before, VkAccessFlags2 written, VkPipelineStageFlags2 after,
                  VkAccessFlags2 access)
{
    const VkMemoryBarrier2 one{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, before, written, after, access};
    VkDependencyInfo all{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    all.memoryBarrierCount = 1;
    all.pMemoryBarriers = &one;
    CmdPipelineBarrier2(commands, &all);
}
