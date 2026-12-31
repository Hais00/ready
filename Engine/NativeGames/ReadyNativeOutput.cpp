// SPDX-License-Identifier: GPL-3.0-only
// PyroWave uses the same pinned shared library, Vulkan encoder and stream
// preset as ReadyVulkanPresent. Only a compressed packet crosses into the
// guest. Decoding and display belong to Ready's host process.
#include "ReadyNativeOutput.h"
#include "ReadyNativeDisplay.h"
#include "ReadyTelemetry.h"
#include "ReadyVulkanMemory.h"
#include "pyrowave.h"
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <string>
#include <vector>

namespace {
constexpr size_t limit = 16u << 20;

// A false frame callback permanently closes this output. Report only fixed
// stage labels and result codes, before the original failure is lost at the ABI.
bool frameError(const char *stage)
{
    fprintf(stderr, "READY_NATIVE_METAL output failed stage=%s\n", stage);
    return false;
}
bool frameError(const char *stage, VkResult status)
{
    fprintf(stderr, "READY_NATIVE_METAL output failed stage=%s vk=%d\n", stage, static_cast<int>(status));
    return false;
}
bool frameError(const char *stage, pyrowave_result status)
{
    fprintf(stderr, "READY_NATIVE_METAL output failed stage=%s pyro=%d\n", stage, static_cast<int>(status));
    return false;
}

// As in ReadyVulkanPresent, the codec's CPU-written uniform storage goes
// to ordinary coherent host memory. The Metal renderer keeps the complete
// device memory table. Only one Vulkan instance exists in this process.
PFN_vkGetInstanceProcAddr nextInstance = nullptr;
PFN_vkGetPhysicalDeviceMemoryProperties memory = nullptr;
PFN_vkGetPhysicalDeviceMemoryProperties2 memory2 = nullptr;

VKAPI_ATTR void VKAPI_CALL codecMemory(VkPhysicalDevice card, VkPhysicalDeviceMemoryProperties *properties)
{
    memory(card, properties);
    ready_vulkan_filter_bar(properties);
}
VKAPI_ATTR void VKAPI_CALL codecMemory2(VkPhysicalDevice card, VkPhysicalDeviceMemoryProperties2 *properties)
{
    memory2(card, properties);
    ready_vulkan_filter_bar(&properties->memoryProperties);
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL codecInstance(VkInstance instance, const char *name)
{
    const auto entry = nextInstance(instance, name);
    if (!entry || !name) return entry;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(codecInstance);
    if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties"))
        return reinterpret_cast<PFN_vkVoidFunction>(codecMemory);
    if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties2") || !strcmp(name, "vkGetPhysicalDeviceMemoryProperties2KHR"))
        return reinterpret_cast<PFN_vkVoidFunction>(codecMemory2);
    return entry;
}

uint32_t setting(const char *key, uint32_t fallback, uint32_t maximum)
{
    const char *text = getenv(key);
    if (!text || !*text) return fallback;
    uint32_t n = 0;
    const auto *end = text + strlen(text);
    const auto parsed = std::from_chars(text, end, n);
    return parsed.ec == std::errc{} && parsed.ptr == end && n <= maximum ? n : fallback;
}
}

struct ReadyNativeWave {
    // All pointers in the codec's creation structures remain live until teardown.
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    VkInstanceCreateInfo instance{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    pyrowave_device_create_queue_info codecQueue{};
    pyrowave_device_create_info setup{};
    std::vector<std::string> names;
    std::vector<const char *> ptrs;
    float priority = 1.f;
    VkDevice vk = VK_NULL_HANDLE;
    pyrowave_device codec = nullptr;
    // One encode in flight. busy hands the slot from submit to collect and back;
    // while it is set, only collect's thread touches the encoder and the bytes.
    // The two threads share codec without a lock: with a command buffer of ours
    // PyroWave keeps no fence of its own, so reading and packetizing touch only
    // that encoder's buffers and properties of the device that never change.
    struct Slot {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer command = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkQueryPool times = VK_NULL_HANDLE;
        pyrowave_encoder encoder = nullptr;
        uint32_t width = 0, height = 0, subsampling = 0;
        std::vector<uint8_t> bytes;
        std::atomic<bool> busy{false};
    } slots[3];
    uint32_t timeBits = 0;
    float timePeriod = 0.f;
    // What was last published and logged.
    struct { uint32_t width, height, chroma, mbps; } published{};
    const uint32_t requested = setting("READY_NATIVE_GPU_RATE", 0, 20000);
    const uint32_t chroma = setting("READY_NATIVE_GPU_CHROMA", 444, 444);
    const uint32_t hz = setting("READY_NATIVE_GPU_HZ", 60, 2000);

#define VK_PROC(name) PFN_##name name = nullptr
    VK_PROC(vkCreateCommandPool);
    VK_PROC(vkAllocateCommandBuffers);
    VK_PROC(vkCreateFence);
    VK_PROC(vkDestroyFence);
    VK_PROC(vkDestroyCommandPool);
    VK_PROC(vkBeginCommandBuffer);
    VK_PROC(vkCmdPipelineBarrier);
    VK_PROC(vkEndCommandBuffer);
    VK_PROC(vkQueueSubmit);
    VK_PROC(vkWaitForFences);
    VK_PROC(vkResetCommandPool);
    VK_PROC(vkResetFences);
    VK_PROC(vkQueueWaitIdle);
    VK_PROC(vkCreateQueryPool);
    VK_PROC(vkDestroyQueryPool);
    VK_PROC(vkCmdResetQueryPool);
    VK_PROC(vkCmdWriteTimestamp);
    VK_PROC(vkGetQueryPoolResults);
#undef VK_PROC
#define PYRO_PROC(name) decltype(&::pyrowave_##name) name = nullptr
    PYRO_PROC(get_api_version);
    PYRO_PROC(create_device);
    PYRO_PROC(device_destroy);
    PYRO_PROC(device_set_queue_type);
    PYRO_PROC(device_set_command_buffer);
    PYRO_PROC(encoder_create);
    PYRO_PROC(encoder_destroy);
    PYRO_PROC(encoder_encode_gpu_scaled);
    PYRO_PROC(encoder_get_mapped_raw_bitstream);
    PYRO_PROC(encoder_compute_num_packets);
    PYRO_PROC(encoder_packetize);
#undef PYRO_PROC

    ~ReadyNativeWave()
    {
        for (auto &slot : slots)
            if (slot.encoder) encoder_destroy(slot.encoder);
        if (codec) device_destroy(codec);
        for (auto &slot : slots) {
            if (slot.times) vkDestroyQueryPool(vk, slot.times, nullptr);
            if (slot.fence) vkDestroyFence(vk, slot.fence, nullptr);
            if (slot.pool) vkDestroyCommandPool(vk, slot.pool, nullptr);
        }
    }

    bool configure(void *library, VkInstance instanceHandle, VkPhysicalDevice physical,
                   VkDevice logical, PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa,
                   VkQueue queue, uint32_t family, const char *const *extensions, uint32_t count)
    {
        vk = logical;
#define BIND_VK(name) if (!(name = reinterpret_cast<PFN_##name>(gdpa(vk,#name)))) return false
        BIND_VK(vkCreateCommandPool);
        BIND_VK(vkAllocateCommandBuffers);
        BIND_VK(vkCreateFence);
        BIND_VK(vkDestroyFence);
        BIND_VK(vkDestroyCommandPool);
        BIND_VK(vkBeginCommandBuffer);
        BIND_VK(vkCmdPipelineBarrier);
        BIND_VK(vkEndCommandBuffer);
        BIND_VK(vkQueueSubmit);
        BIND_VK(vkWaitForFences);
        BIND_VK(vkResetCommandPool);
        BIND_VK(vkResetFences);
        BIND_VK(vkQueueWaitIdle);
        BIND_VK(vkCreateQueryPool);
        BIND_VK(vkDestroyQueryPool);
        BIND_VK(vkCmdResetQueryPool);
        BIND_VK(vkCmdWriteTimestamp);
        BIND_VK(vkGetQueryPoolResults);
#undef BIND_VK
#define BIND_PYRO(name) if (!(name = reinterpret_cast<decltype(name)>(dlsym(library,"pyrowave_" #name)))) return false
        BIND_PYRO(get_api_version);
        BIND_PYRO(create_device);
        BIND_PYRO(device_destroy);
        BIND_PYRO(device_set_queue_type);
        BIND_PYRO(device_set_command_buffer);
        BIND_PYRO(encoder_create);
        BIND_PYRO(encoder_destroy);
        BIND_PYRO(encoder_encode_gpu_scaled);
        BIND_PYRO(encoder_get_mapped_raw_bitstream);
        BIND_PYRO(encoder_compute_num_packets);
        BIND_PYRO(encoder_packetize);
#undef BIND_PYRO
        uint32_t major = 0, minor = 0, patch = 0;
        get_api_version(&major, &minor, &patch);
        if (major != PYROWAVE_API_VERSION_MAJOR || minor != PYROWAVE_API_VERSION_MINOR) return false;

        // Required and enabled by the pinned translator. Float16 is optional
        // there, and is verified in output.rs before selecting this route.
        features.pNext = &f11;
        f11.pNext = &f12;
        f12.pNext = &f13;
        features.features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
        features.features.shaderStorageImageExtendedFormats = VK_TRUE;
        features.features.shaderInt16 = VK_TRUE;
        f11.storageBuffer16BitAccess = VK_TRUE;
        f12.storageBuffer8BitAccess = VK_TRUE;
        f12.shaderFloat16 = VK_TRUE;
        f12.timelineSemaphore = VK_TRUE;
        f13.subgroupSizeControl = VK_TRUE;
        f13.computeFullSubgroups = VK_TRUE;
        f13.synchronization2 = VK_TRUE;
        app.apiVersion = VK_API_VERSION_1_3;
        instance.pApplicationInfo = &app;
        codecQueue = {queue, family, 0};
        queueInfo.queueFamilyIndex = family;
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        deviceInfo.pNext = &features;
        deviceInfo.pQueueCreateInfos = &queueInfo;
        deviceInfo.queueCreateInfoCount = 1;
        for (uint32_t i=0; i<count; ++i) names.emplace_back(extensions[i]);
        for (auto &name : names) ptrs.push_back(name.c_str());
        deviceInfo.enabledExtensionCount = count;
        deviceInfo.ppEnabledExtensionNames = ptrs.data();
        nextInstance = gipa;
        memory = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(gipa(instanceHandle, "vkGetPhysicalDeviceMemoryProperties"));
        memory2 = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(gipa(instanceHandle, "vkGetPhysicalDeviceMemoryProperties2"));
        if (!memory || !memory2) return false;
        setup.GetInstanceProcAddr = codecInstance;
        setup.instance = instanceHandle;
        setup.physical_device = physical;
        setup.device = vk;
        setup.instance_create_info = &instance;
        setup.device_create_info = &deviceInfo;
        setup.queue_info = &codecQueue;
        setup.queue_info_count = 1;
        if (create_device(&setup, &codec) != PYROWAVE_SUCCESS ||
            device_set_queue_type(codec, VK_QUEUE_GRAPHICS_BIT) != PYROWAVE_SUCCESS) return false;
        const auto families = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
            gipa(instanceHandle, "vkGetPhysicalDeviceQueueFamilyProperties"));
        const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
            gipa(instanceHandle, "vkGetPhysicalDeviceProperties"));
        if (!families || !properties) return false;
        uint32_t total = 0;
        families(physical, &total, nullptr);
        std::vector<VkQueueFamilyProperties> queues(total);
        families(physical, &total, queues.data());
        if (family >= total) return false;
        timeBits = queues[family].timestampValidBits;
        VkPhysicalDeviceProperties device{};
        properties(physical, &device);
        timePeriod = device.limits.timestampPeriod;
        return true;
    }

