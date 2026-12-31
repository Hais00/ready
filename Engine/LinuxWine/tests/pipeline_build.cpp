// SPDX-License-Identifier: GPL-3.0-only
// CPU-only. Pipelines made of libraries, and the rest of the guest at work while the
// driver makes one. With a software driver as argument it also draws: the parts that
// are linked and the whole pipeline must give the same picture.
#undef NDEBUG
#include "../vulkan/ReadyLinuxFeatures.hpp"
#include "../vulkan/ReadyLinuxVulkan.hpp"
#include "../vulkan/ReadyVkCommands.h"
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <thread>
#include <vector>

namespace {
// layout(location = 0) in vec4 place; layout(location = 0) out vec4 color;
// void main() { gl_Position = vec4(place.xy, 0.5, 1); color = vec4(place.zw, 0.25, 1); }
constexpr uint32_t vertexCode[] = {
    0x7230203, 0x10000, 0x8000b, 0x23, 0, 0x20011, 1, 0x6000b, 1, 0x4c534c47, 0x6474732e, 0x3035342e, 0, 0x3000e, 0,
    1, 0x8000f, 0, 4, 0x6e69616d, 0, 0xd, 0x11, 0x1c, 0x30047, 0xb, 2, 0x50048, 0xb, 0, 0xb, 0, 0x50048, 0xb, 1, 0xb,
    1, 0x50048, 0xb, 2, 0xb, 3, 0x50048, 0xb, 3, 0xb, 4, 0x40047, 0x11, 0x1e, 0, 0x40047, 0x1c, 0x1e, 0, 0x20013, 2,
    0x30021, 3, 2, 0x30016, 6, 0x20, 0x40017, 7, 6, 4, 0x40015, 8, 0x20, 0, 0x4002b, 8, 9, 1, 0x4001c, 0xa, 6, 9,
    0x6001e, 0xb, 7, 6, 0xa, 0xa, 0x40020, 0xc, 3, 0xb, 0x4003b, 0xc, 0xd, 3, 0x40015, 0xe, 0x20, 1, 0x4002b, 0xe,
    0xf, 0, 0x40020, 0x10, 1, 7, 0x4003b, 0x10, 0x11, 1, 0x4002b, 6, 0x15, 0x3f000000, 0x4002b, 6, 0x16, 0x3f800000,
    0x40020, 0x1a, 3, 7, 0x4003b, 0x1a, 0x1c, 3, 0x4002b, 6, 0x1f, 0x3e800000, 0x50036, 2, 4, 0, 3, 0x200f8, 5,
    0x4003d, 7, 0x13, 0x11, 0x50051, 6, 0x17, 0x13, 0, 0x50051, 6, 0x18, 0x13, 1, 0x70050, 7, 0x19, 0x17, 0x18, 0x15,
    0x16, 0x50041, 0x1a, 0x1b, 0xd, 0xf, 0x3003e, 0x1b, 0x19, 0x50051, 6, 0x20, 0x13, 2, 0x50051, 6, 0x21, 0x13, 3,
    0x70050, 7, 0x22, 0x20, 0x21, 0x1f, 0x16, 0x3003e, 0x1c, 0x22, 0x100fd, 0x10038};
// layout(location = 0) in vec4 color; layout(location = 0) out vec4 result;
// layout(push_constant) uniform Data { vec4 factor; };
// void main() { result = color * factor; }
constexpr uint32_t fragmentCode[] = {
    0x7230203, 0x10000, 0x8000b, 0x16, 0, 0x20011, 1, 0x6000b, 1, 0x4c534c47, 0x6474732e, 0x3035342e, 0, 0x3000e, 0,
    1, 0x7000f, 4, 4, 0x6e69616d, 0, 9, 0xb, 0x30010, 4, 7, 0x40047, 9, 0x1e, 0, 0x40047, 0xb, 0x1e, 0, 0x30047, 0xd,
    2, 0x50048, 0xd, 0, 0x23, 0, 0x20013, 2, 0x30021, 3, 2, 0x30016, 6, 0x20, 0x40017, 7, 6, 4, 0x40020, 8, 3, 7,
    0x4003b, 8, 9, 3, 0x40020, 0xa, 1, 7, 0x4003b, 0xa, 0xb, 1, 0x3001e, 0xd, 7, 0x40020, 0xe, 9, 0xd, 0x4003b, 0xe,
    0xf, 9, 0x40015, 0x10, 0x20, 1, 0x4002b, 0x10, 0x11, 0, 0x40020, 0x12, 9, 7, 0x50036, 2, 4, 0, 3, 0x200f8, 5,
    0x4003d, 7, 0xc, 0xb, 0x50041, 0x12, 0x13, 0xf, 0x11, 0x4003d, 7, 0x14, 0x13, 0x50085, 7, 0x15, 0xc, 0x14,
    0x3003e, 9, 0x15, 0x100fd, 0x10038};

// The guest is this process. Its handles are not the driver's.
int copyIn(uint64_t guest, void *target, size_t length) { std::memcpy(target, reinterpret_cast<const void *>(guest), length); return 0; }
int copyOut(uint64_t guest, const void *source, size_t length) { std::memcpy(reinterpret_cast<void *>(guest), source, length); return 0; }
int64_t copyString(uint64_t guest, char *target, size_t length)
{
    return int64_t(strlcpy(target, reinterpret_cast<const char *>(guest), length));
}
constexpr ReadyLinuxMemory memory{copyIn, copyOut, copyString};
template<typename T> uint64_t at(const T *value) { return uintptr_t(value); }
template<typename T> uint64_t number(T handle) { return uintptr_t(handle); }
template<typename H> H handle(uint64_t value) { return reinterpret_cast<H>(uintptr_t(value)); }

struct Guest {
    ReadyLinuxVulkan &state;
    uint64_t device = 0, queue = 0;
    int32_t call(uint32_t op, std::initializer_list<uint64_t> args) const {
        ReadyLinuxMessage request{sizeof(request), READY_LINUX_VULKAN, -1, op};
        std::copy(args.begin(), args.end(), request.args);
        return state.dispatch(request, memory);
    }
    template<typename Info> uint64_t make(uint32_t op, const Info &info) const {
        uint64_t id = 0;
        assert(call(op, {device, at(&info), 0, at(&id)}) == VK_SUCCESS && id);
        return id;
    }
    void open() {
        VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        uint64_t instance = 0, physical = 0;
        uint32_t count = 1;
        assert(call(RVK_CreateInstance, {at(&info), 0, at(&instance)}) == VK_SUCCESS);
        assert(call(RVK_EnumeratePhysicalDevices, {instance, at(&count), at(&physical)}) == VK_SUCCESS);

        // As DXVK asks for them.
        VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT linking{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
        linking.graphicsPipelineLibraryFastLinking = 7;
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &linking};
        assert(call(RVK_GetPhysicalDeviceProperties2, {physical, at(&properties)}) == VK_SUCCESS);
        assert(linking.graphicsPipelineLibraryFastLinking <= 1);
        VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT library{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
        VkPhysicalDeviceVulkan13Features modern{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &library};
        VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &modern};
        assert(call(RVK_GetPhysicalDeviceFeatures2, {physical, at(&features)}) == VK_SUCCESS && library.graphicsPipelineLibrary);
        const float priority = 1;
        const VkDeviceQueueCreateInfo family{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &priority};
        const char *const names[] = {VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME};
        VkDeviceCreateInfo create{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features};
        create.queueCreateInfoCount = 1;
        create.pQueueCreateInfos = &family;
        create.enabledExtensionCount = 2;
        create.ppEnabledExtensionNames = names;
        assert(call(RVK_CreateDevice, {physical, at(&create), 0, at(&device)}) == VK_SUCCESS);
        assert(call(RVK_GetDeviceQueue, {device, 0, 0, at(&queue)}) == VK_SUCCESS);
    }
    uint64_t pipeline(const VkGraphicsPipelineCreateInfo &info) const {
        uint64_t id = 0;
        assert(call(RVK_CreateGraphicsPipelines, {device, 0, 1, at(&info), 0, at(&id)}) == VK_SUCCESS && id);
        return id;
    }
};

// One triangle, whole or in the four parts, with what each part must ignore left undefined.
struct Triangle {
    const Guest &guest;
    uint64_t vertex, fragment, layout;
    std::vector<uint64_t> parts;

