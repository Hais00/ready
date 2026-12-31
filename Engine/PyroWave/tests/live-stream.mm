// SPDX-License-Identifier: GPL-3.0-only
// Load a CPU Vulkan implementation directly. No card service or Qt session.
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include "ReadyVulkanPresent.h"
#include "ReadyLinuxStream.h"
#include <cstring>
#include "ReadyTelemetry.h"
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <cassert>
#include <cstdint>
#include <vector>
#include <unistd.h>
#ifdef NDEBUG
#error Enable assertions
#endif
#define REQUIRE(x)                                                                                                     \
    do {                                                                                                               \
        if (!(x)) {                                                                                                    \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                                       \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (0)
#define VK(name) reinterpret_cast<PFN_vk##name>(driver(instance, "vk" #name))
#define CALL(name) reinterpret_cast<PFN_vk##name>(resolve(device, "vk" #name))

static PFN_vkGetDeviceProcAddr deviceFunctions;
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL nativeProc(VkDevice device, const char *name)
{
    return deviceFunctions(device, name);
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        REQUIRE((argc == 4 || (argc == 5 && !strcmp(argv[4], "darwin"))) && ready_telemetry_create(argv[3]));
        const bool darwin = argc == 5;
        setenv(READY_TELEMETRY_ENVIRONMENT, argv[3], 1);
        setenv("READY_VULKAN_PRESENT", "pyrowave", 1);
        auto *reader = ready_telemetry_reader_open(argv[3]);
        void *present = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
        if (!present) {
            fprintf(stderr, "%s\n", dlerror());
            return 1;
        }
        auto getStream =
            reinterpret_cast<decltype(&ready_linux_stream_api_v1)>(dlsym(present, "ready_linux_stream_api_v1"));
        auto getStats =
            reinterpret_cast<decltype(&ready_linux_stats_api_v1)>(dlsym(present, "ready_linux_stats_api_v1"));
        REQUIRE(reader && getStream && getStats);
        const auto *api = getStream();
        const auto switchMode =
            reinterpret_cast<decltype(&ready_linux_stream_mode_v1)>(dlsym(present, "ready_linux_stream_mode_v1"));
        REQUIRE(switchMode);
        const VkPresentModeKHR modes[]{VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_MAILBOX_KHR,
                                       VK_PRESENT_MODE_IMMEDIATE_KHR};
        const auto *stats = getStats();
        void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        if (!lib) {
            std::fprintf(stderr, "%s\n", dlerror());
            return 1;
        }
        auto driver = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vk_icdGetInstanceProcAddr"));
        auto negotiate =
            reinterpret_cast<VkResult (*)(uint32_t *)>(dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion"));
        uint32_t version = 5;
        REQUIRE(driver && negotiate && negotiate(&version) == VK_SUCCESS && version >= 5);
        auto original = driver;
        ReadyVulkanPresentFunctions front{};
        if (darwin) {
            auto setup = reinterpret_cast<decltype(&ready_vulkan_present_install)>(
                dlsym(present, "ready_vulkan_present_install"));
            REQUIRE(setup && setup(driver, nativeProc, &front) == VK_SUCCESS);
            driver = front.get_instance_proc_addr;
        }
        VkInstance instance{};
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ci.pApplicationInfo = &app;
        const char *extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_METAL_SURFACE_EXTENSION_NAME};
        if (darwin) {
            ci.enabledExtensionCount = 2;
            ci.ppEnabledExtensionNames = extensions;
        }
        REQUIRE(VK(CreateInstance)(&ci, nullptr, &instance) == VK_SUCCESS);
        deviceFunctions = reinterpret_cast<PFN_vkGetDeviceProcAddr>(original(instance, "vkGetDeviceProcAddr"));
        REQUIRE(deviceFunctions);
        uint32_t count = 1;
        VkPhysicalDevice physical{};
        REQUIRE(VK(EnumeratePhysicalDevices)(instance, &count, &physical) == VK_SUCCESS && count == 1);
        VkPhysicalDeviceVulkan11Properties subgroup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES};
        VkPhysicalDeviceDriverProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, &subgroup};
        VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
        VK(GetPhysicalDeviceProperties2)(physical, &props);
        REQUIRE(props.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU &&
                id.driverID == VK_DRIVER_ID_MESA_LLVMPIPE);
        std::fprintf(stderr, "CPU %s subgroup=%u ops=0x%x\n", props.properties.deviceName, subgroup.subgroupSize,
                     subgroup.subgroupSupportedOperations);
        REQUIRE(subgroup.subgroupSize == 16 &&
                (subgroup.subgroupSupportedOperations & VK_SUBGROUP_FEATURE_CLUSTERED_BIT));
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
        auto prepared = darwin ? nullptr : api->prepare(&deviceInfo, physical, driver, instance);
        const char *swapchain = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
        if (darwin) {
            deviceInfo.enabledExtensionCount = 1;
            deviceInfo.ppEnabledExtensionNames = &swapchain;
        } else
            REQUIRE(prepared);
        REQUIRE(VK(CreateDevice)(physical, &deviceInfo, nullptr, &device) == VK_SUCCESS);
        if (prepared) api->restore(prepared, &deviceInfo);
        auto resolve = darwin ? front.get_device_proc_addr : deviceFunctions;
        ReadyPyroWaveNative native{};
        native.gipa = driver;
        native.instance = instance;
        native.physical = physical;
        native.device = device;
        native.features = prepared;
        CALL(GetDeviceQueue)(device, 0, 0, &native.queue);
        REQUIRE(native.queue);
        auto *layer = [CAMetalLayer layer];
        layer.device = MTLCreateSystemDefaultDevice();
        layer.framebufferOnly = NO;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.allowsNextDrawableTimeout = YES;
        const char *dimension = getenv("READY_TEST_STREAM_WIDTH");
        const unsigned w = dimension ? (unsigned)atoi(dimension) : 640;
        REQUIRE(w == 640 || w == 1280 || w == 1920 || w == 2560 || w == 3840);
        const unsigned h = w * 9 / 16;
        layer.drawableSize = CGSizeMake(w, h);
        void *session = nullptr, *title = nullptr;
        VkSurfaceKHR surface{};
        VkSwapchainKHR chain{};
        uint32_t imageCount = 8;
        VkImage targets[8]{};
        VkFence available{};
        if (darwin) {
            layer.bounds = CGRectMake(0, 0, w, h);
            VkMetalSurfaceCreateInfoEXT si{VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT, nullptr, 0, layer};
            REQUIRE(VK(CreateMetalSurfaceEXT)(instance, &si, nullptr, &surface) == VK_SUCCESS);
            VkSwapchainCreateInfoKHR ciSwap{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
            VkSwapchainPresentModesCreateInfoKHR selectable{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_KHR};
            selectable.presentModeCount = 3;
            selectable.pPresentModes = modes;
            ciSwap.pNext = &selectable;
            ciSwap.surface = surface;
            ciSwap.minImageCount = 3;
            ciSwap.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
            ciSwap.imageExtent = {w, h};
            ciSwap.imageArrayLayers = 1;
            ciSwap.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            ciSwap.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
            ciSwap.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
            ciSwap.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
            ciSwap.clipped = VK_TRUE;
            ready_telemetry_set_stream_policy(reader, 50, 420);
            REQUIRE(CALL(CreateSwapchainKHR)(device, &ciSwap, nullptr, &chain) == VK_SUCCESS);
            REQUIRE(CALL(GetSwapchainImagesKHR)(device, chain, &imageCount, targets) == VK_SUCCESS);
            VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            REQUIRE(CALL(CreateFence)(device, &fence, nullptr, &available) == VK_SUCCESS);
        } else {
            session = api->create(&native, (__bridge void *)layer, 60, true);
            REQUIRE(session);
            title = stats->begin(session, argv[3], 60000);
            REQUIRE(title);
        }

        // One immutable, detailed source for every rate. It is rendered only
        // once to keep changes of content out of the comparison.
        VkImageCreateInfo ciImage{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ciImage.imageType = VK_IMAGE_TYPE_2D;
        ciImage.extent = {w, h, 1};
        ciImage.mipLevels = ciImage.arrayLayers = 1;
        ciImage.samples = VK_SAMPLE_COUNT_1_BIT;
        ciImage.format = VK_FORMAT_B8G8R8A8_UNORM;
        ciImage.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        VkImage image{};
        REQUIRE(CALL(CreateImage)(device, &ciImage, nullptr, &image) == VK_SUCCESS);
        VkMemoryRequirements needs{};
        CALL(GetImageMemoryRequirements)(device, image, &needs);
        VkMemoryAllocateInfo mem{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mem.memoryTypeIndex = __builtin_ctz(needs.memoryTypeBits);
        mem.allocationSize = needs.size;
        VkDeviceMemory storage{};
        REQUIRE(CALL(AllocateMemory)(device, &mem, nullptr, &storage) == VK_SUCCESS);
        REQUIRE(CALL(BindImageMemory)(device, image, storage, 0) == VK_SUCCESS);
        VkBufferCreateInfo src{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        src.size = w * h * 4;
        src.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        VkBuffer buffer{};
        REQUIRE(CALL(CreateBuffer)(device, &src, nullptr, &buffer) == VK_SUCCESS);
        CALL(GetBufferMemoryRequirements)(device, buffer, &needs);
        VkPhysicalDeviceMemoryProperties memory{};
        VK(GetPhysicalDeviceMemoryProperties)(physical, &memory);
        mem.memoryTypeIndex = 0;
        for (; mem.memoryTypeIndex < memory.memoryTypeCount; ++mem.memoryTypeIndex) {
            const auto mask = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
            if ((needs.memoryTypeBits & (1u << mem.memoryTypeIndex)) &&
                (memory.memoryTypes[mem.memoryTypeIndex].propertyFlags & mask) == mask)
                break;
        }
        REQUIRE(mem.memoryTypeIndex < memory.memoryTypeCount);
        mem.allocationSize = needs.size;
        VkDeviceMemory upload{};
        REQUIRE(CALL(AllocateMemory)(device, &mem, nullptr, &upload) == VK_SUCCESS);
        REQUIRE(CALL(BindBufferMemory)(device, buffer, upload, 0) == VK_SUCCESS);
        void *pixels = nullptr;
        REQUIRE(CALL(MapMemory)(device, upload, 0, src.size, 0, &pixels) == VK_SUCCESS);
        uint32_t seed = 937;
        for (unsigned i = 0; i < w * h; ++i)
            ((uint32_t *)pixels)[i] = (seed = seed * 1664525u + 1013904223u) | 0xff000000u;
        CALL(UnmapMemory)(device, upload);
        VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        VkCommandPool pool{};
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        REQUIRE(CALL(CreateCommandPool)(device, &poolInfo, nullptr, &pool) == VK_SUCCESS);
        VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        alloc.commandPool = pool;
        alloc.commandBufferCount = 1;
        VkCommandBuffer cmd{};
        REQUIRE(CALL(AllocateCommandBuffers)(device, &alloc, &cmd) == VK_SUCCESS);
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        REQUIRE(CALL(BeginCommandBuffer)(cmd, &begin) == VK_SUCCESS);
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        CALL(CmdPipelineBarrier)(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &barrier);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = ciImage.extent;
        CALL(CmdCopyBufferToImage)(cmd, buffer, image, barrier.newLayout, 1, &copy);
        barrier.oldLayout = barrier.newLayout;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.srcAccessMask = barrier.dstAccessMask;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        CALL(CmdPipelineBarrier)(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &barrier);
        REQUIRE(CALL(EndCommandBuffer)(cmd) == VK_SUCCESS);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        REQUIRE(CALL(QueueSubmit)(native.queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
        REQUIRE(CALL(QueueWaitIdle)(native.queue) == VK_SUCCESS);

        // A sync presenter used to truncate the wait list to its 16 inline
        // stages. Reuse 17 binary semaphores only after the previous consume.
        VkSemaphore done[17]{};
        if (darwin) {
            VkSemaphoreCreateInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            for (auto &semaphore : done)
                REQUIRE(CALL(CreateSemaphore)(device, &signal, nullptr, &semaphore) == VK_SUCCESS);
            submit.signalSemaphoreCount = 17;
            submit.pSignalSemaphores = done;
        }
        unsigned tests = 0;
        for (unsigned chroma : {420, 444, 420}) {
            for (auto rate : {50, 225, 500, 900, 4000, 8000, 225, 50}) {
                @autoreleasepool {
                    const VkPresentModeKHR mode = modes[(tests / 2) % 3];
                    VkResult result;
                    if (darwin) {
                        ready_telemetry_set_stream_policy(reader, rate, chroma);
                        uint32_t i = 0;
                        REQUIRE(CALL(AcquireNextImageKHR)(device, chain, 3000000000, nullptr, available, &i) ==
                                VK_SUCCESS);
                        REQUIRE(i < imageCount);
                        REQUIRE(CALL(WaitForFences)(device, 1, &available, VK_TRUE, 3000000000) == VK_SUCCESS);
                        REQUIRE(CALL(ResetFences)(device, 1, &available) == VK_SUCCESS);
                        REQUIRE(CALL(ResetCommandBuffer)(cmd, 0) == VK_SUCCESS);
                        REQUIRE(CALL(BeginCommandBuffer)(cmd, &begin) == VK_SUCCESS);
                        barrier.image = targets[i];
                        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                        barrier.srcAccessMask = 0;
                        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                        CALL(CmdPipelineBarrier)(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                 0, 0, nullptr, 0, nullptr, 1, &barrier);
                        CALL(CmdCopyBufferToImage)(cmd, buffer, targets[i], barrier.newLayout, 1, &copy);
                        barrier.oldLayout = barrier.newLayout;
                        barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
                        barrier.srcAccessMask = barrier.dstAccessMask;
                        barrier.dstAccessMask = 0;
                        CALL(CmdPipelineBarrier)(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                 VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                                 &barrier);
                        REQUIRE(CALL(EndCommandBuffer)(cmd) == VK_SUCCESS);
                        REQUIRE(CALL(QueueSubmit)(native.queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
                        REQUIRE(CALL(QueueWaitIdle)(native.queue) == VK_SUCCESS);
                        VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
                        VkSwapchainPresentModeInfoKHR selection{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_KHR};
                        selection.swapchainCount = 1;
                        selection.pPresentModes = &mode;
                        info.pNext = &selection;
                        info.waitSemaphoreCount = submit.signalSemaphoreCount;
                        info.pWaitSemaphores = done;
                        info.swapchainCount = 1;
                        info.pSwapchains = &chain;
                        info.pImageIndices = &i;
                        result = CALL(QueuePresentKHR)(native.queue, &info);
                        REQUIRE(CALL(DeviceWaitIdle)(device) == VK_SUCCESS);
                    } else {
                        switchMode(session, mode);
                        api->configure(session, rate, chroma);
                        stats->accepted(title, {w, h});
                        result = api->present(session, image, ciImage.format, {w, h});
                    }
                    fprintf(stderr, "frame=%u %u %d status=%d\n", ++tests, chroma, rate, int(result));
                    REQUIRE(result == VK_SUCCESS);
                    ReadyTelemetryStreamInfo t{};
                    REQUIRE(ready_telemetry_read_stream_info(reader, &t));
                    REQUIRE(t.transport == READY_STREAM_PYROWAVE && t.target_mbps == rate && t.chroma == chroma);
                }
            }
        }
        if (darwin) {
            for (auto semaphore : done)
                CALL(DestroySemaphore)(device, semaphore, nullptr);
            CALL(DestroyFence)(device, available, nullptr);
            CALL(DestroySwapchainKHR)(device, chain, nullptr);
            VK(DestroySurfaceKHR)(instance, surface, nullptr);
            ReadyVulkanPresentStatistics counts{};
            auto report = reinterpret_cast<decltype(&ready_vulkan_present_statistics)>(
                dlsym(present, "ready_vulkan_present_statistics"));
            REQUIRE(report);
            report(&counts);
            REQUIRE(counts.presented == tests && counts.pyrowave_frames == tests && counts.pyrowave_bytes > 0);
        } else {
            REQUIRE(api->present(session, VK_NULL_HANDLE, ciImage.format, {w, h}) == VK_SUCCESS);
            stats->end(title);
            api->destroy(session);
            api->release(prepared);
        }
        CALL(DestroyCommandPool)(device, pool, nullptr);
        CALL(DestroyBuffer)(device, buffer, nullptr);
        CALL(FreeMemory)(device, upload, nullptr);
        CALL(DestroyImage)(device, image, nullptr);
        CALL(FreeMemory)(device, storage, nullptr);
        CALL(DestroyDevice)(device, nullptr);
        VK(DestroyInstance)(instance, nullptr);
        ready_telemetry_reader_close(reader);
        printf("PASS %s live %u\n", darwin ? "Darwin" : "Linux", tests);
        return 0;
    }
}
