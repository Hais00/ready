// SPDX-License-Identifier: GPL-3.0-only
#import "ReadyVulkanPresentPyroWave.h"
#import "ReadyPyrowaveDecoder.h"
#import <Metal/Metal.h>
#include "pyrowave.h"
#include <dlfcn.h>
#include <time.h>
#include <algorithm>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr size_t kMaximumPacketBytes = 16 * 1024 * 1024;
const char kLibrary[] = "libpyrowave-shared.1.dylib";

void anchor() {}

std::string sibling(const char *name)
{
    Dl_info info{};
    if (!dladdr(reinterpret_cast<void *>(&anchor), &info) || !info.dli_fname) return {};
    std::string path(info.dli_fname);
    const auto slash = path.rfind('/');
    if (slash == std::string::npos) return {};
    path.resize(slash + 1);
    return path + name;
}

struct Api {
    decltype(&pyrowave_create_device) createDevice = nullptr;
    decltype(&pyrowave_device_destroy) destroyDevice = nullptr;
    decltype(&pyrowave_device_set_queue_type) setQueueType = nullptr;
    decltype(&pyrowave_device_set_command_buffer) setCommandBuffer = nullptr;
    decltype(&pyrowave_encoder_create) createEncoder = nullptr;
    decltype(&pyrowave_encoder_destroy) destroyEncoder = nullptr;
    decltype(&pyrowave_encoder_encode_gpu_scaled) encode = nullptr;
    decltype(&pyrowave_encoder_get_mapped_raw_bitstream) mappedBitstream = nullptr;
    decltype(&pyrowave_encoder_compute_num_packets) packetCount = nullptr;
    decltype(&pyrowave_encoder_packetize) packetize = nullptr;
    decltype(&pyrowave_device_report_performance_stats) reportStats = nullptr; /* optional */

    template <typename F> static bool resolve(void *library, const char *name, F &function)
    {
        function = reinterpret_cast<F>(dlsym(library, name));
        return function != nullptr;
    }
    bool load(void *library)
    {
        decltype(&pyrowave_get_api_version) version = nullptr;
        if (!resolve(library, "pyrowave_get_api_version", version)) return false;
        uint32_t major = 0, minor = 0, patch = 0;
        version(&major, &minor, &patch);
        (void)resolve(library, "pyrowave_device_report_performance_stats", reportStats);
        return major == PYROWAVE_API_VERSION_MAJOR && minor == PYROWAVE_API_VERSION_MINOR &&
               resolve(library, "pyrowave_create_device", createDevice) &&
               resolve(library, "pyrowave_device_destroy", destroyDevice) &&
               resolve(library, "pyrowave_device_set_queue_type", setQueueType) &&
               resolve(library, "pyrowave_device_set_command_buffer", setCommandBuffer) &&
               resolve(library, "pyrowave_encoder_create", createEncoder) &&
               resolve(library, "pyrowave_encoder_destroy", destroyEncoder) &&
               resolve(library, "pyrowave_encoder_encode_gpu_scaled", encode) &&
               resolve(library, "pyrowave_encoder_get_mapped_raw_bitstream", mappedBitstream) &&
               resolve(library, "pyrowave_encoder_compute_num_packets", packetCount) &&
               resolve(library, "pyrowave_encoder_packetize", packetize);
    }
};

Api *api()
{
    static Api *loaded = []() -> Api * {
        const std::string path = sibling(kLibrary);
        void *library = path.empty() ? nullptr : dlopen(path.c_str(), RTLD_LOCAL | RTLD_NOW);
        if (!library) {
            fprintf(stderr, "READY_PYROWAVE library unavailable: %s\n", dlerror());
            return nullptr;
        }
        auto *table = new (std::nothrow) Api;
        if (!table || !table->load(library)) {
            fprintf(stderr, "READY_PYROWAVE library API mismatch\n");
            delete table;
            return nullptr;
        }
        return table;
    }();
    return loaded;
}