    explicit Triangle(const Guest &on) : guest(on) {
        VkShaderModuleCreateInfo code{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(vertexCode), vertexCode};
        vertex = guest.make(RVK_CreateShaderModule, code);
        code.codeSize = sizeof(fragmentCode);
        code.pCode = fragmentCode;
        fragment = guest.make(RVK_CreateShaderModule, code);
        const VkPushConstantRange push{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        info.flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT;
        info.pushConstantRangeCount = 1;
        info.pPushConstantRanges = &push;
        layout = guest.make(RVK_CreatePipelineLayout, info);
    }
    uint64_t build(bool whole) {
        const VkPipelineShaderStageCreateInfo stages[] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, handle<VkShaderModule>(vertex), "main", nullptr},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, handle<VkShaderModule>(fragment), "main", nullptr}};
        const VkVertexInputBindingDescription binding{0, 16, VK_VERTEX_INPUT_RATE_VERTEX};
        const VkVertexInputAttributeDescription attribute{0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0};
        const VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0, 1, &binding, 1, &attribute};
        const VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0};
        const VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        raster.lineWidth = 1;
        const VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState blend{};
        blend.colorWriteMask = 15;
        VkPipelineColorBlendStateCreateInfo colors{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        colors.attachmentCount = 1;
        colors.pAttachments = &blend;
        const VkDynamicState moving[] = {VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT, VK_DYNAMIC_STATE_CULL_MODE,
                                         VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE};
        VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 6, moving};
        const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
        VkPipelineRenderingCreateInfo target{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        target.colorAttachmentCount = 1;
        target.pColorAttachmentFormats = &format;

        VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &target};
        info.stageCount = 2;
        info.pStages = stages;
        info.pVertexInputState = &input;
        info.pInputAssemblyState = &assembly;
        info.pViewportState = &viewport;
        info.pRasterizationState = &raster;
        info.pMultisampleState = &samples;
        info.pDepthStencilState = &depth;
        info.pColorBlendState = &colors;
        info.pDynamicState = &dynamic;
        info.layout = handle<VkPipelineLayout>(layout);
        info.basePipelineIndex = -1;
        if (whole) return guest.pipeline(info);

        for (uint32_t part : {1u, 2u, 4u, 8u}) {
            auto one = info;
            VkGraphicsPipelineLibraryCreateInfoEXT kind{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, &target, part};
            one.pNext = &kind;
            one.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
            const auto undefined = [](auto *&pointer) { pointer = reinterpret_cast<std::remove_reference_t<decltype(pointer)>>(uintptr_t(0x55)); };
            one.stageCount = part == 2 || part == 4;
            if (part == 4) one.pStages = stages + 1;
            dynamic.dynamicStateCount = part == 2 ? 4 : part == 4 ? 2 : 0;
            dynamic.pDynamicStates = part == 4 ? moving + 4 : moving;
            if (part != 1) { undefined(one.pVertexInputState); undefined(one.pInputAssemblyState); }
            if (part != 2) { undefined(one.pViewportState); undefined(one.pRasterizationState); undefined(one.pTessellationState); }
            if (part != 4) undefined(one.pDepthStencilState);
            if (part != 8) undefined(one.pColorBlendState);
            if (part < 4) undefined(one.pMultisampleState);
            if (part == 1 || part == 8) { undefined(one.pStages); one.stageCount = 77; one.layout = handle<VkPipelineLayout>(0x55555); }
            parts.push_back(guest.pipeline(one));
        }
        std::array<VkPipeline, 4> list;
        for (unsigned i = 0; i < 4; ++i) list[i] = handle<VkPipeline>(parts[i]);
        VkPipelineLibraryCreateInfoKHR libraries{VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, nullptr, 4, list.data()};
        VkGraphicsPipelineCreateInfo link{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &libraries};
        link.layout = handle<VkPipelineLayout>(layout);
        link.basePipelineIndex = -1;
        const auto linked = guest.pipeline(link);
        list[2] = handle<VkPipeline>(UINT32_MAX); // no object of the guest
        uint64_t none = 0;
        assert(guest.call(RVK_CreateGraphicsPipelines, {guest.device, 0, 1, at(&link), 0, at(&none)}) < 0 && !none);
        return linked;
    }
};

