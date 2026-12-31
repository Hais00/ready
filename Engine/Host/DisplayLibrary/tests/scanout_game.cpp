// SPDX-License-Identifier: GPL-3.0-only
// A game as the scanout port sees one, offline: a process of its own with its own
// VkDevice that draws into the port's images and shows them, paced by the monitor.
// Commands on the standard input: still (one picture from a file), move (another
// picture every frame), count (says how many), pause, leave (closes the port), quit. A
// signal is a crash.
// In the library's place (READY_TEST_RANK=1) also menu, which takes the monitor from a
// game and moves, and back.
#define VK_NO_PROTOTYPES
#include "ReadyDirectVulkanHandoff.h"
#include "ReadyDirectVulkanLibraryProbe.h"
#include "ReadyScanoutPort.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

static void need(bool ok, const char *what) { if (!ok) { std::fprintf(stderr, "PLAYER error=%s\n", what); std::exit(1); } }

int main(int argc, char **argv)
{
    // LOADER PORT PICTURE
    need(argc == 4, "arguments");
    void *loader = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL), *library = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
    need(loader && library, "libraries");
    ReadyScanoutDevice d{};
    d.instance_proc = PFN_vkGetInstanceProcAddr(dlsym(loader, "vkGetInstanceProcAddr"));
    ReadyDirectVulkanBackendV1 backend{};
    backend.version = READY_DIRECT_VULKAN_BACKEND_VERSION;
    backend.size = sizeof(backend);
    need(!ReadyDirectVulkanAcquireBackendV1(dlsym(library, READY_DIRECT_VULKAN_ACQUIRE_SYMBOL))(&backend), "backend");
    ReadyScanoutPort port{};
    port.version = READY_SCANOUT_VERSION;
    port.size = sizeof(port);
    need(!ReadyOpenScanoutPort(dlsym(library, READY_SCANOUT_PORT_SYMBOL))(&port), "port");

    const VkDirectDriverLoadingInfoLUNARG driver{VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_INFO_LUNARG, nullptr, 0, backend.icd_resolver};
    const VkDirectDriverLoadingListLUNARG drivers{VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_LIST_LUNARG, nullptr,
                                                  VK_DIRECT_DRIVER_LOADING_MODE_EXCLUSIVE_LUNARG, 1, &driver};
    const char *extension = VK_LUNARG_DIRECT_DRIVER_LOADING_EXTENSION_NAME;
    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo instance{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, &drivers};
    instance.pApplicationInfo = &application;
    instance.enabledExtensionCount = 1;
    instance.ppEnabledExtensionNames = &extension;
    need(!PFN_vkCreateInstance(d.instance_proc(nullptr, "vkCreateInstance"))(&instance, nullptr, &d.instance), "instance");
