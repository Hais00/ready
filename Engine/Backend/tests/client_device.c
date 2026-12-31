/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * A logical device that belongs to this process. The process records and
 * submits. It checks every byte that the GPU wrote. */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "path_bench.h"
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "client_triangle_vert.h"
#include "client_triangle_frag.h"

enum { BYTES = 65536, ROUNDS = 32, SIDE = 64, FRAMES = 120 };
extern uint64_t rk_elf_requests(void);
extern int rk_elf_stage(unsigned wait, unsigned announce);
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

#define STEP(expr) do { \
    r = (expr); \
    if (r) { printf("CLIENT_STEP role=%u line=%d result=%d\n", role, __LINE__, r); goto done; } \
} while (0)

/* A second formulation of the triangle, in integers and for every pixel. */
static bool drawn(const volatile uint32_t *image, int shift, bool red)
{
    const int x[3] = {16 + 2 * shift, 112 + 2 * shift, 64 + 2 * shift}, y[3] = {16, 16, 112};
    for (int j = 0; j < SIDE * SIDE; ++j) {
        const int px = 2 * (j % SIDE) + 1, py = 2 * (j / SIDE) + 1;
        bool inside = true;
        for (int i = 0; i < 3; ++i) {
            const int k = (i + 1) % 3;
            inside &= (x[k] - x[i]) * (py - y[i]) > (y[k] - y[i]) * (px - x[i]);
        }
        if (image[j] != (inside ? red ? 0xff00ffffu : 0xff00ff00u : 0xff000000u)) return false;
    }
    return true;
}

typedef struct {
    PFN_vkGetDeviceProcAddr get;
    VkDevice device;
    VkQueue queue;
    VkCommandBuffer command;
    VkFence fence;
    VkBuffer readback; /* system memory, mapped at pixels */
    volatile uint32_t *pixels;
    const VkPhysicalDeviceMemoryProperties *heaps;
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
    VkRenderPass pass;
    VkFramebuffer target;
    VkPipelineLayout layout;
    VkPipeline pipeline;
    VkShaderModule shaders[2];
} Scene;
#define SCENE(name) PFN_vk##name name = (PFN_vk##name)s->get(s->device, "vk" #name)
#define TRY(expr) do { VkResult r = (expr); if (r) { printf("CLIENT_STEP role=%u line=%d result=%d\n", role, __LINE__, r); return false; } } while (0)

