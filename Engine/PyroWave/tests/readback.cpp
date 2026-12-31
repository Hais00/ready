// SPDX-License-Identifier: MIT
// Offline Vulkan test. Load the Lavapipe ICD directly, never the default loader.
#include <vulkan/vulkan.h>
#include "pyrowave.h"
#include "pyrowave_bitstream.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <vector>

#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
#define VK(name) reinterpret_cast<PFN_vk##name>(driver(instance, "vk" #name))

static PFN_vkGetInstanceProcAddr driver;
static PFN_vkGetDeviceProcAddr resolve;
static PFN_vkCmdCopyBuffer copyBuffer;
static std::vector<VkDeviceSize> copies;
static PFN_vkCreateBuffer createBuffer;
static VkDeviceSize scratchBytes;
static unsigned scratchRequests;
static bool failScratch;

static VKAPI_ATTR VkResult VKAPI_CALL trackBuffer(VkDevice device, const VkBufferCreateInfo *info,
                                                  const VkAllocationCallbacks *callbacks, VkBuffer *buffer)
{
    if (scratchBytes && info->size == scratchBytes) {
        ++scratchRequests;
        if (failScratch) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return createBuffer(device, info, callbacks, buffer);
}

static VKAPI_ATTR void VKAPI_CALL trackCopy(VkCommandBuffer cmd, VkBuffer src, VkBuffer dst,
                                             uint32_t count, const VkBufferCopy *regions)
{
    for (uint32_t i = 0; i < count; ++i) copies.push_back(regions[i].size);
    copyBuffer(cmd, src, dst, count, regions);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL deviceProc(VkDevice device, const char *name)
{
    if (!std::strcmp(name, "vkCreateBuffer")) return reinterpret_cast<PFN_vkVoidFunction>(&trackBuffer);
    if (!std::strcmp(name, "vkCmdCopyBuffer")) return reinterpret_cast<PFN_vkVoidFunction>(&trackCopy);
    return resolve(device, name);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL instanceProc(VkInstance instance, const char *name)
{
    if (!std::strcmp(name, "vkGetInstanceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(&instanceProc);
    if (!std::strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(&deviceProc);
    if (!std::strcmp(name, "vkCreateBuffer")) return reinterpret_cast<PFN_vkVoidFunction>(&trackBuffer);
    if (!std::strcmp(name, "vkCmdCopyBuffer")) return reinterpret_cast<PFN_vkVoidFunction>(&trackCopy);
    return driver(instance, name);
}

static void exercise(pyrowave_device, bool, int, int);
static const char *directory;

static void dump(const std::string &name, const void *data, size_t length)
{
    FILE *f = std::fopen((std::string(directory) + "/" + name).c_str(), "wbx");
    REQUIRE(f != nullptr);
    REQUIRE(std::fwrite(data, 1, length, f) == length);
    REQUIRE(std::fclose(f) == 0);
}

int main(int argc, char **argv)
{
    REQUIRE(argc == 2 || argc == 3);
    if (argc == 3) directory = argv[2];
    void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) { std::fprintf(stderr, "%s\n", dlerror()); return 1; }
    driver = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vk_icdGetInstanceProcAddr"));
    auto negotiate = reinterpret_cast<VkResult (*)(uint32_t *)>(dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion"));
    uint32_t version = 5;
    REQUIRE(driver && negotiate && negotiate(&version) == VK_SUCCESS && version >= 5);
    VkInstance instance{};
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.pApplicationInfo = &app;
    REQUIRE(VK(CreateInstance)(&ci, nullptr, &instance) == VK_SUCCESS);
    uint32_t count = 1;
    VkPhysicalDevice physical{};
    REQUIRE(VK(EnumeratePhysicalDevices)(instance, &count, &physical) == VK_SUCCESS && count == 1);
    VkPhysicalDeviceVulkan11Properties subgroup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES};
    VkPhysicalDeviceDriverProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, &subgroup};
    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
    VK(GetPhysicalDeviceProperties2)(physical, &props);
    REQUIRE(props.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && id.driverID == VK_DRIVER_ID_MESA_LLVMPIPE);
    std::fprintf(stderr, "CPU %s subgroup=%u ops=0x%x\n", props.properties.deviceName, subgroup.subgroupSize,
                 subgroup.subgroupSupportedOperations);
    REQUIRE(subgroup.subgroupSize == 16 && (subgroup.subgroupSupportedOperations & VK_SUBGROUP_FEATURE_CLUSTERED_BIT));
    VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13};
    VkPhysicalDeviceVulkan11Features v11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &v12};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v11};
    VK(GetPhysicalDeviceFeatures2)(physical, &features);
    REQUIRE(features.features.shaderInt16 && v11.storageBuffer16BitAccess && v12.storageBuffer8BitAccess &&
            v12.timelineSemaphore && v13.subgroupSizeControl && v13.computeFullSubgroups && v13.synchronization2);
    const float priority = 1;
    VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &priority};
    VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features};
    deviceInfo.queueCreateInfoCount = 1;
    deviceInfo.pQueueCreateInfos = &queueInfo;
    VkDevice device{};
    REQUIRE(VK(CreateDevice)(physical, &deviceInfo, nullptr, &device) == VK_SUCCESS);
    resolve = VK(GetDeviceProcAddr);
    createBuffer = reinterpret_cast<PFN_vkCreateBuffer>(resolve(device, "vkCreateBuffer"));
    copyBuffer = reinterpret_cast<PFN_vkCmdCopyBuffer>(resolve(device, "vkCmdCopyBuffer"));
    pyrowave_device_create_queue_info queue{};
    reinterpret_cast<PFN_vkGetDeviceQueue>(resolve(device, "vkGetDeviceQueue"))(device, 0, 0, &queue.queue);
    REQUIRE(queue.queue && createBuffer && copyBuffer);
    pyrowave_device_create_info setup{&instanceProc, instance, physical, device, &ci, &deviceInfo, &queue, 1};
    pyrowave_device codec{};
    REQUIRE(pyrowave_create_device(&setup, &codec) == PYROWAVE_SUCCESS);
    for (bool half : {false, true}) exercise(codec, half, 324, 184);
    const bool uhd = directory && std::getenv("READY_TEST_4K");
    if (directory) {
        for (bool half : {false, true}) exercise(codec, half, 1920, 1080);
        for (bool half : {false, true}) exercise(codec, half, 2560, 1440);
        if (uhd)
            for (bool half : {false, true}) exercise(codec, half, 3840, 2160);
    }
    pyrowave_device_destroy(codec);
    reinterpret_cast<PFN_vkDestroyDevice>(resolve(device, "vkDestroyDevice"))(device, nullptr);
    VK(DestroyInstance)(instance, nullptr);
    std::fprintf(stderr, "PASS PyroWave readback, %d frames\n", uhd ? 40 : directory ? 30 : 10);
    return 0;
}