template <class T> T *find(VkDeviceCreateInfo &device, VkStructureType type)
{
    for (auto *s = static_cast<const VkBaseInStructure *>(device.pNext); s; s = s->pNext)
        if (s->sType == type) return reinterpret_cast<T *>(const_cast<VkBaseInStructure *>(s));
    return nullptr;
}

VkFormat unormFormat(VkFormat format)
{
    switch (format) {
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
    default: return VK_FORMAT_UNDEFINED;
    }
}

}  // namespace

/* Feature request: enables in the caller's chain, records originals for restore,
 * and owns a description chain for PyroWave's view of the device. */
struct ReadyPyroWaveFeatures {
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    VkPhysicalDeviceVulkan11Features v11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    /* Storage appended to the caller's chain when it lacks a structure. */
    VkPhysicalDeviceFeatures core{};
    VkPhysicalDevice16BitStorageFeatures storage16{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES};
    VkPhysicalDevice8BitStorageFeatures storage8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES};
    VkPhysicalDeviceShaderFloat16Int8Features arithmetic{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES};
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
    VkPhysicalDeviceSynchronization2Features sync2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
    VkPhysicalDeviceSubgroupSizeControlFeatures subgroup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES};
    const void *originalChain = nullptr;
    const VkPhysicalDeviceFeatures *originalCore = nullptr;
    std::vector<std::pair<VkBool32 *, VkBool32>> changes;

    ReadyPyroWaveFeatures()
    {
        features.pNext = &v11;
        v11.pNext = &v12;
        v12.pNext = &v13;
    }
    void enable(VkBool32 &value)
    {
        changes.emplace_back(&value, value);
        value = VK_TRUE;
    }
    template <class T> T *get(VkDeviceCreateInfo &device, T &storage, VkStructureType type)
    {
        if (auto *existing = find<T>(device, type)) return existing;
        storage.pNext = const_cast<void *>(device.pNext);
        device.pNext = &storage;
        (void)type;
        return &storage;
    }
};