static bool scene_open(Scene *s, unsigned role)
{
    SCENE(CreateImage); SCENE(GetImageMemoryRequirements); SCENE(AllocateMemory); SCENE(BindImageMemory);
    SCENE(CreateImageView); SCENE(CreateRenderPass); SCENE(CreateFramebuffer); SCENE(CreateShaderModule);
    SCENE(CreatePipelineLayout); SCENE(CreateGraphicsPipelines);
    const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    const VkImageCreateInfo image = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = format, .extent = {SIDE, SIDE, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    TRY(CreateImage(s->device, &image, NULL, &s->image));
    VkMemoryRequirements need;
    GetImageMemoryRequirements(s->device, s->image, &need);
    uint32_t type = 0;
    while (type < s->heaps->memoryTypeCount && !((need.memoryTypeBits >> type & 1) &&
           (s->heaps->memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))) ++type;
    const VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size,
                                           .memoryTypeIndex = type};
    TRY(AllocateMemory(s->device, &allocate, NULL, &s->memory));
    TRY(BindImageMemory(s->device, s->image, s->memory, 0));
    const VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = s->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    TRY(CreateImageView(s->device, &view, NULL, &s->view));
    const VkAttachmentDescription attachment = {.format = format, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
    const VkAttachmentReference color = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
                                          .pColorAttachments = &color};
    const VkSubpassDependency after = {.srcSubpass = 0, .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
    const VkRenderPassCreateInfo pass = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1,
        .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass, .dependencyCount = 1, .pDependencies = &after};
    TRY(CreateRenderPass(s->device, &pass, NULL, &s->pass));
    const VkFramebufferCreateInfo target = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = s->pass,
        .attachmentCount = 1, .pAttachments = &s->view, .width = SIDE, .height = SIDE, .layers = 1};
    TRY(CreateFramebuffer(s->device, &target, NULL, &s->target));
    const VkShaderModuleCreateInfo code[2] = {
        {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(client_triangle_vert), .pCode = client_triangle_vert},
        {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(client_triangle_frag), .pCode = client_triangle_frag}};
    for (unsigned i = 0; i < 2; ++i) TRY(CreateShaderModule(s->device, &code[i], NULL, &s->shaders[i]));
    const VkPushConstantRange constants = {VK_SHADER_STAGE_VERTEX_BIT, 0, 8};
    const VkPipelineLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &constants};
    TRY(CreatePipelineLayout(s->device, &layout, NULL, &s->layout));
    const VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s->shaders[0], .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = s->shaders[1], .pName = "main"}};
    const VkPipelineVertexInputStateCreateInfo input = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkPipelineInputAssemblyStateCreateInfo assembly = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    const VkViewport viewport = {0, 0, SIDE, SIDE, 0, 1};
    const VkRect2D area = {{0, 0}, {SIDE, SIDE}};
    const VkPipelineViewportStateCreateInfo window = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &area};
    const VkPipelineRasterizationStateCreateInfo raster = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1};
    const VkPipelineMultisampleStateCreateInfo samples = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    const VkPipelineColorBlendAttachmentState write = {.colorWriteMask = 15};
    const VkPipelineColorBlendStateCreateInfo blend = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &write};
    const VkGraphicsPipelineCreateInfo pipeline = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2,
        .pStages = stages, .pVertexInputState = &input, .pInputAssemblyState = &assembly, .pViewportState = &window,
        .pRasterizationState = &raster, .pMultisampleState = &samples, .pColorBlendState = &blend, .layout = s->layout,
        .renderPass = s->pass};
    TRY(CreateGraphicsPipelines(s->device, VK_NULL_HANDLE, 1, &pipeline, NULL, &s->pipeline));
    return true;
}

static void scene_close(Scene *s)
{
    SCENE(DestroyPipeline); SCENE(DestroyPipelineLayout); SCENE(DestroyShaderModule); SCENE(DestroyFramebuffer);
    SCENE(DestroyRenderPass); SCENE(DestroyImageView); SCENE(DestroyImage); SCENE(FreeMemory);
    if (s->pipeline) DestroyPipeline(s->device, s->pipeline, NULL);
    if (s->layout) DestroyPipelineLayout(s->device, s->layout, NULL);
    for (unsigned i = 0; i < 2; ++i) if (s->shaders[i]) DestroyShaderModule(s->device, s->shaders[i], NULL);
    if (s->target) DestroyFramebuffer(s->device, s->target, NULL);
    if (s->pass) DestroyRenderPass(s->device, s->pass, NULL);
    if (s->view) DestroyImageView(s->device, s->view, NULL);
    if (s->image) DestroyImage(s->device, s->image, NULL);
    if (s->memory) FreeMemory(s->device, s->memory, NULL);
}

