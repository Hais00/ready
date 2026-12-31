// SPDX-License-Identifier: GPL-3.0-only
// One helper per WebGL context. Only an ICD acquired from ReadyGPUOwner
// participates. All data needed for a draw comes with that draw.
#include "Program.h"
#include "ReadyDirectVulkanLibraryProbe.h"
#include <algorithm>
#include <bit>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <cstdio>
#include <dlfcn.h>
#include <unistd.h>

namespace readygl {
static_assert(std::endian::native == std::endian::little);
static bool readBytes(void *data, size_t count, bool allowEnd = false)
{
    size_t i = 0;
    while (i < count) {
        const auto n = read(STDIN_FILENO, static_cast<uint8_t *>(data) + i, count - i);
        if (n < 0 && errno == EINTR) continue;
        if (!n && !i && allowEnd) return false;
        require(n > 0);
        i += size_t(n);
    }
    return true;
}
static void sendBytes(int fd, const void *data, size_t count)
{
    size_t i = 0;
    while (i < count) {
        const auto n = write(fd, static_cast<const uint8_t *>(data) + i, count - i);
        if (n < 0 && errno == EINTR) continue;
        require(n > 0);
        i += size_t(n);
    }
}

struct Reader {
    std::span<const uint8_t> bytes;
    const uint8_t *take(size_t n) {
        require(n <= bytes.size());
        const auto *result = bytes.data();
        bytes = bytes.subspan(n);
        return result;
    }
    template<class Item> std::vector<Item> items(size_t count) {
        std::vector<Item> result(count);
        if (count) std::memcpy(result.data(), take(count * sizeof(Item)), count * sizeof(Item));
        return result;
    }
    std::string text(size_t n) { return {reinterpret_cast<const char *>(take(n)), n}; }
};

#define GLOBAL(X) X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceFeatures2) \
    X(GetPhysicalDeviceImageFormatProperties) X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties) X(CreateDevice) X(GetDeviceProcAddr)
#define DEVICE(X) X(DestroyDevice) X(GetDeviceQueue) X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) \
    X(CreateFence) X(ResetFences) X(DestroyFence) X(CreateBuffer) X(GetBufferMemoryRequirements) X(DestroyBuffer) \
    X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) X(MapMemory) X(UnmapMemory) X(CreateImage) X(GetImageMemoryRequirements) \
    X(BindImageMemory) X(CreateImageView) X(DestroyImageView) X(DestroyImage) X(CreatePipelineLayout) X(DestroyPipelineLayout) \
    X(CreateShaderModule) X(DestroyShaderModule) X(CreateGraphicsPipelines) X(DestroyPipeline) X(BeginCommandBuffer) \
    X(CmdPipelineBarrier) X(CmdCopyBufferToImage) X(CmdBeginRendering) X(CmdBindPipeline) X(CmdBindVertexBuffers) \
    X(CmdPushConstants) X(CmdDraw) X(CmdEndRendering) X(CmdCopyImageToBuffer) X(EndCommandBuffer) X(QueueSubmit) X(WaitForFences)

class Renderer {
    ReadyDirectVulkanBackendV1 backend{READY_DIRECT_VULKAN_BACKEND_VERSION, sizeof(backend)};
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkPhysicalDeviceMemoryProperties memories{};
    VkQueue queue{};
    VkCommandPool pool{};
    VkCommandBuffer command{};
    VkFence fence{};
    VkBuffer stage{};
    VkDeviceMemory host{}, local{};
    uint8_t *mapped{};
    VkImage image{};
    VkImageView view{};
    VkDeviceMemory msaaMemory{};
    VkImage msaaImage{};
    VkImageView msaaView{};
    bool supportsMSAA{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};
    VkExtent2D extent{};
    std::string vs, fs;
    uint32_t mode{}, fields{};
    VkFormat format{};
    static constexpr auto stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
#define DECLARE(name) PFN_vk##name name{};
    GLOBAL(DECLARE) DEVICE(DECLARE)
#undef DECLARE