ReadyPyroWaveFeatures *ready_pyrowave_prepare_device(VkDeviceCreateInfo *info, VkPhysicalDevice physical,
                                                     PFN_vkGetInstanceProcAddr gipa, VkInstance instance)
{
    if (!info || !gipa || !api()) return nullptr;
    auto getProperties = (PFN_vkGetPhysicalDeviceProperties)gipa(instance, "vkGetPhysicalDeviceProperties");
    auto getFeatures = (PFN_vkGetPhysicalDeviceFeatures2)gipa(instance, "vkGetPhysicalDeviceFeatures2");
    if (!getProperties || !getFeatures) return nullptr;
    VkPhysicalDeviceProperties properties{};
    getProperties(physical, &properties);
    if (properties.apiVersion < VK_API_VERSION_1_3) return nullptr;
    auto supported = std::make_unique<ReadyPyroWaveFeatures>();
    getFeatures(physical, &supported->features);
    if (!supported->features.features.shaderInt16 || !supported->features.features.shaderStorageImageWriteWithoutFormat ||
        !supported->v11.storageBuffer16BitAccess || !supported->v12.storageBuffer8BitAccess ||
        !supported->v12.shaderFloat16 || !supported->v12.timelineSemaphore ||
        !supported->v13.subgroupSizeControl || !supported->v13.computeFullSubgroups || !supported->v13.synchronization2) {
        fprintf(stderr, "READY_PYROWAVE device lacks encoder features\n");
        return nullptr;
    }
    auto *r = new (std::nothrow) ReadyPyroWaveFeatures;
    if (!r) return nullptr;
    VkDeviceCreateInfo &device = *info;
    r->originalChain = device.pNext;
    r->originalCore = device.pEnabledFeatures;
    if (auto *features = find<VkPhysicalDeviceFeatures2>(device, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2)) {
        r->enable(features->features.shaderInt16);
        r->enable(features->features.shaderStorageImageWriteWithoutFormat);
        if (supported->features.features.shaderStorageImageExtendedFormats)
            r->enable(features->features.shaderStorageImageExtendedFormats);
        r->features.features = features->features;
    } else {
        if (device.pEnabledFeatures) r->core = *device.pEnabledFeatures;
        r->core.shaderInt16 = VK_TRUE;
        r->core.shaderStorageImageWriteWithoutFormat = VK_TRUE;
        r->core.shaderStorageImageExtendedFormats |= supported->features.features.shaderStorageImageExtendedFormats;
        device.pEnabledFeatures = &r->core;
        r->features.features = r->core;
    }
    if (auto *v11 = find<VkPhysicalDeviceVulkan11Features>(device, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES))
        r->enable(v11->storageBuffer16BitAccess);
    else
        r->enable(r->get(device, r->storage16, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES)->storageBuffer16BitAccess);
    if (auto *v12 = find<VkPhysicalDeviceVulkan12Features>(device, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES)) {
        r->enable(v12->storageBuffer8BitAccess);
        r->enable(v12->shaderFloat16);
        r->enable(v12->timelineSemaphore);
    } else {
        r->enable(r->get(device, r->storage8, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES)->storageBuffer8BitAccess);
        r->enable(r->get(device, r->arithmetic, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES)->shaderFloat16);
        r->enable(r->get(device, r->timeline, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES)->timelineSemaphore);
    }
    if (auto *v13 = find<VkPhysicalDeviceVulkan13Features>(device, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES)) {
        r->enable(v13->subgroupSizeControl);
        r->enable(v13->computeFullSubgroups);
        r->enable(v13->synchronization2);
    } else {
        auto *subgroup = r->get(device, r->subgroup, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES);
        r->enable(subgroup->subgroupSizeControl);
        r->enable(subgroup->computeFullSubgroups);
        r->enable(r->get(device, r->sync2, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES)->synchronization2);
    }
    /* PyroWave's view: exactly what it relies on, all enabled. */
    r->features.features.shaderInt16 = VK_TRUE;
    r->features.features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
    r->v11.storageBuffer16BitAccess = VK_TRUE;
    r->v12.storageBuffer8BitAccess = VK_TRUE;
    r->v12.shaderFloat16 = VK_TRUE;
    r->v12.timelineSemaphore = VK_TRUE;
    r->v13.subgroupSizeControl = VK_TRUE;
    r->v13.computeFullSubgroups = VK_TRUE;
    r->v13.synchronization2 = VK_TRUE;
    return r;
}

void ready_pyrowave_restore_device(ReadyPyroWaveFeatures *r, VkDeviceCreateInfo *info)
{
    if (!r || !info) return;
    for (auto it = r->changes.rbegin(); it != r->changes.rend(); ++it) *it->first = it->second;
    r->changes.clear();
    info->pNext = r->originalChain;
    info->pEnabledFeatures = r->originalCore;
}

void ready_pyrowave_release_features(ReadyPyroWaveFeatures *r) { delete r; }

// A packet travels from the encoder fence to one decoder job. The storage
// is independent of the next recording, even across a format change.
struct ReadyPyroWavePacket {
    struct Release { void operator()(void *p) const { ReadyPyrowaveRelease(p); } };
    std::unique_ptr<void, Release> prepared;
    std::unique_ptr<uint8_t[]> bytes;
    size_t capacity = 0;

    void *decode(void *decoder, size_t length, void *target, double at) const {
        return ReadyPyrowaveDecodeFrame(decoder, prepared.get(), prepared ? nullptr : bytes.get(), length, target, at);
    }
};

struct ReadyPyroWave {
    Api *api = nullptr;
    pyrowave_device device = nullptr;
    pyrowave_encoder encoder = nullptr;
    /* What the codec is told about the device's queues: only the caller's own
     * (see ready_pyrowave_create). */
    pyrowave_device_create_queue_info queues[2]{};
    VkDeviceQueueCreateInfo queueInfos[2]{};
    float priorities[2] = {1.0f, 1.0f};
    VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    void *decoder = nullptr;
    VkExtent2D extent{};
    ReadyPyroWavePacket packet;
    void *metal = nullptr; // retained by the decoder
    unsigned encodedChroma = 0;
    bool direct = true;
    double reportSeconds = 0;
    uint64_t lastReport = 0;
    bool pending = false;
    unsigned chromaOverride = 0;
};

