// SPDX-License-Identifier: GPL-3.0-only
#include "../ReadyPresentPainter.h"

#include <array>
#include <cmath>
#include <functional>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

constexpr VkExtent2D extent = {64, 32};
constexpr size_t imageBytes = extent.width * extent.height * 4;
using Pixel = std::array<uint8_t, 4>;
constexpr Pixel background = {96, 64, 32, 255};
constexpr Pixel orange = {12, 36, 105, 128};
constexpr Pixel green = {23, 112, 6, 160};

struct TestLayer {
    int32_t x, y;
    uint32_t width, height;
    Pixel color;
};

void check(VkResult result)
{
    if (result != VK_SUCCESS) throw std::runtime_error("Vulkan operation failed: " + std::to_string(result));
}

void appendWord(std::vector<uint8_t> &packet, uint32_t word)
{
    for (unsigned shift = 0; shift < 32; shift += 8)
        packet.push_back(uint8_t(word >> shift));
}

std::vector<uint8_t> encode(const std::vector<TestLayer> &layers, uint32_t serial)
{
    std::vector<uint8_t> packet;
    for (auto word : {uint32_t(READY_PRESENT_LAYERS_MAGIC), uint32_t(READY_PRESENT_LAYERS_VERSION),
                      extent.width, extent.height, serial, uint32_t(layers.size())})
        appendWord(packet, word);
    for (const auto &layer : layers) {
        appendWord(packet, uint32_t(layer.x));
        appendWord(packet, uint32_t(layer.y));
        appendWord(packet, layer.width);
        appendWord(packet, layer.height);
    }
    for (const auto &layer : layers)
        for (uint32_t i = 0; i < layer.width * layer.height; ++i)
            packet.insert(packet.end(), layer.color.begin(), layer.color.end());
    return packet;
}

void checkPixels(const std::vector<TestLayer> &layers, const uint8_t *readback)
{
    for (int32_t y = 0; y < int32_t(extent.height); ++y) {
        for (int32_t x = 0; x < int32_t(extent.width); ++x) {
            Pixel expected = background;
            bool painted = false;
            for (const auto &layer : layers) {
                if (x < layer.x || y < layer.y || x - layer.x >= int32_t(layer.width) ||
                    y - layer.y >= int32_t(layer.height))
                    continue;
                painted = true;
                for (unsigned channel = 0; channel < 4; ++channel)
                    expected[channel] = uint8_t(std::lround(layer.color[channel] +
                        expected[channel] * (1.0 - layer.color[3] / 255.0)));
            }
            for (unsigned channel = 0; channel < 4; ++channel) {
                const int actual = readback[(y * extent.width + x) * 4 + channel];
                if (std::abs(actual - expected[channel]) > (painted ? 1 : 0)) {
                    std::fprintf(stderr, "Pixel (%d,%d) channel %u got %d expected %u\n",
                                 x, y, channel, actual, expected[channel]);
                    throw std::runtime_error("unexpected pixel");
                }
            }
        }
    }
}

struct Fixture {
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkPhysicalDeviceMemoryProperties memory = {};
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkImage hud = VK_NULL_HANDLE;
    VkDeviceMemory hudMemory = VK_NULL_HANDLE;
    VkBuffer readback = VK_NULL_HANDLE;
    VkDeviceMemory imageMemory = VK_NULL_HANDLE, readbackMemory = VK_NULL_HANDLE;
    uint8_t *mapping = nullptr;

    ~Fixture()
    {
        if (device) {
            vkDeviceWaitIdle(device);
            if (pool) vkDestroyCommandPool(device, pool, nullptr);
            if (mapping) vkUnmapMemory(device, readbackMemory);
            if (readback) vkDestroyBuffer(device, readback, nullptr);
            if (image) vkDestroyImage(device, image, nullptr);
            if (hud) vkDestroyImage(device, hud, nullptr);
            if (hudMemory) vkFreeMemory(device, hudMemory, nullptr);
            if (readbackMemory) vkFreeMemory(device, readbackMemory, nullptr);
            if (imageMemory) vkFreeMemory(device, imageMemory, nullptr);
            vkDestroyDevice(device, nullptr);
        }
        if (instance) vkDestroyInstance(instance, nullptr);
    }

    void allocate(const VkMemoryRequirements &requirements, VkMemoryPropertyFlags flags, VkDeviceMemory *result)
    {
        for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
            if (!(requirements.memoryTypeBits & (1u << i)) ||
                (memory.memoryTypes[i].propertyFlags & flags) != flags)
                continue;
            VkMemoryAllocateInfo info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            info.allocationSize = requirements.size;
            info.memoryTypeIndex = i;
            check(vkAllocateMemory(device, &info, nullptr, result));
            return;
        }
        throw std::runtime_error("no usable memory type");
    }

    void initialize(VkFormat format = VK_FORMAT_B8G8R8A8_UNORM)
    {
        VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo info = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        info.pApplicationInfo = &app;
#ifdef __APPLE__
        const char *portability = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
        uint32_t extensionCount = 0;
        check(vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, nullptr));
        std::vector<VkExtensionProperties> extensions(extensionCount);
        check(vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, extensions.data()));
        for (const auto &extension : extensions) {
            if (std::strcmp(extension.extensionName, portability)) continue;
            info.enabledExtensionCount = 1;
            info.ppEnabledExtensionNames = &portability;
            info.flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
            break;
        }