    // Each object is made once, at the slot's first use.
    bool prepare(Slot &slot)
    {
        if (!slot.pool) {
            VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pc.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            pc.queueFamilyIndex = codecQueue.familyIndex;
            if (auto status = vkCreateCommandPool(vk, &pc, nullptr, &slot.pool); status != VK_SUCCESS)
                return frameError("command-pool", status);
        }
        if (!slot.command) {
            VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            ai.commandPool = slot.pool;
            ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ai.commandBufferCount = 1;
            if (auto status = vkAllocateCommandBuffers(vk, &ai, &slot.command); status != VK_SUCCESS)
                return frameError("command-buffer", status);
        }
        if (!slot.fence) {
            VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (auto status = vkCreateFence(vk, &fc, nullptr, &slot.fence); status != VK_SUCCESS)
                return frameError("fence", status);
        }
        if (!slot.times && timeBits) {
            VkQueryPoolCreateInfo qc{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qc.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qc.queryCount = 2;
            if (auto status = vkCreateQueryPool(vk, &qc, nullptr, &slot.times); status != VK_SUCCESS)
                return frameError("query-pool", status);
        }
        return true;
    }

    void transition(VkCommandBuffer command, VkImage frame, VkImageLayout home, bool sampling)
    {
        VkImageMemoryBarrier move{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        move.image = frame;
        move.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        move.srcQueueFamilyIndex = move.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        move.oldLayout = sampling ? home : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        move.newLayout = sampling ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : home;
        move.srcAccessMask = sampling ? VK_ACCESS_MEMORY_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT;
        move.dstAccessMask = sampling ? VK_ACCESS_SHADER_READ_BIT : (VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT);
        vkCmdPipelineBarrier(command,
            sampling ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            sampling ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            0, 0, nullptr, 0, nullptr, 1, &move);
    }

    bool submit(VkImage frame, VkImageLayout home, uint32_t w, uint32_t h, uint32_t *index)
    {
        if (!frame || w < 128 || h < 128 || w > 8192 || h > 8192 || uint64_t(w) * h > 8192u * 4320u)
            return frameError("input-extent");
        auto *telemetry = ready_telemetry_shared();
        // One atomic pair. Changes from the existing Performance pane take
        // effect at a frame boundary without restarting Ready or the game.
        const auto policy = telemetry ? __atomic_load_n(&telemetry->stream_policy, __ATOMIC_ACQUIRE) : 0u;
        const auto preset = policy & 0x80000000u ?
            ready_stream_preset(w, h, policy & 0x3fffffffu, policy & 0x40000000u ? 420 : 444) :
            ready_stream_preset(w, h, requested, chroma);
        const size_t budget = static_cast<size_t>(std::clamp(preset.mbps * 1.0e6 / 8.0 / (hz ? hz : 60), 65536., 8388608.));
        const auto idle = std::find_if(std::begin(slots), std::end(slots),
            [](const Slot &s) { return !s.busy.load(std::memory_order_acquire); });
        if (idle == std::end(slots)) return frameError("no-free-slot");
        Slot &slot = *idle;
        if (!prepare(slot)) return false;
        if (!slot.encoder || slot.width != w || slot.height != h || preset.chroma != slot.subsampling) {
            pyrowave_encoder_create_info create{};
            create.device = codec;
            create.width = static_cast<int>(w);
            create.height = static_cast<int>(h);
            create.chroma = preset.chroma == 420 ? PYROWAVE_CHROMA_SUBSAMPLING_420 : PYROWAVE_CHROMA_SUBSAMPLING_444;
            pyrowave_encoder replacement = nullptr;
            if (auto result = encoder_create(&create, &replacement); result != PYROWAVE_SUCCESS)
                return frameError("encoder-create", result);
            if (slot.encoder) encoder_destroy(slot.encoder);
            slot.encoder = replacement;
            slot.width = w;
            slot.height = h;
            slot.subsampling = preset.chroma;
        }
        if (published.width != w || published.height != h || published.chroma != preset.chroma ||
            published.mbps != preset.mbps) {
            published = {w, h, preset.chroma, preset.mbps};
            if (telemetry) {
                const ReadyTelemetryStreamInfo info{READY_STREAM_PYROWAVE,preset.chroma,w,h,w,h,
                    static_cast<double>(hz),static_cast<double>(preset.mbps),budget};
                ready_telemetry_publish_stream_info(telemetry, &info);
            }
            fprintf(stderr, "READY_NATIVE_METAL PyroWave %ux%u mbps=%u chroma=%u hz=%u budget=%zu\n",
                    w, h, preset.mbps, preset.chroma, hz, budget);
        }
        if (auto status = vkResetCommandPool(vk, slot.pool, 0); status != VK_SUCCESS)
            return frameError("reset-pool", status);
        if (auto status = vkResetFences(vk, 1, &slot.fence); status != VK_SUCCESS)
            return frameError("reset-fence", status);
        const VkCommandBuffer command = slot.command;
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (auto status = vkBeginCommandBuffer(command, &begin); status != VK_SUCCESS)
            return frameError("command-begin", status);
        // Bottom of pipe: the first time is when the work ahead has finished, so
        // the difference is the encode alone.
        if (slot.times) {
            vkCmdResetQueryPool(command, slot.times, 0, 2);
            vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, slot.times, 0);
        }
        transition(command, frame, home, true);
        pyrowave_scaled_encode_info input{};
        input.view.image = frame;
        input.view.width = w;
        input.view.height = h;
        input.view.image_format = VK_FORMAT_B8G8R8A8_UNORM;
        input.view.view_format = input.view.image_format;
        input.view.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        input.view.swizzle = VK_COMPONENT_SWIZZLE_IDENTITY;
        input.view.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        input.input_color_space = input.output_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        input.intermediate_plane_format = VK_FORMAT_R16_UNORM;
        input.ycbcr_chroma_midpoint = .5f;
        input.force_linear_filtering = true;
        input.skip_dither = true;
        input.ycbcr_range = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
        const pyrowave_rate_control control{budget};
        device_set_command_buffer(codec, command);
        auto result = encoder_encode_gpu_scaled(slot.encoder, nullptr, nullptr, &input, &control);
        device_set_command_buffer(codec, VK_NULL_HANDLE);
        if (result != PYROWAVE_SUCCESS) return frameError("encode", result);
        transition(command, frame, home, false);
        if (slot.times) vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, slot.times, 1);
        if (auto status = vkEndCommandBuffer(command); status != VK_SUCCESS)
            return frameError("command-end", status);
        VkSubmitInfo work{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        work.pCommandBuffers = &slot.command;
        work.commandBufferCount = 1;
        if (auto status = vkQueueSubmit(codecQueue.queue, 1, &work, slot.fence); status != VK_SUCCESS)
            return frameError("queue-submit", status);
        slot.busy.store(true, std::memory_order_release);
        *index = static_cast<uint32_t>(&slot - slots);
        return true;
    }

    // Never release an image still being read. A holder of the queue lock drains
    // the queue; without it, only the fence may be waited for, however long.
    bool wait(Slot &slot, bool queueHeld)
    {
        const auto status = vkWaitForFences(vk, 1, &slot.fence, VK_TRUE, 5000000000ull);
        if (status == VK_SUCCESS) return true;
        // Report the wait error even if draining takes longer than the guest's deadline.
        frameError("fence-wait", status);
        const auto drain = queueHeld ? vkQueueWaitIdle(codecQueue.queue)
                                     : vkWaitForFences(vk, 1, &slot.fence, VK_TRUE, UINT64_MAX);
        if (drain != VK_SUCCESS) return frameError("queue-drain", drain);
        return false;
    }

    bool packet(Slot &slot, const void **packetBytes, size_t *packetLength)
    {
        auto &bytes = slot.bytes;
        // Copy only the compressed wire packet, excluding unused encoder capacity.
        const void *stream = nullptr, *meta = nullptr;
        size_t size = 0, metaSize = 0, count = 0;
        auto result = encoder_get_mapped_raw_bitstream(slot.encoder, &stream, &size, &meta, &metaSize);
        if (result != PYROWAVE_SUCCESS) return frameError("map-stream", result);
        if (!stream || !meta || !size || size > limit - 8) return frameError("stream-bounds");
        bytes.resize(size+8);
        result = encoder_compute_num_packets(slot.encoder, bytes.size(), &count);
        if (result != PYROWAVE_SUCCESS) return frameError("packet-count", result);
        if (count != 1) return frameError("packet-count-invalid");
        pyrowave_packet wire{};
        result = encoder_packetize(slot.encoder, &wire, bytes.size(), &count, bytes.data(), bytes.size());
        if (result != PYROWAVE_SUCCESS) return frameError("packetize", result);
        if (count != 1 || wire.offset || wire.size < 8 || wire.size > bytes.size())
            return frameError("packet-bounds");
        *packetBytes = bytes.data();
        *packetLength = wire.size;
        return true;
    }

    uint64_t gpuTime(Slot &slot)
    {
        uint64_t at[2] = {};
        if (!slot.times || vkGetQueryPoolResults(vk, slot.times, 0, 2, sizeof(at), at, sizeof(at[0]),
                                                 VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
            return 0;
        const uint64_t mask = timeBits >= 64 ? UINT64_MAX : (uint64_t(1) << timeBits) - 1;
        return static_cast<uint64_t>(static_cast<double>((at[1] - at[0]) & mask) * timePeriod);
    }

    bool collect(uint32_t index, const void **packetBytes, size_t *packetLength, uint64_t *gpuNS)
    {
        if (index >= std::size(slots) || !slots[index].busy.load(std::memory_order_acquire))
            return frameError("collect-slot");
        Slot &slot = slots[index];
        bool ok = wait(slot, false);
        if (ok && !packetBytes) return true;
        if (ok) {
            *gpuNS = gpuTime(slot);
            ok = packet(slot, packetBytes, packetLength);
        }
        slot.busy.store(false, std::memory_order_release);
        return ok;
    }

    // The synchronous route, whole under the queue lock.
    bool encode(VkImage frame, VkImageLayout home, uint32_t w, uint32_t h,
                const void **packetBytes, size_t *packetLength)
    {
        uint32_t index = 0;
        if (!submit(frame, home, w, h, &index)) return false;
        Slot &slot = slots[index];
        const bool ok = wait(slot, true) && packet(slot, packetBytes, packetLength);
        slot.busy.store(false, std::memory_order_release);
        return ok;
    }
};

namespace {
bool start(void *opaque, VkInstance instance, VkPhysicalDevice physical, VkDevice device,
           PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa, VkQueue queue, uint32_t family,
           const char *const *extensions, uint32_t count) try
{
    auto &ctx = *static_cast<ReadyOutputContext *>(opaque);
    if (ctx.mode == 1) {
        ctx.display = ready_native_display_create(ctx.library, ctx.client, instance, physical, device, gipa, gdpa, queue, family);
        return ctx.display != nullptr;
    }
    if (ctx.mode != 2) return false;
    auto wave = std::make_unique<ReadyNativeWave>();
    if (!wave->configure(ctx.library, instance, physical, device, gipa, gdpa, queue, family, extensions, count)) return false;
    ctx.wave = wave.release();
    return true;
} catch (...) { return false; }

bool frame(void *opaque, VkImage image, VkImageLayout layout, uint32_t w, uint32_t h, const void **bytes, size_t *size) try
{
    auto &ctx = *static_cast<ReadyOutputContext *>(opaque);
    if (ctx.display) return ready_native_display_present(ctx.display, image, layout, w, h) || frameError("display");
    if (!ctx.wave) return frameError("output-unavailable");
    return ctx.wave->encode(image, layout, w, h, bytes, size);
} catch (...) { return frameError("frame-exception"); }

bool submit(void *opaque, VkImage image, VkImageLayout layout, uint32_t w, uint32_t h, uint32_t *slot) try
{
    auto &ctx = *static_cast<ReadyOutputContext *>(opaque);
    if (!ctx.wave) return frameError("output-unavailable");
    return ctx.wave->submit(image, layout, w, h, slot);
} catch (...) { return frameError("submit-exception"); }

bool collect(void *opaque, uint32_t slot, const void **bytes, size_t *size, uint64_t *gpuNS) try
{
    auto &ctx = *static_cast<ReadyOutputContext *>(opaque);
    if (!ctx.wave) return frameError("output-unavailable");
    return ctx.wave->collect(slot, bytes, size, gpuNS);
} catch (...) { return frameError("collect-exception"); }

void stop(void *opaque)
{
    auto &ctx = *static_cast<ReadyOutputContext *>(opaque);
    if (ctx.display) ready_native_display_destroy(ctx.display);
    ctx.display = nullptr;
    delete ctx.wave;
    ctx.wave = nullptr;
}
}

ReadyNativeOutput ready_native_output(ReadyOutputContext *context)
{
    return {context->mode,context,start,frame,stop,submit,collect};
}