ReadyPyroWave *ready_pyrowave_create(const ReadyPyroWaveNative *n)
{
    Api *table = api();
    if (!table || !n || !n->features || !n->queue || !n->metal_device) return nullptr;
    auto *c = new (std::nothrow) ReadyPyroWave;
    if (!c) return nullptr;
    c->api = table;
    c->metal = n->metal_device;
    const char *prepared = getenv("READY_PYROWAVE_PREPARED");
    c->direct = !prepared || strcmp(prepared, "0");
    if (const char *stats = getenv("READY_PYROWAVE_STATS")) c->reportSeconds = atof(stats);
    c->application.apiVersion = VK_API_VERSION_1_3;
    c->instanceInfo.pApplicationInfo = &c->application;
    c->deviceInfo.pNext = &n->features->features;
    /* The codec's Vulkan backend chooses its queues itself from the device's
     * queue list: the first queue of the first graphics family, the first of
     * a compute-only family, and so on, and it fetches with vkGetDeviceQueue
     * whatever it is not handed. Given the real list it takes the
     * application's queues (index 0): it then submits to queues another
     * thread owns, and it judges its frames complete by a fence on a queue
     * the encode never ran on, recycling resources the pending encode still
     * uses (the GPU then executes a corrupted command stream). So the list
     * it sees holds only the caller's queues, renumbered from 0 per family,
     * and each of those slots is mapped to the real queue. */
    const VkQueue graphics = n->graphics_queue ? n->graphics_queue : n->queue;
    const uint32_t graphicsFamily = n->graphics_queue ? n->graphics_family : n->queue_family;
    uint32_t infoCount = 0, slotCount = 0;
    const auto addSlot = [&](uint32_t family, VkQueue queue) {
        uint32_t i = 0;
        while (i < infoCount && c->queueInfos[i].queueFamilyIndex != family) ++i;
        if (i == infoCount) {
            c->queueInfos[infoCount] = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
            c->queueInfos[infoCount].queueFamilyIndex = family;
            c->queueInfos[infoCount].pQueuePriorities = c->priorities;
            ++infoCount;
        }
        c->queues[slotCount++] = {queue, family, c->queueInfos[i].queueCount++};
    };
    addSlot(graphicsFamily, graphics);
    if (n->queue != graphics) addSlot(n->queue_family, n->queue);
    c->deviceInfo.queueCreateInfoCount = infoCount;
    c->deviceInfo.pQueueCreateInfos = c->queueInfos;
    c->deviceInfo.enabledExtensionCount = n->device_extension_count;
    c->deviceInfo.ppEnabledExtensionNames = n->device_extensions;
    pyrowave_device_create_info info{};
    info.GetInstanceProcAddr = n->gipa;
    info.instance = n->instance;
    info.physical_device = n->physical;
    info.device = n->device;
    info.instance_create_info = &c->instanceInfo;
    info.device_create_info = &c->deviceInfo;
    info.queue_info = c->queues;
    info.queue_info_count = slotCount;
    info.queue_lock_callback = n->lock;
    info.queue_unlock_callback = n->unlock;
    info.userdata = n->lock_context;
    pyrowave_result result = table->createDevice(&info, &c->device);
    if (result == PYROWAVE_SUCCESS)
        result = table->setQueueType(c->device, n->queue_type ? VkQueueFlagBits(n->queue_type) : VK_QUEUE_GRAPHICS_BIT);
    if (result == PYROWAVE_SUCCESS) c->decoder = ReadyPyrowaveDecoderCreate(n->metal_device);
    if (result != PYROWAVE_SUCCESS || !c->decoder) {
        fprintf(stderr, "READY_PYROWAVE create failed result=%d decoder=%p\n", (int)result, c->decoder);
        ready_pyrowave_destroy(c);
        return nullptr;
    }
    fprintf(stderr, "READY_PYROWAVE device ready\n");
    return c;
}