/* One draw, one copy and one submit a frame. Every pixel is checked. */
static bool frames(Scene *s, unsigned role, unsigned phase)
{
    SCENE(BeginCommandBuffer); SCENE(EndCommandBuffer); SCENE(CmdBeginRenderPass); SCENE(CmdEndRenderPass);
    SCENE(CmdBindPipeline); SCENE(CmdPushConstants); SCENE(CmdDraw); SCENE(CmdCopyImageToBuffer); SCENE(CmdPipelineBarrier);
    SCENE(QueueSubmit); SCENE(WaitForFences); SCENE(ResetFences);
    const bool red = role != 0;
    const uint64_t asked = rk_elf_requests(), began = now();
    for (unsigned n = 0; n < FRAMES; ++n) {
        const int shift = (int)((n + role * 5 + phase * 3) % 13) - 6;
        memset((void *)s->pixels, 0, SIDE * SIDE * 4);
        const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        TRY(BeginCommandBuffer(s->command, &begin));
        const VkClearValue black = {.color = {.float32 = {0, 0, 0, 1}}};
        const VkRenderPassBeginInfo pass = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = s->pass,
            .framebuffer = s->target, .renderArea = {{0, 0}, {SIDE, SIDE}}, .clearValueCount = 1, .pClearValues = &black};
        CmdBeginRenderPass(s->command, &pass, VK_SUBPASS_CONTENTS_INLINE);
        CmdBindPipeline(s->command, VK_PIPELINE_BIND_POINT_GRAPHICS, s->pipeline);
        const float constants[2] = {(float)shift, red ? 1.0f : 0.0f};
        CmdPushConstants(s->command, s->layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(constants), constants);
        CmdDraw(s->command, 3, 1, 0, 0);
        CmdEndRenderPass(s->command);
        const VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {SIDE, SIDE, 1}};
        CmdCopyImageToBuffer(s->command, s->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->readback, 1, &copy);
        const VkMemoryBarrier ready = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
        CmdPipelineBarrier(s->command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &ready, 0, NULL, 0, NULL);
        TRY(EndCommandBuffer(s->command));
        const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &s->command};
        TRY(QueueSubmit(s->queue, 1, &submit, s->fence));
        TRY(WaitForFences(s->device, 1, &s->fence, VK_TRUE, 5000000000ull));
        TRY(ResetFences(s->device, 1, &s->fence));
        if (!drawn(s->pixels, shift, red)) { printf("CLIENT_PIXELS role=%u phase=%u frame=%u\n", role, phase, n); return false; }
    }
    const uint64_t ended = now();
    printf("CLIENT_FRAMES role=%u phase=%u frames=%u pixels=%u began=%llu ended=%llu requests=%llu\n", role, phase, FRAMES,
           FRAMES * SIDE * SIDE, began, ended, rk_elf_requests() - asked);
    return true;
}

/* Role 0 leaves after its first frames. Role 1 goes on without it, then beside
 * role 2, which is role 0 started again. */
static bool show(Scene *s, unsigned role)
{
    if (!scene_open(s, role)) return false;
    if (role == 2) return !rk_elf_stage(0, 3) && frames(s, role, 2);
    if (role ? rk_elf_stage(0, 1) : rk_elf_stage(1, 0)) return false; /* start together */
    if (!frames(s, role, 0)) return false;
    return role == 0 || (!rk_elf_stage(2, 0) && frames(s, role, 1) && !rk_elf_stage(3, 0) && frames(s, role, 2));
}