#define I(name) PFN_##name(d.instance_proc(d.instance, #name))
#define D(name) PFN_##name(d.device_proc(d.device, #name))
    uint32_t one = 1;
    need(I(vkEnumeratePhysicalDevices)(d.instance, &one, &d.physical) >= 0 && one, "card");
    d.device_proc = I(vkGetDeviceProcAddr);
    const float priority = 1;
    VkDeviceQueueCreateInfo queues{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queues.queueCount = 1;
    queues.pQueuePriorities = &priority;
    VkDeviceCreateInfo device{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    device.queueCreateInfoCount = 1;
    device.pQueueCreateInfos = &queues;
    need(!I(vkCreateDevice)(d.physical, &device, nullptr, &d.device), "device");
    d.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    d.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT; // as a game's presenter asks first
    VkQueue queue;
    D(vkGetDeviceQueue)(d.device, 0, 0, &queue);
    VkCommandPoolCreateInfo pooled{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    VkCommandPool pool;
    need(!D(vkCreateCommandPool)(d.device, &pooled, nullptr, &pool), "pool");
    VkCommandBufferAllocateInfo wanted{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer commands;
    need(!D(vkAllocateCommandBuffers)(d.device, &wanted, &commands), "commands");

    std::ifstream file(argv[3], std::ios::binary);
    const std::vector<char> still((std::istreambuf_iterator<char>(file)), {});
    VkBuffer upload = VK_NULL_HANDLE;
    char *mapped = nullptr;
    size_t capacity = 0;
    const auto reserve = [&](size_t bytes) {
        if (bytes <= capacity) return;
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = capacity = bytes;
        info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        need(!D(vkCreateBuffer)(d.device, &info, nullptr, &upload), "buffer");
        VkMemoryRequirements needs;
        D(vkGetBufferMemoryRequirements)(d.device, upload, &needs);
        uint32_t type = 0;
        while (!(needs.memoryTypeBits & 1u << type)) ++type;
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size, type};
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void *at = nullptr;
        need(!D(vkAllocateMemory)(d.device, &allocation, nullptr, &memory) && !D(vkBindBufferMemory)(d.device, upload, memory, 0) &&
             !D(vkMapMemory)(d.device, memory, 0, VK_WHOLE_SIZE, 0, &at), "buffer memory");
        mapped = static_cast<char *>(at);
    };

    fcntl(0, F_SETFL, O_NONBLOCK);
    std::string wish = "pause", text;
    ReadyScanoutMode mode{};
    std::vector<ReadyScanoutImage> images;
    uint64_t serial = 0;
    for (;;) {
        char bytes[256];
        const ssize_t got = read(0, bytes, sizeof(bytes));
        if (!got) return 0; // whoever started this one has gone
        for (ssize_t i = 0; i < got; ++i) {
            if (bytes[i] != '\n') { text += bytes[i]; continue; }
            if (text != "count") { wish = std::exchange(text, {}); continue; }
            text.clear();
            std::printf("PLAYER count=%llu\n", (unsigned long long)serial);
            std::fflush(stdout);
        }
        if (wish == "quit" || wish == "leave") {
            port.close(port.context);
            std::printf("PLAYER serial=%llu\n", (unsigned long long)serial);
            return 0;
        }
        if (wish == "menu" || wish == "back") {
            need(!port.compose(port.context, wish == "menu"), "compose");
            wish = wish == "menu" ? "move" : "pause";
        }
        if (wish == "pause") { usleep(2000); continue; }
        ReadyScanoutState s{};
        port.state(port.context, &s);
        if (images.empty() || s.epoch != mode.epoch) {
            for (auto &i : images) { D(vkDestroyImage)(d.device, i.image, nullptr); D(vkFreeMemory)(d.device, i.memory, nullptr); }
            images.clear();
            const int opened = port.open(port.context, &mode);
            if (opened) { need(opened == -19, "open"); usleep(5000); continue; }
            int status = 0;
            for (unsigned i = 0; i < 3 && !status; ++i) { ReadyScanoutImage image; if (!(status = port.add(port.context, &d, &image))) images.push_back(image); }
            if (status) { need(status == -19 || status == -116, "add"); images.clear(); usleep(1000); continue; }
            reserve(size_t(mode.width) * mode.height * 4);
        }
        const ReadyScanoutImage *next = nullptr;
        for (int turns = 0; turns < 5; ++turns) { // a monitor that has ended never flips again
            port.state(port.context, &s);
            if (s.epoch != mode.epoch) break;
            for (const auto &i : images) if (!(s.busy & 1u << i.buffer)) next = &i;
            if (next && !s.queued) break; // as with FIFO
            next = nullptr;
            port.wait(port.context, s.sequence, 100000000);
        }
        if (!next) continue;
        ++serial;
        const size_t row = size_t(mode.width) * 4;
        if (wish == "still" && still.size() == row * mode.height) std::memcpy(mapped, still.data(), still.size());
        else for (uint32_t y = 0; y < mode.height; ++y) // moves by some pixels each frame
            for (uint32_t x = 0; x < mode.width; ++x) {
                const uint32_t value = 0xff000000u | ((x + serial * 5) % 256) << 16 | ((y + serial) % 256) << 8 | ((x ^ y) & 255);
                std::memcpy(mapped + y * row + x * 4, &value, 4);
            }
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        D(vkBeginCommandBuffer)(commands, &begin);
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = next->image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        D(vkCmdPipelineBarrier)(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {mode.width, mode.height, 1};
        D(vkCmdCopyBufferToImage)(commands, upload, next->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        // What the port asks of every picture: GENERAL, and no longer this device's.
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = 0;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = 0;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        D(vkCmdPipelineBarrier)(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        D(vkEndCommandBuffer)(commands);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &commands;
        need(!D(vkQueueSubmit)(queue, 1, &submit, VK_NULL_HANDLE) && !D(vkQueueWaitIdle)(queue), "draw");
        const int shown = port.show(port.context, next->buffer, serial);
        need(!shown || shown == -116 || shown == -19, ("show " + std::to_string(shown)).c_str());
    }
}