void ready_pyrowave_set_chroma(ReadyPyroWave *c, unsigned chroma)
{
    if (!c || (chroma != 420 && chroma != 444) || chroma == c->chromaOverride) return;
    c->chromaOverride = chroma;
    c->extent = {}; // Recreate the encoder after the preceding packet has been consumed.
}

bool ready_pyrowave_record(ReadyPyroWave *c, VkCommandBuffer cmd, VkImage image, VkFormat format, VkExtent2D extent,
                           VkExtent2D output, size_t budget_bytes)
{
    const VkFormat sampled = unormFormat(format);
    if (!output.width || !output.height) output = extent;
    if (!c || !cmd || !image || sampled == VK_FORMAT_UNDEFINED || c->pending || output.width < 128 ||
        output.height < 128 || output.width > 8192 || output.height > 8192 ||
        uint64_t(output.width) * output.height > 8192u * 4320u)
        return false;
    if (!c->encoder || output.width != c->extent.width || output.height != c->extent.height) {
        pyrowave_encoder_create_info create{};
        create.device = c->device;
        create.width = int(output.width);
        create.height = int(output.height);
        /* READY_PYROWAVE_CHROMA=420: half-resolution chroma planes (half the samples to
         * encode, transfer and decode); default 444. The decoder reads the format from
         * the stream. */
        const char *chroma = getenv("READY_PYROWAVE_CHROMA");
        const bool half_chroma = c->chromaOverride ? c->chromaOverride == 420 : chroma && !strcmp(chroma, "420");
        create.chroma = half_chroma ? PYROWAVE_CHROMA_SUBSAMPLING_420 : PYROWAVE_CHROMA_SUBSAMPLING_444;
        pyrowave_encoder replacement = nullptr;
        const pyrowave_result created = c->api->createEncoder(&create, &replacement);
        if (created != PYROWAVE_SUCCESS) {
            fprintf(stderr, "READY_PYROWAVE encoder_create=%d %ux%u\n", (int)created, output.width, output.height);
            return false;
        }
        if (c->encoder) c->api->destroyEncoder(c->encoder);
        c->encoder = replacement;
        c->extent = output;
        c->encodedChroma = half_chroma ? 420 : 444;
        fprintf(stderr, "READY_PYROWAVE encoder %ux%u from %ux%u budget=%zu bytes/frame chroma=%s\n", output.width,
                output.height, extent.width, extent.height, budget_bytes, half_chroma ? "420" : "444");
    }
    pyrowave_scaled_encode_info scaling{};
    scaling.view.image = image;
    scaling.view.width = extent.width;
    scaling.view.height = extent.height;
    scaling.view.image_format = format;
    scaling.view.view_format = sampled;
    scaling.view.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    scaling.view.swizzle = VK_COMPONENT_SWIZZLE_IDENTITY;
    scaling.view.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    scaling.input_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    scaling.output_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    scaling.intermediate_plane_format = VK_FORMAT_R16_UNORM;
    scaling.ycbcr_chroma_midpoint = 0.5f;
    scaling.force_linear_filtering = true;
    scaling.skip_dither = true;
    scaling.ycbcr_range = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    const size_t budget = budget_bytes ? std::clamp<size_t>(budget_bytes, 64 * 1024, kMaximumPacketBytes / 2)
                                       : std::clamp<size_t>(size_t(output.width) * output.height / 4, 64 * 1024, 8 * 1024 * 1024);
    const pyrowave_rate_control rate{budget};
    c->api->setCommandBuffer(c->device, cmd);
    const pyrowave_result result = c->api->encode(c->encoder, nullptr, nullptr, &scaling, &rate);
    c->api->setCommandBuffer(c->device, VK_NULL_HANDLE);
    c->pending = result == PYROWAVE_SUCCESS;
    if (!c->pending) fprintf(stderr, "READY_PYROWAVE encode=%d\n", (int)result);
    return c->pending;
}