#endif
        check(vkCreateInstance(&info, nullptr, &instance));
        uint32_t count = 0;
        check(vkEnumeratePhysicalDevices(instance, &count, nullptr));
        if (!count) throw std::runtime_error("no Vulkan adapter");
        std::vector<VkPhysicalDevice> devices(count);
        check(vkEnumeratePhysicalDevices(instance, &count, devices.data()));
        auto physical = devices[0];
        VkPhysicalDeviceProperties props = {};
        vkGetPhysicalDeviceProperties(physical, &props);
        std::printf("Present layer adapter: %s\n", props.deviceName);
        vkGetPhysicalDeviceMemoryProperties(physical, &memory);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
        family = 0;
        while (family < count && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++family;
        if (family == count) throw std::runtime_error("no Vulkan graphics queue");
        const float priority = 1;
        VkDeviceQueueCreateInfo queueInfo = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queueInfo.queueFamilyIndex = family;
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        VkDeviceCreateInfo deviceInfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        deviceInfo.queueCreateInfoCount = 1;
        deviceInfo.pQueueCreateInfos = &queueInfo;
#ifdef __APPLE__
        const char *subset = "VK_KHR_portability_subset";
        deviceInfo.enabledExtensionCount = 1;
        deviceInfo.ppEnabledExtensionNames = &subset;
#endif
        check(vkCreateDevice(physical, &deviceInfo, nullptr, &device));
        vkGetDeviceQueue(device, family, 0, &queue);
        VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = family;
        check(vkCreateCommandPool(device, &poolInfo, nullptr, &pool));
        VkCommandBufferAllocateInfo commands = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        commands.commandPool = pool;
        commands.commandBufferCount = 1;
        check(vkAllocateCommandBuffers(device, &commands, &command));

        VkImageCreateInfo imageInfo = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = format;
        imageInfo.extent = {extent.width, extent.height, 1};
        imageInfo.mipLevels = imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
            VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        check(vkCreateImage(device, &imageInfo, nullptr, &image));
        VkMemoryRequirements requirements = {};
        vkGetImageMemoryRequirements(device, image, &requirements);
        allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &imageMemory);
        check(vkBindImageMemory(device, image, imageMemory, 0));
        imageInfo.extent = {11, 5, 1};
        check(vkCreateImage(device, &imageInfo, nullptr, &hud));
        vkGetImageMemoryRequirements(device, hud, &requirements);
        allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &hudMemory);
        check(vkBindImageMemory(device, hud, hudMemory, 0));
        VkBufferCreateInfo bufferInfo = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bufferInfo.size = imageBytes;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        check(vkCreateBuffer(device, &bufferInfo, nullptr, &readback));
        vkGetBufferMemoryRequirements(device, readback, &requirements);
        allocate(requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                 &readbackMemory);
        check(vkBindBufferMemory(device, readback, readbackMemory, 0));
        void *pixels = nullptr;
        check(vkMapMemory(device, readbackMemory, 0, imageBytes, 0, &pixels));
        mapping = static_cast<uint8_t *>(pixels);
    }

    void transition(VkImageLayout oldLayout, VkImageLayout layout, VkAccessFlags src, VkAccessFlags dst,
                    VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage, VkImage source = VK_NULL_HANDLE)
    {
        VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.oldLayout = oldLayout;
        barrier.newLayout = layout;
        barrier.srcAccessMask = src;
        barrier.dstAccessMask = dst;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = source ? source : image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(command, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    void flush()
    {
        check(vkEndCommandBuffer(command));
        VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &command;
        check(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
        check(vkQueueWaitIdle(queue));
    }

    void draw(ReadyPresentPainter &painter, const std::vector<TestLayer> &layers, uint32_t serial, bool gpu = false, bool reuse = false,
              const ReadyHUDScene *scene = nullptr, uint64_t alphaRevision = 1,
              const std::function<void()> &handoff = {})
    {
        auto packet = encode(layers, serial);
        ReadyPresentLayers decoded = {};
        if (ready_present_layers_decode(packet.data(), packet.size() - 1, &decoded) ||
            !ready_present_layers_decode(packet.data(), packet.size(), &decoded))
            throw std::runtime_error("draw-list packet validation");
        VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        check(vkBeginCommandBuffer(command, &begin));
        transition(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        const VkClearColorValue clear = {{background[2] / 255.0f, background[1] / 255.0f, background[0] / 255.0f, 1}};
        const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(command, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
        transition(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        if (gpu) {
            decoded.pixels = nullptr;
            if (!reuse) {
                transition(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, hud);
                const auto color = layers[0].color;
                const VkClearColorValue value = {{color[2]/255.f, color[1]/255.f, color[0]/255.f, color[3]/255.f}};
                vkCmdClearColorImage(command, hud, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);
                transition(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                           VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, hud);
            }
        }
        if (handoff) {
            flush();
            handoff();
            check(vkBeginCommandBuffer(command, &begin));
        } else if (scene) {
            if (!painter.recordHUD(command, 0, *scene, serial, alphaRevision))
                throw std::runtime_error("record atlas");
        } else if (!painter.record(command, 0, decoded, serial, gpu && !reuse ? hud : VK_NULL_HANDLE,
                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL))
            throw std::runtime_error("record overlay");
        transition(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                   VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy copy = {};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {extent.width, extent.height, 1};
        vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
        VkMemoryBarrier host = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 1, &host, 0, nullptr, 0, nullptr);
        flush();
        painter.submitted();
        checkPixels(layers, mapping);
    }
};

} // namespace

#ifdef READY_HUD_HANDOFF
#include "hud-handoff.inc"
#endif

int main()
{
    try {
        Fixture fixture;
        fixture.initialize();
        ReadyPresentPainter painter(fixture.device, vkGetDeviceProcAddr, fixture.memory, extent);
        if (!painter.initialize(VK_FORMAT_B8G8R8A8_UNORM, &fixture.image, 1))
            throw std::runtime_error("initialize painter");
        const std::vector<TestLayer> overlaps = {{-3, 5, 23, 10, orange}, {11, 10, 18, 8, green}};
        fixture.draw(painter, overlaps, 1);
        fixture.draw(painter, overlaps, 1);
        fixture.draw(painter, {{59, 29, 11, 5, green}}, 2);
        fixture.draw(painter, {}, 3);
        fixture.draw(painter, {{9, 6, 11, 5, orange}}, 4, true);
        fixture.draw(painter, {{9, 6, 11, 5, orange}}, 4, true, true);
        fixture.draw(painter, {{59, 29, 11, 5, green}}, 5, true);
        fixture.draw(painter, overlaps, 6);
        ReadyPresentPainter atlas(fixture.device, vkGetDeviceProcAddr, fixture.memory, extent);
        if (!atlas.initialize(VK_FORMAT_B8G8R8A8_UNORM, &fixture.image, 1, true))
            throw std::runtime_error("initialize atlas");
        const ReadyHUDItem ops[] = {
            {0, 0, 30, 20, 0x80000000u, READY_HUD_RECT, 0, 0},
            {4, 5, 2, 2, 0xffff0000u, READY_HUD_GLYPH, 0, 0},
            {1.5f, 10.5f, 26.5f, 10.5f, 0xff00ff00u, READY_HUD_LINE, 0, 1},
        };
        alignas(4) uint8_t alpha[] = {255, 0, 128, 255};
        ReadyHUDScene scene{5, 3, 30, 20, ops, 3, alpha, sizeof(alpha)};
        std::vector<TestLayer> expected = {
            {5, 3, 30, 20, {0,0,0,128}}, {9, 8, 1, 1, {0,0,255,255}},
            {9, 9, 1, 1, {0,0,128,128}}, {10, 9, 1, 1, {0,0,255,255}},
            {6,13,26,1,{0,255,0,255}},
        };
        fixture.draw(atlas, expected, 7, false, false, &scene);
        fixture.draw(atlas, expected, 7, false, false, &scene);
        alpha[1] = 255;
        expected.push_back({10,8,1,1,{0,0,255,255}});
        fixture.draw(atlas, expected, 8, false, false, &scene, 2);
        scene.x -= 8;
        for (auto &layer : expected) layer.x -= 8;
        fixture.draw(atlas, expected, 9, false, false, &scene, 2);
#ifdef READY_HUD_HANDOFF
        handoffTest(fixture, atlas);
#endif
        // The tint comes from a Qt sRGB color even when Wine selects an
        // sRGB attachment. Opaque midtones must round-trip without brightening.
        Fixture gamma;
        gamma.initialize(VK_FORMAT_B8G8R8A8_SRGB);
        ReadyPresentPainter srgb(gamma.device, vkGetDeviceProcAddr, gamma.memory, extent);
        if (!srgb.initialize(VK_FORMAT_B8G8R8A8_SRGB, &gamma.image, 1, true))
            throw std::runtime_error("initialize sRGB atlas");
        const ReadyHUDItem solid{0, 0, 64, 32, 0xff807008u, READY_HUD_RECT, 0, 0};
        const ReadyHUDScene panel{0, 0, 64, 32, &solid, 1, nullptr, 0};
        gamma.draw(srgb, {{0, 0, 64, 32, {8,112,128,255}}}, 1, false, false, &panel);
        std::puts("Present layers, atlas glyphs, graph, clipping, sRGB, reuse and replacement passed");
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