    void allocate(const VkMemoryRequirements &needs, VkMemoryPropertyFlags wanted, VkDeviceMemory &memory)
    {
        for (uint32_t i = 0; i < memories.memoryTypeCount; ++i) {
            if (!(needs.memoryTypeBits & (1u << i)) || (memories.memoryTypes[i].propertyFlags & wanted) != wanted) continue;
            const VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size, i};
            require(!AllocateMemory(device, &info, nullptr, &memory));
            return;
        }
        throw std::runtime_error("no matching memory");
    }

    void resetImage()
    {
        if (pipeline) DestroyPipeline(device, pipeline, nullptr);
        if (msaaView) DestroyImageView(device, msaaView, nullptr);
        if (msaaImage) DestroyImage(device, msaaImage, nullptr);
        if (msaaMemory) FreeMemory(device, msaaMemory, nullptr);
        msaaImage = {}; msaaView = {}; msaaMemory = {};
        if (view) DestroyImageView(device, view, nullptr);
        if (image) DestroyImage(device, image, nullptr);
        if (local) FreeMemory(device, local, nullptr);
        pipeline = {}; view = {}; image = {}; local = {};
    }

    void resize(uint32_t w, uint32_t h, bool msaa, VkFormat requested)
    {
        // Check the precise transfer and sample requirements before creating
        // either attachment. Some devices support only 1x for a given format.
        auto check = [&](VkImageUsageFlags usage, VkSampleCountFlagBits samples) {
            VkImageFormatProperties caps{};
            require(!GetPhysicalDeviceImageFormatProperties(physical, requested, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL, usage, 0, &caps));
            require((caps.sampleCounts & samples) && w <= caps.maxExtent.width && h <= caps.maxExtent.height);
        };
        constexpr auto usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        check(usage, VK_SAMPLE_COUNT_1_BIT);
        if (msaa) check(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_SAMPLE_COUNT_4_BIT);
        resetImage();
        format = requested;
        extent = {w, h};
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = format;
        ci.extent = {w, h, 1};
        ci.mipLevels = ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.usage = usage;
        require(!CreateImage(device, &ci, nullptr, &image));
        VkMemoryRequirements needs;
        GetImageMemoryRequirements(device, image, &needs);
        allocate(needs, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, local);
        require(!BindImageMemory(device, image, local, 0));
        VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        info.image = image;
        info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        info.format = format;
        info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        require(!CreateImageView(device, &info, nullptr, &view));
        if (msaa) {
            ci.samples = VK_SAMPLE_COUNT_4_BIT;
            ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            require(!CreateImage(device, &ci, nullptr, &msaaImage));
            GetImageMemoryRequirements(device, msaaImage, &needs);
            allocate(needs, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, msaaMemory);
            require(!BindImageMemory(device, msaaImage, msaaMemory, 0));
            info.image = msaaImage;
            require(!CreateImageView(device, &info, nullptr, &msaaView));
        }
    }

    struct Module {
        Renderer &owner;
        VkShaderModule module{};
        Module(Renderer &o, const std::vector<uint32_t> &words) : owner(o) {
            const VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
                                                words.size() * sizeof(uint32_t), words.data()};
            require(!o.CreateShaderModule(o.device, &info, nullptr, &module));
        }
        ~Module() { owner.DestroyShaderModule(owner.device, module, nullptr); }
    };

    void prepare(const Packet &header, const Program &program)
    {
        if (pipeline && vs == program.vertex && fs == program.fragment && mode == header.mode && fields == header.attributes) return;
        std::vector<uint32_t> a, b;
        program.compile(a, b);
        Module vertex(*this, a), fragment(*this, b);
        const VkPipelineShaderStageCreateInfo shaders[] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vertex.module, "main"},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fragment.module, "main"}};
        if (pipeline) DestroyPipeline(device, pipeline, nullptr);
        pipeline = {};
        vs = program.vertex; fs = program.fragment; mode = header.mode; fields = header.attributes;
        const VkVertexInputBindingDescription binding{0, fields * 16, VK_VERTEX_INPUT_RATE_VERTEX};
        std::vector<VkVertexInputAttributeDescription> inputs;
        for (uint32_t i = 0; i < fields; ++i) inputs.push_back({i, 0, VK_FORMAT_R32G32B32A32_SFLOAT, i * 16});
        const VkPipelineVertexInputStateCreateInfo attributes{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr,
                                                            0, !!fields, &binding, fields, inputs.data()};
        const VkPrimitiveTopology shape = mode == 4 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST :
            mode == 5 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
        const VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, shape};
        // WebGL pack/unpack starts with the bottom row. Positive viewport
        // height maps NDC -1 to row zero, with the opposite winding in Vulkan.
        const VkViewport viewport{0, 0, float(extent.width), float(extent.height), 0, 1};
        const VkRect2D rect{{}, extent};
        const VkPipelineViewportStateCreateInfo viewportState{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                                             nullptr, 0, 1, &viewport, 1, &rect};
        VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        raster.frontFace = VK_FRONT_FACE_CLOCKWISE;
        raster.lineWidth = 1;
        const VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                          nullptr, 0, msaaImage ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT};
        VkPipelineColorBlendAttachmentState color{};
        color.colorWriteMask = 15;
        VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        blend.attachmentCount = 1;
        blend.pAttachments = &color;
        VkPipelineRenderingCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        dynamic.colorAttachmentCount = 1;
        dynamic.pColorAttachmentFormats = &format;
        VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &dynamic};
        info.stageCount = 2; info.pStages = shaders;
        info.pVertexInputState = &attributes; info.pInputAssemblyState = &assembly;
        info.pViewportState = &viewportState; info.pRasterizationState = &raster;
        info.pMultisampleState = &samples; info.pColorBlendState = &blend;
        info.layout = layout;
        require(!CreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline));
    }

    void transition(VkImage destination, VkImageLayout old, VkImageLayout next, VkAccessFlags before, VkAccessFlags after)
    {
        const VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, before, after, old, next,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, destination, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        CmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

public:
    void open(const char *loader, const char *client)
    {
        auto *library = dlopen(loader, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        auto *module = dlopen(client, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        require(library && module);
        auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr"));
        auto acquire = reinterpret_cast<ReadyDirectVulkanAcquireBackendV1>(dlsym(module, READY_DIRECT_VULKAN_ACQUIRE_SYMBOL));
        require(get && acquire && !acquire(&backend) && backend.icd_resolver && backend.release &&
                backend.version == READY_DIRECT_VULKAN_BACKEND_VERSION && backend.size == sizeof(backend));
        const VkDirectDriverLoadingInfoLUNARG driver{VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_INFO_LUNARG, nullptr, 0, backend.icd_resolver};
        const VkDirectDriverLoadingListLUNARG list{VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_LIST_LUNARG, nullptr,
                                                   VK_DIRECT_DRIVER_LOADING_MODE_EXCLUSIVE_LUNARG, 1, &driver};
        const char *extension = VK_LUNARG_DIRECT_DRIVER_LOADING_EXTENSION_NAME;
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "Ready WebGL";
        app.apiVersion = VK_API_VERSION_1_3;
        const VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, &list, 0, &app, 0, nullptr, 1, &extension};
        auto create = reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance"));
        require(create && !create(&ci, nullptr, &instance));
#define LOAD(name) name = reinterpret_cast<PFN_vk##name>(get(instance, "vk" #name)); require(name);
        GLOBAL(LOAD)
#undef LOAD
        uint32_t count = 1;
        require(!EnumeratePhysicalDevices(instance, &count, &physical) && count == 1);
        VkPhysicalDeviceProperties properties;
        GetPhysicalDeviceProperties(physical, &properties);
        require(properties.vendorID == backend.vendor_id && properties.deviceID == backend.device_id &&
                properties.apiVersion >= VK_API_VERSION_1_3);
        supportsMSAA = properties.limits.framebufferColorSampleCounts & VK_SAMPLE_COUNT_4_BIT;
        GetPhysicalDeviceMemoryProperties(physical, &memories);
        GetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
        require(count && count <= 256);
        std::vector<VkQueueFamilyProperties> families(count);
        GetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
        uint32_t family = 0;
        while (family < count && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++family;
        require(family < count);
        VkPhysicalDeviceDynamicRenderingFeatures rendering{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
        VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &rendering};
        GetPhysicalDeviceFeatures2(physical, &features);
        require(rendering.dynamicRendering && features.features.robustBufferAccess);
        const float priority = 1;
        const VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, family, 1, &priority};
        VkPhysicalDeviceFeatures enabled{};
        enabled.robustBufferAccess = true;
        const VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &rendering, 0, 1, &q, 0, nullptr, 0, nullptr, &enabled};
        require(!CreateDevice(physical, &deviceInfo, nullptr, &device));
#define LOAD(name) name = reinterpret_cast<PFN_vk##name>(GetDeviceProcAddr(device, "vk" #name)); require(name);
        DEVICE(LOAD)
#undef LOAD
        GetDeviceQueue(device, family, 0, &queue);
        const VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
        require(!CreateCommandPool(device, &poolInfo, nullptr, &pool));
        const VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        const VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        require(!AllocateCommandBuffers(device, &alloc, &command) && !CreateFence(device, &fenceInfo, nullptr, &fence));
        const VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, limit,
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        require(!CreateBuffer(device, &buffer, nullptr, &stage));
        VkMemoryRequirements needs;
        GetBufferMemoryRequirements(device, stage, &needs);
        allocate(needs, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, host);
        require(!BindBufferMemory(device, stage, host, 0) && !MapMemory(device, host, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void **>(&mapped)));
        const VkPushConstantRange push{stages, 0, 128};
        const VkPipelineLayoutCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 0, nullptr, 1, &push};
        require(!CreatePipelineLayout(device, &pipelineInfo, nullptr, &layout));
    }

    std::span<const uint8_t> draw(const Request &r)
    {
        require(r.op == 16 && !r.flags && !r.reserved && r.width && r.height && r.width <= 4096 && r.height <= 2560 &&
                r.size >= sizeof(Packet) && r.size <= limit);
        std::vector<uint8_t> payload(r.size);
        readBytes(payload.data(), r.size);
        Reader reader{payload};
        Packet p;
        std::memcpy(&p, reader.take(sizeof(p)), sizeof(p));
        // RGL1 bits 0..7 are the sample count. Bits 8..15 select the
        // attachment layout. The remaining bits are reserved and must be 0.
        const uint32_t samples = p.targetFlags & 255;
        const uint32_t layoutIndex = p.targetFlags >> 8;
        constexpr std::array formats{VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT};
        require(layoutIndex < formats.size());
        const VkFormat requested = formats[layoutIndex];
        require(p.magic == 0x314c4752 && p.mode >= 4 && p.mode <= 6 && p.count >= 3 && p.count <= 65536 && (!samples || (samples == 4 && supportsMSAA)) &&
            p.attributes <= 8 && p.uniforms <= 8 && p.vertexLength && p.vertexLength <= 32768 && p.fragmentLength && p.fragmentLength <= 32768);
        auto vert = reader.text(p.vertexLength);
        auto frag = reader.text(p.fragmentLength);
        auto attributes = reader.items<Field>(p.attributes);
        auto uniforms = reader.items<Uniform>(p.uniforms);
        const size_t vertices = size_t(p.attributes) * 16 * p.count;
        const size_t pixelSize = requested == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
        const size_t pixels = size_t(r.width) * r.height * pixelSize;
        require(vertices + pixels == reader.bytes.size());
        Program program(vert, frag, attributes, uniforms);
        if (extent.width != r.width || extent.height != r.height || bool(msaaImage) != bool(samples) || format != requested)
            resize(r.width, r.height, samples, requested);
        prepare(p, program);
        std::memcpy(mapped, reader.bytes.data(), reader.bytes.size());
        const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        require(!BeginCommandBuffer(command, &begin));
        const VkBufferImageCopy copy{vertices, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {r.width, r.height, 1}};
        VkRenderingAttachmentInfo target{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        target.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        if (samples) {
            // An ordinary clear initializes all four samples identically.
            // A resolved frame cannot reconstruct arbitrary prior samples.
            const uint8_t *color = mapped + vertices;
            for (size_t i = pixelSize; i < pixels; i += pixelSize) require(!std::memcmp(color, color + i, pixelSize));
            auto &clear = target.clearValue.color.float32;
            if (format == VK_FORMAT_R16G16B16A16_SFLOAT) {
                std::array<_Float16, 4> components;
                static_assert(sizeof(components) == 8);
                std::memcpy(components.data(), color, sizeof(components));
                for (size_t i = 0; i < 4; ++i) clear[i] = components[i];
            } else if (format == VK_FORMAT_A2B10G10R10_UNORM_PACK32) {
                uint32_t packed;
                std::memcpy(&packed, color, sizeof(packed));
                for (size_t i = 0; i < 3; ++i) clear[i] = ((packed >> (10 * i)) & 1023) / 1023.f;
                clear[3] = (packed >> 30) / 3.f;
            } else {
                for (size_t i = 0; i < 4; ++i) clear[i] = color[i] / 255.f;
            }
            transition(image, VK_IMAGE_LAYOUT_UNDEFINED, target.imageLayout, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
            transition(msaaImage, VK_IMAGE_LAYOUT_UNDEFINED, target.imageLayout, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
            target.imageView = msaaView;
            target.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            target.resolveImageView = view;
            target.resolveImageLayout = target.imageLayout;
            target.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
        } else {
            transition(image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
            CmdCopyBufferToImage(command, stage, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            transition(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, target.imageLayout,
                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
            target.imageView = view;
            target.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        }
        target.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        const VkRenderingInfo pass{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{}, extent}, 1, 0, 1, &target};
        CmdBeginRendering(command, &pass);
        CmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        const VkDeviceSize offset = 0;
        if (fields) CmdBindVertexBuffers(command, 0, 1, &stage, &offset);
        CmdPushConstants(command, layout, stages, 0, 128, program.constants.data());
        CmdDraw(command, p.count, 1, 0, 0);
        CmdEndRendering(command);
        transition(image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        CmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stage, 1, &copy);
        const VkMemoryBarrier read{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
        CmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &read, 0, nullptr, 0, nullptr);
        require(!EndCommandBuffer(command));
        const VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &command};
        require(!QueueSubmit(queue, 1, &submit, fence));
        const auto complete = WaitForFences(device, 1, &fence, VK_TRUE, 2000000000);
        if (complete == VK_TIMEOUT) _exit(1); // The owner reclaims an unresponsive client.
        require(!complete && !ResetFences(device, 1, &fence));
        return {mapped + vertices, pixels};
    }

    ~Renderer()
    {
        resetImage();
        if (layout) DestroyPipelineLayout(device, layout, nullptr);
        if (stage) DestroyBuffer(device, stage, nullptr);
        if (mapped) UnmapMemory(device, host);
        if (host) FreeMemory(device, host, nullptr);
        if (fence) DestroyFence(device, fence, nullptr);
        if (pool) DestroyCommandPool(device, pool, nullptr);
        if (device && DestroyDevice) DestroyDevice(device, nullptr);
        if (instance && DestroyInstance) DestroyInstance(instance, nullptr);
        if (backend.release) backend.release(backend.context);
    }
};
}

int main(int argc, char **argv)
{
    using namespace readygl;
    if (argc != 3) return 2;
    std::signal(SIGPIPE, SIG_IGN);
    const int replies = dup(STDOUT_FILENO);
    if (replies < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0) return 1;
    try {
        Request request{};
        Renderer renderer;
        if (!readBytes(&request, sizeof(request), true)) return 0;
        renderer.open(argv[1], argv[2]);
        do {
            auto result = renderer.draw(request);
            const uint32_t size = uint32_t(result.size());
            sendBytes(replies, &size, sizeof(size));
            sendBytes(replies, result.data(), size);
        } while (readBytes(&request, sizeof(request), true));
        return 0;
    } catch (const std::exception &) {
        const uint32_t zero = 0;
        (void)write(replies, &zero, sizeof(zero));
        return 1;
    }
}
