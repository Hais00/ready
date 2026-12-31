// SPDX-License-Identifier: GPL-3.0-only
// Wine's Vulkan layer as a client of the card's owner, offline: the surfaces,
// swapchains and counters that a Windows game on ARM64 gets. See port_cpu.hpp.
#import <QuartzCore/CAMetalLayer.h>
#include "port_cpu.hpp"
#include "../ReadyVulkanPresent.h"
#include "ReadyTelemetry.h"
#include <unistd.h>

extern "C" __attribute__((visibility("default"))) int ready_scanout_port_v1(ReadyScanoutPort *port) { return TestPort::get(port); }

static PFN_vkGetInstanceProcAddr driverInstance;
static PFN_vkGetDeviceProcAddr driverDevice;
static void unused(void) {}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL driver(VkDevice device, const char *name)
{
    // The layer answers present waits itself, where the driver has the extension.
    if (!std::strcmp(name, "vkWaitForPresentKHR")) return unused;
    return driverDevice(device, name);
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL driverFunction(VkInstance instance, const char *name)
{
    if (!std::strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(driver);
    return driverInstance(instance, name);
}

int main(int argc, char **argv)
try {
    @autoreleasepool {
    ensure(argc == 2, "usage: port-layer FOLDER");
    setvbuf(stdout, nullptr, _IOLBF, 0);
    const std::string telemetry = std::string(argv[1]) + "/telemetry.bin";
    ensure(ready_telemetry_create(telemetry.c_str()), "telemetry");
    setenv(READY_TELEMETRY_ENVIRONMENT, telemetry.c_str(), 1);
    setenv("READY_SHARED_OWNER", "/owner", 1);
    setenv("READY_VULKAN_PRESENT", "display", 1);
    constexpr uint32_t W = 640, H = 360;
    Panel monitor(W, H, 120000);
    RKScanout *broker = brokerFor(monitor);
    const ReadyScanoutOutputs offer{{W, H, 120000}, 4, 1, {{W, H, 120000}, {W, H, 60000}, {320, 240, 60000}, {480, 270, 60000}}, "DP-1", {"DP-1"}, {}};
    rk_scanout_describe(broker, &offer);
    rk_scanout_output(broker, &monitor.output, 120000);
    Lease library(broker, RK_SCANOUT_LIBRARY);
    library.fill(0xff0000ff);
    auto *port = new TestPort(broker); // for the life of the process, like the layer's

    void *icd = dlopen(std::getenv("READY_TEST_ICD"), RTLD_NOW | RTLD_LOCAL);
    ensure(icd, "READY_TEST_ICD");
    uint32_t version = 5;
    good(reinterpret_cast<VkResult (*)(uint32_t *)>(dlsym(icd, "vk_icdNegotiateLoaderICDInterfaceVersion"))(&version), "driver interface");
    driverInstance = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(icd, "vk_icdGetInstanceProcAddr"));
    ReadyVulkanPresentFunctions layer;
    good(ready_vulkan_present_install(driverFunction, driver, &layer), "layer");

    ReadyScanoutMode mode;
    ReadyScanoutOutputs outputs;
    ensure(!ready_vulkan_present_monitor(1000, &mode, &outputs) && mode.width == W && mode.refresh_millihz == 120000 &&
           outputs.mode_count == 4 && !std::strcmp(outputs.connector, "DP-1"), "monitor facts");
    char screen[1024];
    ready_port_screen(&mode, &outputs, screen, sizeof(screen));
    std::printf("LAYER READY_WINE_SCREEN=%s\n", screen);
    ensure(!std::strcmp(screen, "640x360@120;640x360,320x240,480x270"), "READY_WINE_SCREEN");

    const char *names[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_METAL_SURFACE_EXTENSION_NAME};
    const VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "game", 1, nullptr, 1, VK_API_VERSION_1_3};
    const VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 2, names};
    VkInstance instance;
    good(reinterpret_cast<PFN_vkCreateInstance>(layer.get_instance_proc_addr(nullptr, "vkCreateInstance"))(&instanceInfo, nullptr, &instance), "instance");
    driverDevice = reinterpret_cast<PFN_vkGetDeviceProcAddr>(driverInstance(instance, "vkGetDeviceProcAddr"));
#define I(name) reinterpret_cast<PFN_##name>(layer.get_instance_proc_addr(instance, #name))
    VkPhysicalDevice physical;
    uint32_t count = 1;
    (void)I(vkEnumeratePhysicalDevices)(instance, &count, &physical);
    CAMetalLayer *metal = [CAMetalLayer layer];
    metal.bounds = CGRectMake(0, 0, W, H);
    const VkMetalSurfaceCreateInfoEXT surfaceInfo{VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT, nullptr, 0, metal};
    VkSurfaceKHR surface;
    good(I(vkCreateMetalSurfaceEXT)(instance, &surfaceInfo, nullptr, &surface), "surface");
    VkSurfaceCapabilitiesKHR caps;
    good(I(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(physical, surface, &caps), "capabilities");
    ensure(caps.currentExtent.width == W && caps.currentExtent.height == H && caps.minImageCount == 2 && caps.maxImageCount == READY_SCANOUT_BUFFERS, "capabilities of the monitor");
    VkPresentModeKHR modes[8];
    count = 8;
    good(I(vkGetPhysicalDeviceSurfacePresentModesKHR)(physical, surface, &count, modes), "modes");
    ensure(count == 3, "FIFO, IMMEDIATE and MAILBOX");

    const float priority = 1;
    const VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &priority};
    const char *swapchainName = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    const VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &queueInfo, 0, nullptr, 1, &swapchainName, nullptr};
    VkDevice device;
    good(I(vkCreateDevice)(physical, &deviceInfo, nullptr, &device), "device");