/* 0 when the copies match, or the stage that failed. Everything is torn down. */
int rk_client_device(PFN_vkGetInstanceProcAddr get, VkInstance instance, unsigned role)
{
#define INSTANCE(name) PFN_vk##name name = (PFN_vk##name)get(instance, "vk" #name)
#define DEVICE(name) PFN_vk##name name = (PFN_vk##name)GetDeviceProcAddr(device, "vk" #name)
    INSTANCE(EnumeratePhysicalDevices);
    INSTANCE(GetPhysicalDeviceProperties);
    INSTANCE(GetPhysicalDeviceQueueFamilyProperties);
    INSTANCE(GetPhysicalDeviceMemoryProperties);
    INSTANCE(CreateDevice);
    INSTANCE(GetDeviceProcAddr);
    if (!EnumeratePhysicalDevices || !GetPhysicalDeviceProperties || !GetPhysicalDeviceQueueFamilyProperties ||
        !GetPhysicalDeviceMemoryProperties || !CreateDevice || !GetDeviceProcAddr) return 1;
    uint32_t count = 1;
    VkPhysicalDevice gpu = NULL;
    VkResult r = EnumeratePhysicalDevices(instance, &count, &gpu);
    if (r < 0 || count != 1 || !gpu) return 2;
    /* A driver that never returns ends this process, not the owner. Its Linux
     * task then closes the RM files, which retires the channels. */
    alarm(80);
    VkPhysicalDeviceProperties props;
    GetPhysicalDeviceProperties(gpu, &props);
    VkQueueFamilyProperties families[16];
    count = 16;
    GetPhysicalDeviceQueueFamilyProperties(gpu, &count, families);
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < count && family == UINT32_MAX; ++i)
        if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) family = i;
    printf("CLIENT_GPU role=%u vendor=%u device=%u type=%d driver=%u families=%u graphics=%u\n", role, props.vendorID,
           props.deviceID, props.deviceType, props.driverVersion, count, family);
    if (family == UINT32_MAX) return 3;
    const float priority = 1;
    const VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info};
    VkDevice device = NULL;
    r = CreateDevice(gpu, &device_info, NULL, &device);
    printf("CLIENT_DEVICE role=%u result=%d created=%d\n", role, r, device != NULL);
    if (r || !device) return 4;
    DEVICE(DestroyDevice); DEVICE(GetDeviceQueue); DEVICE(CreateBuffer); DEVICE(DestroyBuffer);
    DEVICE(GetBufferMemoryRequirements); DEVICE(AllocateMemory); DEVICE(FreeMemory); DEVICE(BindBufferMemory);
    DEVICE(MapMemory); DEVICE(CreateCommandPool); DEVICE(DestroyCommandPool); DEVICE(AllocateCommandBuffers);
    DEVICE(BeginCommandBuffer); DEVICE(EndCommandBuffer); DEVICE(CmdFillBuffer); DEVICE(CmdCopyBuffer);
    DEVICE(CmdPipelineBarrier); DEVICE(CreateFence); DEVICE(DestroyFence); DEVICE(ResetFences); DEVICE(WaitForFences);
    DEVICE(QueueSubmit); DEVICE(DeviceWaitIdle);
    VkBuffer buffer[2] = {0};
    VkDeviceMemory memory[2] = {0};
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    int stage = 5;
    uint64_t bytes = 0, began = 0, spent = 0, asked = 0;
    unsigned rounds = 0;
    VkPhysicalDeviceMemoryProperties heaps;
    GetPhysicalDeviceMemoryProperties(gpu, &heaps);
    volatile uint32_t *seen = NULL;
    for (unsigned i = 0; i < 2; ++i) {
        const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = BYTES,
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        STEP(CreateBuffer(device, &info, NULL, &buffer[i]));
        VkMemoryRequirements need;
        GetBufferMemoryRequirements(device, buffer[i], &need);
        /* First the GPU's own memory, then system memory for the readback. */
        const VkMemoryPropertyFlags want = i ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT :
                                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        uint32_t type = UINT32_MAX;
        for (uint32_t t = 0; t < heaps.memoryTypeCount && type == UINT32_MAX; ++t) {
            const VkMemoryPropertyFlags has = heaps.memoryTypes[t].propertyFlags;
            if ((need.memoryTypeBits >> t & 1) && (has & want) == want &&
                !(has & (i ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT : VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))) type = t;
        }
        if (type == UINT32_MAX) goto done;
        const VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = need.size, .memoryTypeIndex = type};
        STEP(AllocateMemory(device, &allocate, NULL, &memory[i]));
        STEP(BindBufferMemory(device, buffer[i], memory[i], 0));
    }
    stage = 6;
    STEP(MapMemory(device, memory[1], 0, VK_WHOLE_SIZE, 0, (void **)&seen));
    const VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family};
    STEP(CreateCommandPool(device, &pool_info, NULL, &pool));
    const VkCommandBufferAllocateInfo command_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer command;
    STEP(AllocateCommandBuffers(device, &command_info, &command));
    const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    STEP(CreateFence(device, &fence_info, NULL, &fence));
    VkQueue queue;
    GetDeviceQueue(device, family, 0, &queue);
    stage = 7;
    began = now();
    asked = rk_elf_requests();
    for (; rounds < ROUNDS; ++rounds) {
        /* Not shared by the two processes and not repeated between rounds. */
        const uint32_t word = 0x5a000000u | role << 16 | (rounds * 2654435761u >> 16);
        memset((void *)seen, 0, BYTES);
        const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        STEP(BeginCommandBuffer(command, &begin));
        CmdFillBuffer(command, buffer[0], 0, BYTES, word);
        const VkMemoryBarrier filled = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
        CmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &filled,
                           0, NULL, 0, NULL);
        const VkBufferCopy region = {.size = BYTES};
        CmdCopyBuffer(command, buffer[0], buffer[1], 1, &region);
        const VkMemoryBarrier copied = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
        CmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &copied,
                           0, NULL, 0, NULL);
        STEP(EndCommandBuffer(command));
        const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &command};
        STEP(QueueSubmit(queue, 1, &submit, fence));
        if (!rounds) printf("CLIENT_SUBMIT role=%u first=1\n", role);
        STEP(WaitForFences(device, 1, &fence, VK_TRUE, 5000000000ull));
        STEP(ResetFences(device, 1, &fence));
        for (unsigned i = 0; i < BYTES / 4; ++i) if (seen[i] != word) {
            printf("CLIENT_MISMATCH role=%u round=%u at=%u expected=%u observed=%u\n", role, rounds, i, word, seen[i]);
            goto done;
        }
        bytes += BYTES;
    }
    spent = now() - began;
    asked = rk_elf_requests() - asked;
    stage = 8;
    Scene scene = {.get = GetDeviceProcAddr, .device = device, .queue = queue, .command = command, .fence = fence,
                   .readback = buffer[1], .pixels = seen, .heaps = &heaps};
    if (show(&scene, role)) stage = 0;
    (void)DeviceWaitIdle(device);
    scene_close(&scene);