/* READY_PYROWAVE_STATS=<seconds>: every interval, PyroWave's own GPU timing of
 * its encoder stages (DWT, Quant, Analyze, Resolve, Packing; ms per encoded
 * frame) as READY_PYROWAVE_STATS lines, then reset. Its colour conversion and
 * the bitstream copy to host memory are not among them. Off unless set. */
static void reportStage(void *, const char *message)
{
    if (strncmp(message, "Memory Heap", 11)) fprintf(stderr, "READY_PYROWAVE_STATS %s\n", message);
}

static void maybeReportStats(ReadyPyroWave *c)
{
    if (!(c->reportSeconds > 0) || !c->api->reportStats) return;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!c->lastReport) c->lastReport = now;
    if (double(now - c->lastReport) < c->reportSeconds * 1e9) return;
    c->lastReport = now;
    c->api->reportStats(c->device, reportStage, nullptr, true);
}

static size_t finishPacket(ReadyPyroWave *c, ReadyPyroWavePacket &out)
{
    if (!c->pending) return 0;
    c->pending = false;
    maybeReportStats(c);

    // Rate control can grow the encoder buffers without recreating the
    // encoder. Always query this frame after its fence, even on a reused slot.
    const void *stream = nullptr, *meta = nullptr;
    size_t size = 0, metaSize = 0;
    if (c->api->mappedBitstream(c->encoder, &stream, &size, &meta, &metaSize) != PYROWAVE_SUCCESS ||
        !stream || !meta || !size || size > kMaximumPacketBytes - 8) return 0;

    if (c->direct) {
        void *slot = out.prepared.release();
        const size_t length = ReadyPyrowavePrepare(&slot, c->metal, c->extent.width, c->extent.height,
                                                   c->encodedChroma, stream, size, meta, metaSize);
        out.prepared.reset(slot);
        if (length != SIZE_MAX) return length;
        // A Metal allocation failure before decode is recoverable. Keep
        // corrupt metadata out of the reference packetizer.
        c->direct = false;
        fprintf(stderr, "READY_PYROWAVE prepared storage unavailable, using packets\n");
    }

    // A different Linux output slot can still contain an older prepared
    // frame when this encoder switched to packets due to memory pressure.
    out.prepared.reset();
    // Reference packet path for diagnosis. Grow lazily, never use a capacity
    // from a different job, and preserve the one-packet contract.
    const size_t needed = size + 8;
    if (out.capacity < needed) {
        auto replacement = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[needed]);
        if (!replacement) return 0;
        out.bytes = std::move(replacement);
        out.capacity = needed;
    }
    size_t count = 0;
    if (c->api->packetCount(c->encoder, out.capacity, &count) != PYROWAVE_SUCCESS || count != 1) return 0;
    pyrowave_packet packet{};
    if (c->api->packetize(c->encoder, &packet, out.capacity, &count, out.bytes.get(), out.capacity) !=
            PYROWAVE_SUCCESS || count != 1 || packet.offset != 0 || packet.size < 8 || packet.size > out.capacity)
        return 0;
    return packet.size;
}

size_t ready_pyrowave_packetize(ReadyPyroWave *c)
{
    return c ? finishPacket(c, c->packet) : 0;
}

void *ready_pyrowave_decode(ReadyPyroWave *c, size_t packet_bytes, void *drawable, double at)
{
    return c && packet_bytes ? c->packet.decode(c->decoder, packet_bytes, drawable, at) : nullptr;
}

void ready_pyrowave_destroy(ReadyPyroWave *c)
{
    if (!c) return;
    if (c->encoder) c->api->destroyEncoder(c->encoder);
    if (c->device) c->api->destroyDevice(c->device);
    if (c->decoder) ReadyPyrowaveDecoderDestroy(c->decoder);
    delete c;
}

#include "ReadyGPUFrameClock.inc"
#include "ReadyLinuxStream.inc"