/* A driver that takes its time. */
std::atomic<bool> hold, inside;
std::atomic<unsigned> destroyed, idles;
unsigned made, fences;
void pause(unsigned ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
void wait()
{
    if (!hold) return;
    inside = true;
    for (int i = 0; hold && i < 5000; ++i) pause(1);
    assert(!hold);
    inside = false;
}
constexpr uint64_t modules = 0x100000, layouts = 0x200000, pipelines = 0x300000;
template<uint64_t kind, typename H, typename Info> VkResult create(VkDevice, const Info *, const VkAllocationCallbacks *, H *out)
{
    *out = handle<H>(kind + ++made);
    return VK_SUCCESS;
}
template<typename H> void destroy(VkDevice, H, const VkAllocationCallbacks *) { assert(!inside); ++destroyed; }
VkResult graphics(VkDevice, VkPipelineCache, uint32_t count, const VkGraphicsPipelineCreateInfo *info, const VkAllocationCallbacks *, VkPipeline *out)
{
    assert(count == 1);
    uint32_t part = 15, libraries = 0;
    for (auto *next = static_cast<const VkBaseInStructure *>(info->pNext); next; next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT)
            part = reinterpret_cast<const VkGraphicsPipelineLibraryCreateInfoEXT *>(next)->flags;
        if (next->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) {
            const auto *list = reinterpret_cast<const VkPipelineLibraryCreateInfoKHR *>(next);
            libraries = list->libraryCount;
            for (uint32_t i = 0; i < libraries; ++i) assert(number(list->pLibraries[i]) > pipelines && number(list->pLibraries[i]) <= pipelines + made);
            part = 0;
        }
    }
    assert(!part == (libraries == 4));
    assert(!info->pVertexInputState == !(part & 1) && !info->pInputAssemblyState == !(part & 1));
    assert(!info->pViewportState == !(part & 2) && !info->pRasterizationState == !(part & 2) && !info->pTessellationState);
    assert(!info->pDepthStencilState == !(part & 4) && !info->pColorBlendState == !(part & 8) && !info->pMultisampleState == !(part & 12));
    assert(info->stageCount == (part == 15 ? 2u : part == 2 || part == 4) && !info->pStages == !info->stageCount);
    for (uint32_t i = 0; i < info->stageCount; ++i) assert(number(info->pStages[i].module) > modules && number(info->pStages[i].module) < layouts);
    assert(!info->layout == (part == 1 || part == 8) && (!info->layout || (number(info->layout) > layouts && number(info->layout) < pipelines)));
    wait();
    *out = handle<VkPipeline>(pipelines + ++made);
    return VK_SUCCESS;
}
VkResult compute(VkDevice, VkPipelineCache, uint32_t count, const VkComputePipelineCreateInfo *, const VkAllocationCallbacks *, VkPipeline *out)
{
    wait();
    for (uint32_t i = 0; i < count; ++i) out[i] = handle<VkPipeline>(pipelines + ++made);
    return VK_SUCCESS;
}
VkResult fence(VkDevice, const VkFenceCreateInfo *, const VkAllocationCallbacks *, VkFence *out) { *out = handle<VkFence>(0x400000 + ++fences); return VK_SUCCESS; }
VkResult idle(VkDevice) { assert(!inside); ++idles; return VK_SUCCESS; }
PFN_vkVoidFunction slowDriver(VkDevice, const char *name)
{
#define ENTRY(vk, ...) if (!std::strcmp(name, #vk)) return reinterpret_cast<PFN_vkVoidFunction>(static_cast<PFN_##vk>(__VA_ARGS__))
    ENTRY(vkCreateShaderModule, create<modules>);
    ENTRY(vkCreatePipelineLayout, create<layouts>);
    ENTRY(vkCreateGraphicsPipelines, graphics);
    ENTRY(vkCreateComputePipelines, compute);
    ENTRY(vkDestroyShaderModule, destroy);
    ENTRY(vkDestroyPipelineLayout, destroy);
    ENTRY(vkDestroyPipeline, destroy);
    ENTRY(vkCreateFence, fence);
    ENTRY(vkDestroyFence, destroy);
    ENTRY(vkDeviceWaitIdle, idle);
#undef ENTRY
    return nullptr;
}
VkResult cardExtensions(VkPhysicalDevice, const char *, uint32_t *count, VkExtensionProperties *out)
{
    if (out) { out[0] = {VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME, 1}; if (*count > 1) out[1] = {VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME, 1}; }
    else *count = 2;
    return VK_SUCCESS;
}
VkResult halfExtensions(VkPhysicalDevice card, const char *layer, uint32_t *count, VkExtensionProperties *out)
{
    const auto result = cardExtensions(card, layer, count, out);
    *count = 1;
    return result;
}
void cardFeatures(VkPhysicalDevice, VkPhysicalDeviceFeatures2 *out)
{
    for (auto *next = reinterpret_cast<VkBaseOutStructure *>(out); next; next = next->pNext)
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT)
            reinterpret_cast<VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT *>(next)->graphicsPipelineLibrary = VK_TRUE;
}
void cardProperties(VkPhysicalDevice, VkPhysicalDeviceProperties2 *out)
{
    static_cast<VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT *>(out->pNext)->graphicsPipelineLibraryFastLinking = VK_TRUE;
}
PFN_vkVoidFunction instanceFunction(VkInstance, const char *name)
{
    return std::strcmp(name, "vkGetPhysicalDeviceProperties2") ? nullptr : reinterpret_cast<PFN_vkVoidFunction>(cardProperties);
}

