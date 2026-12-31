// SPDX-License-Identifier: GPL-3.0-only
// Offline only: the real port and the test suite’s software scanout broker.
// The test reads the simulated panel. There is no display or Vulkan loader discovery.
#include "tests/port_cpu.hpp"
#include "ReadyNativeDisplay.h"
#include <unistd.h>
extern "C" int ready_scanout_port_v1(ReadyScanoutPort *p) { return TestPort::get(p); }
#define D(n) gpu.proc<PFN_##n>(#n)
void run(GPU &gpu, ReadyNativeDisplay *display, Panel &panel, uint32_t w, uint32_t h, bool red)
{
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_B8G8R8A8_UNORM;
    ci.extent = {w, h, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImage image;
    good(D(vkCreateImage)(gpu.device, &ci, nullptr, &image), "source");
    VkMemoryRequirements needs;
    D(vkGetImageMemoryRequirements)(gpu.device, image, &needs);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.memoryTypeIndex = __builtin_ctz(needs.memoryTypeBits);
    alloc.allocationSize = needs.size;
    VkDeviceMemory memory;
    good(D(vkAllocateMemory)(gpu.device, &alloc, nullptr, &memory), "memory");
    good(D(vkBindImageMemory)(gpu.device, image, memory, 0), "bind");
    VkCommandPoolCreateInfo poolinfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    VkCommandPool pool;
    good(D(vkCreateCommandPool)(gpu.device, &poolinfo, nullptr, &pool), "pool");
    VkCommandBufferAllocateInfo request{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool,
                                        VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmd;
    good(D(vkAllocateCommandBuffers)(gpu.device, &request, &cmd), "cmd");
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    good(D(vkBeginCommandBuffer)(cmd, &begin), "begin");
    VkImageMemoryBarrier move{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    move.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    move.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    move.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    move.srcQueueFamilyIndex = move.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    move.image = image;
    move.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    D(vkCmdPipelineBarrier)(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                            nullptr, 1, &move);
    const VkClearColorValue color{{red ? 1.f : 0.f, red ? 0.f : 1.f, 0.f, 1.f}};
    D(vkCmdClearColorImage)(cmd, image, VK_IMAGE_LAYOUT_GENERAL, &color, 1, &move.subresourceRange);
    good(D(vkEndCommandBuffer)(cmd), "end");
    const VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
    good(D(vkQueueSubmit)(gpu.queue, 1, &submit, VK_NULL_HANDLE), "submit");
    good(D(vkQueueWaitIdle)(gpu.queue), "wait");
    ensure(!ready_native_display_present(display, image, VK_IMAGE_LAYOUT_UNDEFINED, w, h), "refuse invalid layout");
    ensure(!ready_native_display_present(display, image, VK_IMAGE_LAYOUT_GENERAL, 0, h), "refuse zero width");
    const auto now = panel.shown();
    for (unsigned i = 0; i < 8; i++) {
        std::lock_guard lock(gpu.queueLock);
        ensure(ready_native_display_present(display, image, VK_IMAGE_LAYOUT_GENERAL, w, h), "present");
    }
    D(vkDestroyCommandPool)(gpu.device, pool, nullptr);
    D(vkDestroyImage)(gpu.device, image, nullptr);
    D(vkFreeMemory)(gpu.device, memory, nullptr);
    for (int i = 0; i < 200 && panel.shown() < now + 8; i++)
        usleep(10000);
    ensure(panel.shown() >= now + 8, "flips");
    const auto photo = panel.photo();
    for (size_t i = 0; i < photo.size(); i += 4)
        ensure(photo[i] == 0 && photo[i + 1] == (red ? 0 : 255) && photo[i + 2] == (red ? 255 : 0) &&
                   photo[i + 3] == 255,
               "pixel");
    printf("test frame %ux%u RGB=%s flips=%zu pixels=%zu\n", w, h, red ? "red" : "green", panel.shown() - now,
           photo.size() / 4);
}
int main()
{
    alarm(45);
    GPU gpu;
    Panel monitor(320, 180, 120000);
    RKScanout *broker = brokerFor(monitor);
    rk_scanout_output(broker, &monitor.output, 120000);
    {
        Lease library(broker, RK_SCANOUT_LIBRARY);
        library.fill(0xff0000ff);
        TestPort port(broker);
        void *self = dlopen(nullptr, RTLD_NOW);
        auto *display = ready_native_display_create(self, self, gpu.instance, gpu.physical, gpu.device,
                                                    gpu.instanceProc, gpu.deviceProc, gpu.queue, 0);
        ensure(display, "init");
        run(gpu, display, monitor, 320, 180, true);
        run(gpu, display, monitor, 160, 90, false);
        run(gpu, display, monitor, 320, 180, true);
        ready_native_display_destroy(display);
        pause(60);
        ensure(monitor.photo()[0] == 255 && monitor.photo()[2] == 0, "library returned");
    }
    rk_scanout_output(broker, nullptr, 0);
    rk_scanout_destroy(broker);
    ensure(!monitor.torn, "tearing");
    puts("OK");
}