done:
    printf("CLIENT_COPY role=%u stage=%d rounds=%u bytes=%llu ns=%llu began=%llu requests=%llu\n", role, stage, rounds,
           bytes, spent, began, asked);
    (void)DeviceWaitIdle(device);
    if (fence) DestroyFence(device, fence, NULL);
    if (pool) DestroyCommandPool(device, pool, NULL);
    for (unsigned i = 0; i < 2; ++i) {
        if (buffer[i]) DestroyBuffer(device, buffer[i], NULL);
        if (memory[i]) FreeMemory(device, memory[i], NULL);
    }
    DestroyDevice(device, NULL);
    printf("CLIENT_CLOSED role=%u\n", role);
    alarm(0);
    return stage;
}

/* Both clients exist before the second half, and neither waits inside it. */
static void pair_ready(int member)
{
    if (member ? rk_elf_stage(2, 0) || rk_elf_stage(0, 3) : rk_elf_stage(0, 2) || rk_elf_stage(3, 0)) _exit(90);
}

/* Role 0 measures alone, then both put the kernel under pressure together. */
int rk_client_path_bench(PFN_vkGetInstanceProcAddr get, unsigned role)
{
    alarm(85);
    const int out = dup(STDOUT_FILENO), errors = dup(STDERR_FILENO), none = open("/dev/null", O_WRONLY);
    PathBench b = {.get = get, .path = "isolated", .out = out, .requests = rk_elf_requests, .owner = getppid(), .member = -1};
    extern bool rk_quiet;
    rk_quiet = true;
    fflush(NULL);
    dup2(none, STDOUT_FILENO);
    dup2(none, STDERR_FILENO);
    int rc = role ? rk_elf_stage(1, 0) : rk_path_bench(&b);
    if (!role && rk_elf_stage(0, 1)) rc = 91;
    if (!rc) {
        b.pair = true;
        b.member = (int)role;
        b.together = pair_ready;
        rc = rk_path_bench(&b);
    }
    fflush(NULL);
    dup2(out, STDOUT_FILENO);
    dup2(errors, STDERR_FILENO);
    close(out);
    close(errors);
    close(none);
    alarm(0);
    return rc;
}