void whileTheDriverWorks()
{
    VkDeviceCreateInfo none{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    for (bool all : {false, true}) { // without its other half the extension is not there
        ReadyLinuxFeatures some;
        some.libraries = true;
        auto device = none;
        assert(!some.prepare({}, all ? cardExtensions : halfExtensions, cardFeatures, device) && some.libraries == all);
        assert(some.supports(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) == all && device.enabledExtensionCount == (all ? 2u : 0u));
    }
    ReadyLinuxFeatures profile;
    profile.libraries = true;
    assert(!profile.prepare({}, cardExtensions, cardFeatures, none));
    ReadyLinuxTransfer card{};
    card.device = handle<VkDevice>(0x71);
    card.queue = handle<VkQueue>(0x72);
    card.resolve = slowDriver;
    auto state = std::make_unique<ReadyLinuxVulkan>(handle<VkInstance>(0x70), instanceFunction, handle<VkPhysicalDevice>(0x73), card,
        [](auto work) { return work(); }, nullptr, &profile);
    Guest guest{*state};
    guest.open();
    Triangle triangle(guest);
    const auto whole = triangle.build(true), linked = triangle.build(false);
    assert(whole != linked);

    const auto during = [&](auto make, auto finish) {
        hold = true;
        std::thread maker(make);
        while (!inside) pause(1);
        // Everybody else goes on: a fence here, a picture in a game.
        const VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        assert(guest.make(RVK_CreateFence, info) && inside);
        std::atomic<bool> gone{false};
        std::thread nothing([&] { // no object, so nothing to wait for
            for (const auto op : {RVK_DestroyPipeline, RVK_DestroyShaderModule, RVK_DestroyPipelineLayout, RVK_DestroyRenderPass, RVK_DestroyPipelineCache})
                assert(guest.call(op, {guest.device, 0}) == VK_SUCCESS);
            gone = true;
        });
        for (int i = 0; !gone && i < 2000; ++i) pause(1);
        assert(gone && inside);
        nothing.join();
        finish();
        maker.join();
    };
    // Whoever destroys what the driver works with has to wait. Another object goes at once.
    const auto late = [&](uint32_t op, uint64_t object) {
        return [&, op, object] {
            const VkShaderModuleCreateInfo code{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(vertexCode), vertexCode};
            const auto before = destroyed.load();
            std::atomic<bool> done{false};
            std::thread breaker([&] { assert(guest.call(op, {guest.device, object}) == VK_SUCCESS); done = true; });
            pause(30);
            assert(!done && destroyed == before && inside);
            (void)guest.make(RVK_CreateShaderModule, code); // the one that waits holds nobody up either
            assert(inside);
            hold = false;
            breaker.join();
            assert(destroyed == before + 1);
        };
    };
    during([&] { triangle.build(true); }, [&] { hold = false; });
    during([&] { triangle.build(true); }, late(RVK_DestroyShaderModule, triangle.fragment));
    Triangle second(guest);
    VkComputePipelineCreateInfo work{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    work.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, handle<VkShaderModule>(second.vertex), "main", nullptr};
    work.layout = handle<VkPipelineLayout>(second.layout);
    uint64_t made = 0;
    const auto dispatch = [&] { assert(guest.call(RVK_CreateComputePipelines, {guest.device, 0, 1, at(&work), 0, at(&made)}) == VK_SUCCESS && made); };
    during(dispatch, late(RVK_DestroyPipelineLayout, second.layout));
    Triangle third(guest);
    work.layout = handle<VkPipelineLayout>(third.layout);
    const auto before = idles.load();
    during(dispatch, [&] {
        std::thread closer([&] { assert(guest.call(RVK_DestroyDevice, {guest.device}) == VK_SUCCESS); });
        pause(30);
        assert(idles == before && inside);
        hold = false;
        closer.join();
    });
    assert(idles == before + 1 && !state->statistics().outstanding);
    std::printf("PIPELINE_BUILD parts=4 lock=free destroy=waits\n");
}

/* The picture. */
constexpr uint32_t side = 64;
std::vector<uint32_t> paint(const Guest &guest, bool whole, const VkPhysicalDeviceMemoryProperties &types)
{
    Triangle triangle(guest);
    const auto pipeline = triangle.build(whole);
    const auto back = [&](uint64_t object, uint32_t op, uint32_t bind, VkMemoryPropertyFlags wanted) {
        VkMemoryRequirements needs{};
        assert(guest.call(op, {guest.device, object, at(&needs)}) == VK_SUCCESS);
        VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size};
        while (!(needs.memoryTypeBits >> info.memoryTypeIndex & 1) || (types.memoryTypes[info.memoryTypeIndex].propertyFlags & wanted) != wanted)
            assert(++info.memoryTypeIndex < types.memoryTypeCount);
        const auto id = guest.make(RVK_AllocateMemory, info);
        assert(guest.call(bind, {guest.device, object, id, 0}) == VK_SUCCESS);
        return id;
    };
    constexpr auto visible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkImageCreateInfo picture{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    picture.imageType = VK_IMAGE_TYPE_2D;
    picture.format = VK_FORMAT_R8G8B8A8_UNORM;
    picture.extent = {side, side, 1};
    picture.mipLevels = picture.arrayLayers = 1;
    picture.samples = VK_SAMPLE_COUNT_1_BIT;
    picture.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const auto image = guest.make(RVK_CreateImage, picture);
    back(image, RVK_GetImageMemoryRequirements, RVK_BindImageMemory, 0);
    VkImageViewCreateInfo look{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    look.image = handle<VkImage>(image);
    look.viewType = VK_IMAGE_VIEW_TYPE_2D;
    look.format = picture.format;
    look.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    const auto view = guest.make(RVK_CreateImageView, look);
    VkBufferCreateInfo room{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    room.size = side * side * 4;
    room.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    const auto corners = guest.make(RVK_CreateBuffer, room), result = guest.make(RVK_CreateBuffer, room);
    std::vector<uint32_t> pixels(side * side), points(side * side);
    const float triangleAt[] = {-0.9f, -0.8f, 1, 0, 0.7f, -0.3f, 0, 1, -0.2f, 0.9f, 0.5f, 0.5f};
    assert(guest.call(RVK_MapMemory, {guest.device, back(corners, RVK_GetBufferMemoryRequirements, RVK_BindBufferMemory, visible), 0, room.size, 0, at(points.data())}) == VK_SUCCESS);
    std::memcpy(points.data(), triangleAt, sizeof(triangleAt));
    assert(guest.call(RVK_MapMemory, {guest.device, back(result, RVK_GetBufferMemoryRequirements, RVK_BindBufferMemory, visible), 0, room.size, 0, at(pixels.data())}) == VK_SUCCESS);

    const auto pool = guest.make(RVK_CreateCommandPool, VkCommandPoolCreateInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO});
    VkCommandBufferAllocateInfo buffers{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, handle<VkCommandPool>(pool), VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    uint64_t cmd = 0;
    assert(guest.call(RVK_AllocateCommandBuffers, {guest.device, at(&buffers), at(&cmd)}) == VK_SUCCESS);
    const auto say = [&](uint32_t op, auto... args) { assert(guest.call(op, {cmd, uint64_t(args)...}) == VK_SUCCESS); };
    const VkCommandBufferBeginInfo start{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    say(RVK_BeginCommandBuffer, at(&start));
    const auto turn = [&](VkImageLayout from, VkImageLayout to) {
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            from, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, handle<VkImage>(image), look.subresourceRange};
        say(RVK_CmdPipelineBarrier, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, at(&barrier));
    };
    turn(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = handle<VkImageView>(view);
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.clearValue.color = {{0, 0, 1, 1}};
    VkRenderingInfo pass{VK_STRUCTURE_TYPE_RENDERING_INFO};
    pass.renderArea = {{0, 0}, {side, side}};
    pass.layerCount = pass.colorAttachmentCount = 1;
    pass.pColorAttachments = &color;
    say(RVK_CmdBeginRendering, at(&pass));
    say(RVK_CmdBindPipeline, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    const VkViewport viewport{0, 0, side, side, 0, 1};
    say(RVK_CmdSetViewportWithCount, 1, at(&viewport));
    say(RVK_CmdSetScissorWithCount, 1, at(&pass.renderArea));
    say(RVK_CmdSetCullMode, VK_CULL_MODE_NONE);
    say(RVK_CmdSetFrontFace, VK_FRONT_FACE_CLOCKWISE);
    say(RVK_CmdSetDepthTestEnable, VK_FALSE);
    say(RVK_CmdSetDepthWriteEnable, VK_FALSE);
    const float factor[] = {1, 0.5f, 1, 1};
    say(RVK_CmdPushConstants, triangle.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, at(factor));
    const uint64_t offset = 0;
    say(RVK_CmdBindVertexBuffers, 0, 1, at(&corners), at(&offset), 0, 0);
    say(RVK_CmdDraw, 3, 1, 0, 0);
    say(RVK_CmdEndRendering);
    turn(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = picture.extent;
    say(RVK_CmdCopyImageToBuffer, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, result, 1, at(&copy));
    say(RVK_EndCommandBuffer);
    const auto done = guest.make(RVK_CreateFence, VkFenceCreateInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO});
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = reinterpret_cast<const VkCommandBuffer *>(&cmd);
    assert(guest.call(RVK_QueueSubmit, {guest.queue, 1, at(&submit), done}) == VK_SUCCESS);
    assert(guest.call(RVK_WaitForFences, {guest.device, 1, at(&done), 1, UINT64_MAX}) == VK_SUCCESS);
    for (const auto part : triangle.parts) assert(guest.call(RVK_DestroyPipeline, {guest.device, part}) == VK_SUCCESS);
    return pixels;
}

void samePicture(const char *path)
{
    void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!library) { std::fprintf(stderr, "%s\n", dlerror()); assert(library); }
    auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr"));
    if (!get) get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vk_icdGetInstanceProcAddr"));
    VkInstance instance{};
#define LOAD(name) const auto name = reinterpret_cast<PFN_##name>(get(instance, #name)); assert(name)
    LOAD(vkCreateInstance);
    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.apiVersion = VK_API_VERSION_1_3;
    const VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &application};
    assert(vkCreateInstance(&info, nullptr, &instance) == VK_SUCCESS);
    LOAD(vkEnumeratePhysicalDevices); LOAD(vkEnumerateDeviceExtensionProperties); LOAD(vkGetPhysicalDeviceFeatures2);
    LOAD(vkGetPhysicalDeviceMemoryProperties); LOAD(vkCreateDevice); LOAD(vkGetDeviceProcAddr); LOAD(vkGetDeviceQueue); LOAD(vkDestroyDevice);
#undef LOAD
    VkPhysicalDevice physical{};
    uint32_t count = 1;
    assert(vkEnumeratePhysicalDevices(instance, &count, &physical) >= 0 && count == 1);
    const float priority = 1;
    const VkDeviceQueueCreateInfo family{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &priority};
    VkDeviceCreateInfo create{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    create.queueCreateInfoCount = 1;
    create.pQueueCreateInfos = &family;
    ReadyLinuxFeatures profile;
    profile.libraries = true;
    assert(profile.prepare(physical, vkEnumerateDeviceExtensionProperties, vkGetPhysicalDeviceFeatures2, create) == VK_SUCCESS && profile.libraries);
    ReadyLinuxTransfer card{};
    assert(vkCreateDevice(physical, &create, nullptr, &card.device) == VK_SUCCESS);
    card.resolve = vkGetDeviceProcAddr;
    vkGetDeviceQueue(card.device, 0, 0, &card.queue);
    vkGetPhysicalDeviceMemoryProperties(physical, &card.memory);
    {
        ReadyLinuxVulkan state(instance, get, physical, card, [](auto work) { return work(); }, nullptr, &profile);
        Guest guest{state};
        guest.open();
        const auto whole = paint(guest, true, card.memory), linked = paint(guest, false, card.memory);
        size_t drawn = 0;
        for (const auto pixel : whole) drawn += pixel != 0xffff0000;
        assert(drawn > side * side / 8 && drawn < side * side / 2 && whole.front() == 0xffff0000);
        assert(whole == linked && state.statistics().failures == 1); // the library that is no object
        std::printf("PIPELINE_BUILD picture=same drawn=%zu\n", drawn);
        assert(guest.call(RVK_DestroyDevice, {guest.device}) == VK_SUCCESS);
    }
    vkDestroyDevice(card.device, nullptr);
}
}

int main(int argc, char **argv)
{
    whileTheDriverWorks();
    if (argc > 1) samePicture(argv[1]);
}
