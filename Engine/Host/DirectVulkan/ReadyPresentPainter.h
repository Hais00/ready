// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_PRESENT_PAINTER_H
#define READY_PRESENT_PAINTER_H

#include "ReadyPresentLayers.h"
#include "ReadyHUDScene.h"

#include <vulkan/vulkan.h>

#include <vector>

class ReadyPresentPainter {
public:
    ReadyPresentPainter(VkDevice device, PFN_vkGetDeviceProcAddr resolve,
                        const VkPhysicalDeviceMemoryProperties &memory, VkExtent2D extent);
    ~ReadyPresentPainter();
    ReadyPresentPainter(const ReadyPresentPainter &) = delete;
    ReadyPresentPainter &operator=(const ReadyPresentPainter &) = delete;

    bool initialize(VkFormat format, const VkImage *images, uint32_t count, bool useAtlas = false);
    bool recordHUD(VkCommandBuffer commands, uint32_t image, const ReadyHUDScene &scene,
                   uint64_t revision, uint64_t atlasRevision);

    // IMAGE must be in COLOR_ATTACHMENT_OPTIMAL. One graphics queue owns all
    // submissions. The caller waits for the image's previous submission before
    // recording again, and waits for all painting before destroying the painter.
    bool record(VkCommandBuffer commands, uint32_t image, const ReadyPresentLayers &layers,
                uint64_t revision, VkImage source = VK_NULL_HANDLE,
                VkImageLayout sourceLayout = VK_IMAGE_LAYOUT_UNDEFINED);
    void submitted();

private:
    struct Buffer {
        VkBuffer handle = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void *mapping = nullptr;
    };

    struct Frame {
        VkImageView view = VK_NULL_HANDLE;
        VkFramebuffer target = VK_NULL_HANDLE;
        Buffer staging;
    };

    template <typename Fn> Fn proc(const char *name) const
    {
        return reinterpret_cast<Fn>(resolve(device, name));
    }

    bool createBuffer(Buffer &, VkBufferUsageFlags, VkMemoryPropertyFlags);
    void destroyBuffer(Buffer &);
    bool createPass(VkFormat, const VkImage *, uint32_t);
    bool createBindings();
    bool createPipeline(bool srgb);

    VkDevice device;
    PFN_vkGetDeviceProcAddr resolve;
    VkPhysicalDeviceMemoryProperties memory;
    VkExtent2D extent;
    VkRenderPass pass = VK_NULL_HANDLE;
    VkDescriptorSetLayout bindings = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet descriptor = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    Buffer pixels;
    std::vector<Frame> frames;
    bool atlasMode = false;
    uint64_t atlasUploaded = 0, pendingAtlas = 0;
    uint64_t uploaded = 0;
    uint64_t pendingUpload = 0;
};

#endif