// Magnitude bytes are followed by one packed sign bit per nonzero value.
// A truncated quantization buffer can still produce believable block headers
// and lengths. Check the payload against those lengths independently.
static void checkBlock(const uint8_t *block, size_t length)
{
    REQUIRE(length >= 8);
    const unsigned groups = __builtin_popcount(block[0]) + __builtin_popcount(block[1]);
    size_t cursor = 8 + 3 * groups, signs = 0;
    REQUIRE(cursor <= length);
    for (unsigned i = 0; i < groups; ++i) {
        const unsigned control = block[8 + 2 * i] | (unsigned(block[9 + 2 * i]) << 8);
        const unsigned extra = block[8 + 2 * groups + i] & 15;
        for (unsigned shift = 0; shift < 16; shift += 2) {
            const unsigned planes = extra + ((control >> shift) & 3);
            REQUIRE(planes <= 14 && cursor + planes <= length);
            unsigned significant = 0;
            for (unsigned p = 0; p < planes; ++p) significant |= block[cursor++];
            signs += __builtin_popcount(significant);
        }
    }
    REQUIRE((cursor + (signs + 7) / 8 + 3) / 4 == length / 4);
}

static void exercise(pyrowave_device device, bool half, int width, int height)
{
    PyroWave::BlockLayout layout;
    REQUIRE(layout.init(width, height, half ? PyroWave::ChromaSubsampling::Chroma420
                                          : PyroWave::ChromaSubsampling::Chroma444));
    pyrowave_encoder_create_info create{};
    create.device = device;
    create.width = width;
    create.height = height;
    create.chroma = half ? PYROWAVE_CHROMA_SUBSAMPLING_420 : PYROWAVE_CHROMA_SUBSAMPLING_444;
    pyrowave_encoder encoder{};
    // Independent Metal layout, including partial tiles and all five levels.
    // The full-resolution 4:4:4 stress frame requires more than 2 bytes/pixel
    // of scratch before rate control, even at the smallest packet budget.
    scratchBytes = 8 + VkDeviceSize(layout.block_count_8x8) * 8 * 15;
    scratchRequests = 0;
    if (width == 324) {
        failScratch = true;
        REQUIRE(pyrowave_encoder_create(&create, &encoder) != PYROWAVE_SUCCESS && !encoder);
        REQUIRE(scratchRequests == 1);
        failScratch = false;
        scratchRequests = 0;
    }
    REQUIRE(pyrowave_encoder_create(&create, &encoder) == PYROWAVE_SUCCESS && scratchRequests == 1);
    std::fprintf(stderr, "%dx%d %u scratch=%llu\n", width, height, half ? 420u : 444u,
                 static_cast<unsigned long long>(scratchBytes));
    scratchBytes = 0;
    pyrowave_cpu_buffer input{};
    input.width = width;
    input.height = height;
    input.format = half ? PYROWAVE_CPU_BUFFER_FORMAT_YUV420P : PYROWAVE_CPU_BUFFER_FORMAT_YUV444P;
    std::vector<uint8_t> planes[3];
    uint32_t x = 777;
    for (int i = 0; i < 3; ++i) {
        const int subsample = half && i ? 2 : 1;
        planes[i].resize((width / subsample) * (height / subsample));
        for (auto &value : planes[i]) value = (x = x * 1664525u + 1013904223u) >> 24;
        input.data[i] = planes[i].data();
        input.row_stride_in_bytes[i] = width / subsample;
        input.plane_size_in_bytes[i] = planes[i].size();
    }
    // Also cover a live 225, 500, 2000, 8000, 225 Mbps change at 60 Hz.
    const std::vector<size_t> small{65536, 8388608, 65539, 120005, 65536};
    const std::vector<size_t> large{468750, 1041666, 4166666, 8388608, 468750};
    int frame = 0;
    for (size_t budget : width == 324 ? small : large) {
        pyrowave_rate_control control{budget};
        copies.clear();
        REQUIRE(pyrowave_encoder_encode_cpu(encoder, &input, &control) == PYROWAVE_SUCCESS);
        const void *raw = nullptr, *meta = nullptr;
        size_t bytes = 0, metaBytes = 0;
        REQUIRE(pyrowave_encoder_get_mapped_raw_bitstream(encoder, &raw, &bytes, &meta, &metaBytes) == PYROWAVE_SUCCESS);
        std::fprintf(stderr, "%dx%d %u target=%zu raw=%zu meta=%zu copies=", width, height,
                     half ? 420u : 444u, budget, bytes, metaBytes);
        for (auto n : copies) std::fprintf(stderr, " %llu", static_cast<unsigned long long>(n));
        std::fputc('\n', stderr);
        REQUIRE(raw && meta && metaBytes == size_t(layout.block_count_32x32) * 8);
        REQUIRE(bytes == (budget & ~size_t(3)) + metaBytes);
        REQUIRE(copies.size() >= 2 && copies[copies.size() - 2] == metaBytes && copies.back() == bytes);
        size_t count = 0;
        REQUIRE(pyrowave_encoder_compute_num_packets(encoder, bytes + 8, &count) == PYROWAVE_SUCCESS && count == 1);
        std::vector<uint8_t> packed(bytes + 8);
        pyrowave_packet packet{};
        REQUIRE(pyrowave_encoder_packetize(encoder, &packet, packed.size(), &count, packed.data(),
                                           packed.size()) == PYROWAVE_SUCCESS);
        REQUIRE(count == 1 && packet.offset == 0 && packet.size >= 8 && packet.size <= packed.size());
        std::fprintf(stderr, "packet=%zu\n", packet.size);
        PyroWave::BitstreamParser parser;
        parser.init(&layout);
        REQUIRE(parser.push_packet(packed.data(), packet.size) && parser.decode_is_ready(false));
        // GPU packing allocates complete blocks in arbitrary order. Their
        // union must be a dense prefix that maps to the same Metal layout.
        std::vector<uint8_t> touched((packet.size - 8) / 4);
        size_t packedOffset = 8;
        auto metadata = static_cast<const uint32_t *>(meta);
        const auto *stream = static_cast<const uint8_t *>(raw);
        for (size_t i = 0; i < metaBytes / 8; ++i) {
            const size_t start = size_t(metadata[2 * i]) * 4;
            const size_t length = size_t(metadata[2 * i + 1]) * 4;
            if (!length) {
                REQUIRE(parser.dequant_offsets()[i] == UINT32_MAX);
                continue;
            }
            REQUIRE(start + length <= packet.size - 8 && packedOffset + length <= packet.size);
            REQUIRE(parser.dequant_offsets()[i] == (packedOffset - 8) / 4);
            for (size_t w = start / 4; w != (start + length) / 4; ++w) REQUIRE(!touched[w]++);
            checkBlock(stream + start, length);
            REQUIRE(!std::memcmp(stream + start, packed.data() + packedOffset, length));
            packedOffset += length;
        }
        REQUIRE(packedOffset == packet.size && std::find(touched.begin(), touched.end(), 0) == touched.end());
        if (directory) {
            const std::string name = std::to_string(width) + "x" + std::to_string(height) + "-" +
                                     (half ? "420-" : "444-") + std::to_string(frame++) + "-" +
                                     std::to_string(budget);
            dump(name + ".packet", packed.data(), packet.size);
            dump(name + ".raw", raw, packet.size - 8);
            dump(name + ".meta", meta, metaBytes);
        }
    }
    pyrowave_encoder_destroy(encoder);
}