#define D(name) reinterpret_cast<PFN_##name>(layer.get_device_proc_addr(device, #name))
    VkQueue queue;
    D(vkGetDeviceQueue)(device, 0, 0, &queue);
    const VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    VkCommandPool pool;
    good(D(vkCreateCommandPool)(device, &poolInfo, nullptr, &pool), "pool");
    VkCommandBuffer commands[8];
    const VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 8};
    good(D(vkAllocateCommandBuffers)(device, &allocate, commands), "commands");
    VkSemaphore available[8], drawn[8];
    VkFence fences[8], freed[8];
    for (unsigned i = 0; i < 8; ++i) {
        const VkSemaphoreCreateInfo s{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        const VkFenceCreateInfo f{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        good(D(vkCreateSemaphore)(device, &s, nullptr, &available[i]), "semaphore");
        good(D(vkCreateSemaphore)(device, &s, nullptr, &drawn[i]), "semaphore");
        good(D(vkCreateFence)(device, &f, nullptr, &fences[i]), "fence");
        good(D(vkCreateFence)(device, &f, nullptr, &freed[i]), "fence");
    }

    uint64_t presents = 0;
    // One swapchain: `frames` clears of known colors, with ids, waits and fences.
    const auto play = [&](VkExtent2D extent, VkFormat format, VkPresentModeKHR presentMode, unsigned frames, VkSwapchainKHR old, bool direct) {
        VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        info.surface = surface;
        info.minImageCount = 3;
        info.imageFormat = format;
        info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        info.imageExtent = extent;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        info.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        info.presentMode = presentMode;
        info.oldSwapchain = old;
        VkSwapchainKHR chain;
        good(D(vkCreateSwapchainKHR)(device, &info, nullptr, &chain), "swapchain");
        if (old) D(vkDestroySwapchainKHR)(device, old, nullptr);
        VkImage images[8];
        uint32_t n = 8;
        good(D(vkGetSwapchainImagesKHR)(device, chain, &n, images), "images");
        const bool own = std::count(port->images.begin(), port->images.end(), images[0]);
        ensure(own == direct, "the path of the pictures");
        const auto from = monitor.shown();
        std::vector<double> returns;
        for (unsigned i = 1; i <= frames; ++i) {
            const unsigned k = i % 8;
            good(D(vkWaitForFences)(device, 1, &fences[k], VK_TRUE, UINT64_MAX), "frame fence");
            good(D(vkWaitForFences)(device, 1, &freed[k], VK_TRUE, UINT64_MAX), "present fence");
            good(D(vkResetFences)(device, 1, &fences[k]), "reset");
            good(D(vkResetFences)(device, 1, &freed[k]), "reset");
            uint32_t index;
            good(D(vkAcquireNextImageKHR)(device, chain, UINT64_MAX, available[k], VK_NULL_HANDLE, &index), "acquire");
            const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            good(D(vkBeginCommandBuffer)(commands[k], &begin), "begin");
            VkImageMemoryBarrier move{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, images[index], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            D(vkCmdPipelineBarrier)(commands[k], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &move);
            const VkClearColorValue color{{float(i % 256) / 255, 0.5f, 0.25f, 1}};
            D(vkCmdClearColorImage)(commands[k], images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &move.subresourceRange);
            move.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            move.dstAccessMask = 0;
            move.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            move.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            D(vkCmdPipelineBarrier)(commands[k], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &move);
            good(D(vkEndCommandBuffer)(commands[k]), "end");
            const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            const VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 1, &available[k], &stage, 1, &commands[k], 1, &drawn[k]};
            good(D(vkQueueSubmit)(queue, 1, &submit, fences[k]), "submit");
            const uint64_t id = i;
            const VkPresentIdKHR ids{VK_STRUCTURE_TYPE_PRESENT_ID_KHR, nullptr, 1, &id};
            const VkSwapchainPresentFenceInfoEXT release{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT, &ids, 1, &freed[k]};
            const VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, &release, 1, &drawn[k], 1, &chain, &index, nullptr};
            const auto start = now();
            good(D(vkQueuePresentKHR)(queue, &present), "present");
            returns.push_back(double(now() - start) / 1000);
            ++presents;
        }
        good(D(vkWaitForPresentKHR)(device, chain, frames, 3000000000), "wait for the last picture");
        ensure(D(vkWaitForPresentKHR)(device, chain, frames + 1, 1000000) == VK_TIMEOUT, "no picture before its present");
        const auto picture = monitor.photo();
        const auto *p = picture.data() + (size_t(H / 2) * W + W / 2) * 4;
        const bool srgb = format == VK_FORMAT_B8G8R8A8_SRGB;
        ensure(std::abs(p[1] - (srgb ? 188 : 128)) <= 1 && std::abs(p[0] - (srgb ? 137 : 64)) <= 1, "picture on the monitor");
        std::sort(returns.begin(), returns.end());
        std::printf("LAYER game=%ux%u format=%d mode=%d direct=%d images=%u flips=%zu/%u present_us median=%.0f max=%.0f\n", extent.width, extent.height,
                    format, presentMode, own, n, monitor.shown() - from, frames, returns[returns.size() / 2], returns.back());
        ensure(presentMode == VK_PRESENT_MODE_FIFO_KHR ? monitor.shown() - from == frames : monitor.shown() - from < frames, "present mode");
        return chain;
    };
    auto chain = play({W, H}, VK_FORMAT_B8G8R8A8_UNORM, VK_PRESENT_MODE_FIFO_KHR, 90, VK_NULL_HANDLE, true);
    std::map<uint64_t, unsigned> gap;
    const auto flips = monitor.shown();
    for (size_t i = flips - 89; i < flips; ++i) ++gap[monitor.flips[i] - monitor.flips[i - 1]];
    std::printf("LAYER pace gap1=%u of 89\n", gap[1]);
    ensure(gap[1] >= 85, "one flip per refresh");
    chain = play({320, 240}, VK_FORMAT_B8G8R8A8_UNORM, VK_PRESENT_MODE_FIFO_KHR, 30, chain, false);
    chain = play({W, H}, VK_FORMAT_B8G8R8A8_SRGB, VK_PRESENT_MODE_MAILBOX_KHR, 300, chain, false);
    chain = play({W, H}, VK_FORMAT_B8G8R8A8_UNORM, VK_PRESENT_MODE_IMMEDIATE_KHR, 300, chain, true);

    // What Ready's overlay reads.
    auto *reader = ready_telemetry_reader_open(telemetry.c_str());
    ReadyTelemetryStreamInfo info;
    ensure(reader && ready_telemetry_read_stream_info(reader, &info) && info.transport == READY_STREAM_DISPLAY && info.source_width == W &&
           info.output_width == W && info.output_height == H && info.refresh_hz == 120, "stream facts");
    ReadyVulkanPresentStatistics statistics;
    ready_vulkan_present_statistics(&statistics);
    std::printf("LAYER presents=%llu counted=%llu flips=%llu recorded=%llu\n", (unsigned long long)presents,
                (unsigned long long)ready_telemetry_frame_count(reader), (unsigned long long)statistics.presented,
                (unsigned long long)ready_telemetry_stream_count(reader));
    ensure(ready_telemetry_frame_count(reader) == presents && ready_telemetry_stream_count(reader) == statistics.presented &&
           statistics.presented > 120, "counters");
    ReadyTelemetryStreamFrame last[8];
    uint64_t next = ready_telemetry_stream_count(reader) - 8;
    ensure(ready_telemetry_read_stream(reader, &next, last, 8) == 8 && last[7].shown_ns && last[7].latency_us, "flip times");
    ready_telemetry_reader_close(reader);

    good(D(vkDeviceWaitIdle)(device), "idle");
    D(vkDestroySwapchainKHR)(device, chain, nullptr);
    D(vkDestroyCommandPool)(device, pool, nullptr);
    for (unsigned i = 0; i < 8; ++i) {
        D(vkDestroySemaphore)(device, available[i], nullptr);
        D(vkDestroySemaphore)(device, drawn[i], nullptr);
        D(vkDestroyFence)(device, fences[i], nullptr);
        D(vkDestroyFence)(device, freed[i], nullptr);
    }
    D(vkDestroyDevice)(device, nullptr);
    pause(40);
    const auto p = monitor.photo();
    ensure(p[0] == 0xff && !p[2], "the library has the monitor back");
    I(vkDestroySurfaceKHR)(instance, surface, nullptr);
    I(vkDestroyInstance)(instance, nullptr);
    ensure(!monitor.torn && port->closes == 1 && port->adds == 6, "port images");
    std::printf("LAYER opens=%u adds=%u closes=%u torn=0\n", port->opens, port->adds, port->closes);
    std::fflush(stdout);
    _exit(0); // like a game: the layer's threads end with the process
    }
} catch (const std::exception &error) {
    std::fflush(stdout);
    std::fprintf(stderr, "PORT_LAYER error=%s\n", error.what());
    _exit(1);
}
