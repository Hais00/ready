// SPDX-License-Identifier: GPL-3.0-only
// Win64 application using Wine's Vulkan loader. All image creation, draw
// commands and pixel checks originate in this program.
#define VK_NO_PROTOTYPES
#ifndef READY_LOCAL_DARWIN
#include <windows.h>
#else
#include <unistd.h>
#endif
#include <vulkan/vulkan_core.h>
#ifdef READY_PRESENT
#include <vulkan/vulkan_win32.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ReadyTriangle.h"
#if defined(READY_LOCAL_RENDER) && !defined(READY_LOCAL_WINE_ARM)
#include "ReadyLocalVulkan.h"
#ifdef READY_LOCAL_DARWIN
extern VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance, const char *);
#else
#include "ReadyLocalFrameThunk.h"
__attribute__((sysv_abi)) void local_output(struct ReadyLinuxMessage *data);
asm(".text\n.globl local_output\nlocal_output:\n.byte 0x0f,0x3f\n.byte " READY_LOCAL_FRAME_ASM "\n");
static int publish(const void *rgba, unsigned w, unsigned h, unsigned stride, uint64_t frame)
{
    struct ReadyLinuxMessage call = {.size = sizeof(call), .operation = READY_LOCAL_FRAME, .status = -1,
                                     .args = {(uintptr_t)rgba, w, h, stride, frame}};
    local_output(&call);
    return call.status;
}
#endif
#endif

#define REQUIRE(test) do { if (!(test)) { fprintf(stderr, "triangle check line %d: %s\n", __LINE__, #test); return 1; } } while (0)
#define VK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { fprintf(stderr, "triangle Vulkan line %d: %d\n", __LINE__, r); return 2; } } while (0)
#define INSTANCE(name) PFN_##name name = (PFN_##name)resolve(instance, #name); REQUIRE(name)
#define DEVICE(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(device, #name); REQUIRE(name)
enum { side = 64, pixels = side * side };

static uint32_t type_index(const VkPhysicalDeviceMemoryProperties *properties,
                           const VkMemoryRequirements *req, VkMemoryPropertyFlags flags)
{
    for (uint32_t i = 0; i < properties->memoryTypeCount; ++i)
        if ((req->memoryTypeBits & (1u << i)) && (properties->memoryTypes[i].propertyFlags & flags) == flags) return i;
    return UINT32_MAX;
}

#ifdef READY_LOCAL_DARWIN
int ready_triangle(unsigned role, unsigned frames, unsigned draws)
#elif defined(READY_LOCAL_RENDER)
int main(int argc, char **argv)
#else
int main(void)
#endif
{
#ifndef READY_LOCAL_RENDER
    const unsigned frames = 120;
#else
#ifndef READY_LOCAL_DARWIN
    REQUIRE(argc == 4);
    const unsigned role = (unsigned)strtoul(argv[1], NULL, 10);
    const unsigned frames = (unsigned)strtoul(argv[2], NULL, 10);
    const unsigned draws = (unsigned)strtoul(argv[3], NULL, 10);
#endif
    REQUIRE(role < 2 && frames && draws && draws <= 4096);
#endif
#ifdef READY_PRESENT
#ifdef READY_HUD_KMS
    SetProcessDPIAware();
    int width = GetSystemMetrics(SM_CXSCREEN), height = GetSystemMetrics(SM_CYSCREEN);
#else
    int width = 640, height = 360;
#endif
    HWND window = CreateWindowA("STATIC", "Ready Vulkan", WS_POPUP | WS_VISIBLE,
                                0, 0, width, height, NULL, NULL, GetModuleHandleW(NULL), NULL);
    REQUIRE(window);
#endif
#ifdef READY_LOCAL_DARWIN
    PFN_vkGetInstanceProcAddr resolve = vkGetInstanceProcAddr;
#else
    HMODULE loader = LoadLibraryW(L"vulkan-1.dll");
    REQUIRE(loader);
    PFN_vkGetInstanceProcAddr resolve = (PFN_vkGetInstanceProcAddr)GetProcAddress(loader, "vkGetInstanceProcAddr");
#endif
    REQUIRE(resolve);
    VkInstance instance = VK_NULL_HANDLE;
    INSTANCE(vkCreateInstance);
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "Ready triangle",
                             .apiVersion = VK_API_VERSION_1_0};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
#ifdef READY_PRESENT
    const char *extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    INSTANCE(vkEnumerateInstanceExtensionProperties);
    uint32_t advertised = 0;
    VK(vkEnumerateInstanceExtensionProperties(NULL, &advertised, NULL));
    VkExtensionProperties *propsList = calloc(advertised, sizeof(*propsList));
    REQUIRE(propsList);
    VK(vkEnumerateInstanceExtensionProperties(NULL, &advertised, propsList));
    for (unsigned i = 0; i < 2; ++i) {
        int found = 0;
        for (unsigned n = 0; n < advertised; ++n)
            if (!strcmp(extensions[i], propsList[n].extensionName)) found = 1;
        printf("READY_WIN64_SURFACE extension=%s available=%d\n", extensions[i], found);
    }
    fflush(stdout);
    free(propsList);
    ci.enabledExtensionCount = 2;
    ci.ppEnabledExtensionNames = extensions;
#endif
    VK(vkCreateInstance(&ci, NULL, &instance));
    INSTANCE(vkDestroyInstance);
    INSTANCE(vkEnumeratePhysicalDevices);
    INSTANCE(vkGetPhysicalDeviceProperties);
    INSTANCE(vkGetPhysicalDeviceMemoryProperties);
    INSTANCE(vkGetPhysicalDeviceQueueFamilyProperties);
    INSTANCE(vkCreateDevice);
    INSTANCE(vkGetDeviceProcAddr);
    uint32_t count = 0;
    VkPhysicalDevice physical;
    VK(vkEnumeratePhysicalDevices(instance, &count, NULL));
    REQUIRE(count == 1);
    VK(vkEnumeratePhysicalDevices(instance, &count, &physical));
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceProperties(physical, &props);
#ifdef READY_TEST_SURFACE_STREAM
    REQUIRE(props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU);
#endif
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    printf("READY_TRIANGLE_DEVICE gpu=%04x:%04x name=%s\n", props.vendorID, props.deviceID, props.deviceName);
    fflush(stdout);
    VkQueueFamilyProperties families[32];
    count = 32;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
    uint32_t family = 0;
    while (family < count && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++family;
    REQUIRE(family < count);
    float priority = 1;
    VkDeviceQueueCreateInfo queueInfo = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo deviceInfo = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queueInfo};
#ifdef READY_PRESENT
    INSTANCE(vkCreateWin32SurfaceKHR);
    INSTANCE(vkDestroySurfaceKHR);
    INSTANCE(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    INSTANCE(vkGetPhysicalDeviceSurfaceFormatsKHR);
    INSTANCE(vkGetPhysicalDeviceSurfaceSupportKHR);
    VkWin32SurfaceCreateInfoKHR surfaceInfo = {.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,
        .hinstance = GetModuleHandleW(NULL), .hwnd = window};
    VkSurfaceKHR surface;
    VK(vkCreateWin32SurfaceKHR(instance, &surfaceInfo, NULL, &surface));
    VkBool32 supported = 0;
    VK(vkGetPhysicalDeviceSurfaceSupportKHR(physical, family, surface, &supported));
    REQUIRE(supported);
    VkSurfaceCapabilitiesKHR caps;
    VK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps));
    REQUIRE(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    VkSurfaceFormatKHR formats[32];
    count = 32;
    VK(vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, formats));
    REQUIRE(count);
    const char *swapchainExtension = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    deviceInfo.enabledExtensionCount = 1;
    deviceInfo.ppEnabledExtensionNames = &swapchainExtension;
#endif
    VkDevice device;
    VK(vkCreateDevice(physical, &deviceInfo, NULL, &device));
    DEVICE(vkDestroyDevice);
    DEVICE(vkGetDeviceQueue);
    DEVICE(vkCreateImage);
    DEVICE(vkCreateImageView);
    DEVICE(vkGetImageMemoryRequirements);
    DEVICE(vkBindImageMemory);
    DEVICE(vkDestroyImageView);
    DEVICE(vkDestroyImage);
    DEVICE(vkCreateBuffer);
    DEVICE(vkGetBufferMemoryRequirements);
    DEVICE(vkBindBufferMemory);
    DEVICE(vkDestroyBuffer);
    DEVICE(vkAllocateMemory);
    DEVICE(vkFreeMemory);
    DEVICE(vkMapMemory);
    DEVICE(vkUnmapMemory);
    DEVICE(vkCreateRenderPass);
    DEVICE(vkDestroyRenderPass);
    DEVICE(vkCreateFramebuffer);
    DEVICE(vkDestroyFramebuffer);
    DEVICE(vkCreateShaderModule);
    DEVICE(vkDestroyShaderModule);
    DEVICE(vkCreatePipelineLayout);
    DEVICE(vkDestroyPipelineLayout);
    DEVICE(vkCreateGraphicsPipelines);
    DEVICE(vkDestroyPipeline);
    DEVICE(vkCreateCommandPool);
    DEVICE(vkDestroyCommandPool);
    DEVICE(vkAllocateCommandBuffers);
    DEVICE(vkBeginCommandBuffer);
    DEVICE(vkEndCommandBuffer);
    DEVICE(vkResetCommandBuffer);
    DEVICE(vkCmdBeginRenderPass);
    DEVICE(vkCmdBindPipeline);
    DEVICE(vkCmdPushConstants);
    DEVICE(vkCmdDraw);
    DEVICE(vkCmdEndRenderPass);
    DEVICE(vkCmdCopyImageToBuffer);
    DEVICE(vkCmdPipelineBarrier);
    DEVICE(vkCreateFence);
    DEVICE(vkDestroyFence);
    DEVICE(vkResetFences);
    DEVICE(vkQueueSubmit);
    DEVICE(vkWaitForFences);
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);
    REQUIRE(queue);
#ifdef READY_PRESENT
    DEVICE(vkCreateSwapchainKHR);
    DEVICE(vkGetSwapchainImagesKHR);
    DEVICE(vkAcquireNextImageKHR);
    DEVICE(vkQueuePresentKHR);
    DEVICE(vkDestroySwapchainKHR);
    DEVICE(vkCreateSemaphore);
    DEVICE(vkDestroySemaphore);
    DEVICE(vkCmdBlitImage);
    DEVICE(vkDeviceWaitIdle);
    const VkExtent2D extent = caps.currentExtent.width == UINT32_MAX ? (VkExtent2D){640, 360} : caps.currentExtent;
    REQUIRE(extent.width && extent.height);
    VkSwapchainCreateInfoKHR chainInfo = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surface,
        .minImageCount = caps.minImageCount, .imageFormat = formats[0].format, .imageColorSpace = formats[0].colorSpace,
        .imageExtent = extent, .imageArrayLayers = 1, .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .preTransform = caps.currentTransform, .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE};
    VkSwapchainKHR chain;
    VK(vkCreateSwapchainKHR(device, &chainInfo, NULL, &chain));
    VkImage targets[16];
    count = 16;
    VK(vkGetSwapchainImagesKHR(device, chain, &count, targets));
    REQUIRE(count >= 2);
    VkSemaphore available, rendered;
    VkSemaphoreCreateInfo semaphoreInfo = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VK(vkCreateSemaphore(device, &semaphoreInfo, NULL, &available));
    VK(vkCreateSemaphore(device, &semaphoreInfo, NULL, &rendered));
    printf("READY_WIN64_SWAPCHAIN images=%u size=%ux%u\n", count, extent.width, extent.height);
    fflush(stdout);
#endif
    const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    VkImageCreateInfo imageInfo = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = format, .extent = {side, side, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
    VkImage image;
    VK(vkCreateImage(device, &imageInfo, NULL, &image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device, image, &req);
    VkMemoryAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = type_index(&memory, &req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    REQUIRE(alloc.memoryTypeIndex != UINT32_MAX);
    VkDeviceMemory local, visible;
    VK(vkAllocateMemory(device, &alloc, NULL, &local));
    VK(vkBindImageMemory(device, image, local, 0));
    VkImageViewCreateInfo viewInfo = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView view;
    VK(vkCreateImageView(device, &viewInfo, NULL, &view));
    VkBufferCreateInfo bufferInfo = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = pixels * 4,
                                     .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer readback;
    VK(vkCreateBuffer(device, &bufferInfo, NULL, &readback));
    vkGetBufferMemoryRequirements(device, readback, &req);
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = type_index(&memory, &req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    REQUIRE(alloc.memoryTypeIndex != UINT32_MAX);
    VK(vkAllocateMemory(device, &alloc, NULL, &visible));
    VK(vkBindBufferMemory(device, readback, visible, 0));
    VkAttachmentDescription attachment = {.format = format, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
    VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                     .colorAttachmentCount = 1, .pColorAttachments = &ref};
    VkSubpassDependency dependency = {.srcSubpass = 0, .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
    VkRenderPassCreateInfo passInfo = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1,
        .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass, .dependencyCount = 1,
        .pDependencies = &dependency};
    VkRenderPass pass;
    VK(vkCreateRenderPass(device, &passInfo, NULL, &pass));
    VkFramebufferCreateInfo fbInfo = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = pass,
        .attachmentCount = 1, .pAttachments = &view, .width = side, .height = side, .layers = 1};
    VkFramebuffer fb;
    VK(vkCreateFramebuffer(device, &fbInfo, NULL, &fb));
    VkShaderModuleCreateInfo shader = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    VkShaderModule vs, fs;
    shader.codeSize = sizeof(vert);
    shader.pCode = vert;
    VK(vkCreateShaderModule(device, &shader, NULL, &vs));
    shader.codeSize = sizeof(frag);
    shader.pCode = frag;
    VK(vkCreateShaderModule(device, &shader, NULL, &fs));
    VkPushConstantRange range = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo layoutInfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
    VkPipelineLayout layout;
    VK(vkCreatePipelineLayout(device, &layoutInfo, NULL, &layout));
    VkPipelineShaderStageCreateInfo stages[] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo inputs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkViewport viewport = {0, 0, side, side, 0, 1};
    VkRect2D bounds = {{0, 0}, {side, side}};
    VkPipelineViewportStateCreateInfo viewports = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &bounds};
    VkPipelineRasterizationStateCreateInfo raster = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo samples = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState color = {.colorWriteMask = 15};
    VkPipelineColorBlendStateCreateInfo blend = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &color};
    VkGraphicsPipelineCreateInfo pipelineInfo = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &inputs, .pInputAssemblyState = &assembly,
        .pViewportState = &viewports, .pRasterizationState = &raster, .pMultisampleState = &samples,
        .pColorBlendState = &blend, .layout = layout, .renderPass = pass, .basePipelineIndex = -1};
    VkPipeline pipeline;
    VK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, NULL, &pipeline));
    VkCommandPoolCreateInfo poolInfo = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = family, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    VkCommandPool pool;
    VK(vkCreateCommandPool(device, &poolInfo, NULL, &pool));
    VkCommandBufferAllocateInfo cmdInfo = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .commandBufferCount = 1};
    VkCommandBuffer cmd;
    VK(vkAllocateCommandBuffers(device, &cmdInfo, &cmd));
    VkFenceCreateInfo fenceInfo = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    VK(vkCreateFence(device, &fenceInfo, NULL, &fence));
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VkClearValue clear = {.color.float32 = {0, 0, 0, 1}};
    VkRenderPassBeginInfo render = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = pass, .framebuffer = fb, .renderArea = bounds, .clearValueCount = 1, .pClearValues = &clear};
    VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {side, side, 1}};
    VkMemoryBarrier hostRead = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
    unsigned errors = 0;
    for (unsigned frame = 0; frame < frames; ++frame) {
        if (frame) {
            VK(vkResetFences(device, 1, &fence));
            VK(vkResetCommandBuffer(cmd, 0));
        }
#ifdef READY_HUD_KMS
        // Steady image for a physical monitor. Keep the fixture open long
        // enough to verify a sequence of live HUD updates on both clocks.
        Sleep(16);
        float paint[4] = {0, 1, 1, 1};
#elif defined(READY_LOCAL_RENDER)
        const unsigned phase = (frame + role * 7) % 13;
        const int movement = (int)phase - 6;
        float paint[4] = {!(frame & 1), frame & 1, role, 1};
#else
        float paint[4] = {!(frame & 1), frame & 1, 0, 1};
#endif
#ifdef READY_PRESENT
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        uint32_t index;
        VK(vkAcquireNextImageKHR(device, chain, UINT64_MAX, available, VK_NULL_HANDLE, &index));
        REQUIRE(index < count);
#endif
        VK(vkBeginCommandBuffer(cmd, &begin));
        vkCmdBeginRenderPass(cmd, &render, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(paint), paint);
#ifdef READY_LOCAL_RENDER
        for (unsigned draw = 0; draw < draws; ++draw)
            vkCmdDraw(cmd, 3, 1, 0, phase);
#else
        vkCmdDraw(cmd, 3, 1, 0, 0);
#endif
        vkCmdEndRenderPass(cmd);
        vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
#ifdef READY_PRESENT
        VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = targets[index],
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &barrier);
        VkImageBlit blit = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets[1] = {side, side, 1},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets[1] = {(int)extent.width, (int)extent.height, 1}};
        vkCmdBlitImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, targets[index],
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = 0;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             0, 0, NULL, 0, NULL, 1, &barrier);
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        submit.waitSemaphoreCount = submit.signalSemaphoreCount = 1;
        submit.pWaitSemaphores = &available;
        submit.pWaitDstStageMask = &stage;
        submit.pSignalSemaphores = &rendered;
#endif
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 1, &hostRead, 0, NULL, 0, NULL);
        VK(vkEndCommandBuffer(cmd));
        VK(vkQueueSubmit(queue, 1, &submit, fence));
#ifdef READY_PRESENT
        VkPresentInfoKHR present = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
            .waitSemaphoreCount = 1, .pWaitSemaphores = &rendered, .swapchainCount = 1, .pSwapchains = &chain,
            .pImageIndices = &index};
        VK(vkQueuePresentKHR(queue, &present));
#endif
#ifdef READY_LOCAL_RENDER
        VK(vkWaitForFences(device, 1, &fence, VK_TRUE, 5000000000ULL));
#else
        VK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX));
#endif
        void *mapping;
        VK(vkMapMemory(device, visible, 0, pixels * 4, 0, &mapping));
        const uint32_t *rgba = mapping;
#ifdef READY_HUD_KMS
        const uint32_t expected = 0xffffff00;
#else
        uint32_t expected = frame & 1 ? 0xff00ff00 : 0xff0000ff;
#ifdef READY_LOCAL_RENDER
        expected |= role ? 0x00ff0000 : 0;
#else
        const int movement = 0;
#endif
#endif
#ifdef READY_HUD_KMS
        const int movement = 0;
#endif
        unsigned covered = 0;
        for (int y = 0; y < side; ++y) {
            for (int x = 0; x < side; ++x) {
                int inside = y >= 8 && y < 56 && 2 * abs(2*x + 1 - side - 2*movement) < 112 - (2*y + 1);
                const uint32_t wanted = inside ? expected : 0xff000000;
                if (rgba[y*side+x] != wanted && !errors++)
                    fprintf(stderr, "triangle check frame=%u x=%d y=%d expected=%08x actual=%08x\n",
                            frame, x, y, wanted, rgba[y*side+x]);
                covered += inside;
            }
        }
        REQUIRE(covered == 1152);
#if defined(READY_TEST_SURFACE_STREAM)
        REQUIRE(!ready_local_frame_v1(mapping, side, side, side * 4, frame + 1));
#elif defined(READY_LOCAL_RENDER) && !defined(READY_LOCAL_WINE_ARM)
        // The lab transfers one completed image, once per client lifetime.
#ifdef READY_LOCAL_DARWIN
        if (frame == 119) REQUIRE(!ready_local_frame_v1(mapping, side, side, side * 4, frame + 1));
#else
        if (frame == 119) REQUIRE(!publish(mapping, side, side, side * 4, frame + 1));
#endif
#endif
        vkUnmapMemory(device, visible);
    }
#ifdef READY_RETURN_WITH_OBJECTS
    REQUIRE(!errors);
    // Let the owner reclaim the entire object table after a failed title.
    // All submitted work and every pixel check must complete first.
    VK(vkDeviceWaitIdle(device));
    printf("READY_WIN64_RECOVERY frames=%u pixels=%u errors=0\n", frames, frames * pixels);
    fflush(stdout);
    return 42;
#endif
    vkDestroyFence(device, fence, NULL);
    vkDestroyCommandPool(device, pool, NULL);
    vkDestroyPipeline(device, pipeline, NULL);
    vkDestroyPipelineLayout(device, layout, NULL);
    vkDestroyShaderModule(device, fs, NULL);
    vkDestroyShaderModule(device, vs, NULL);
    vkDestroyFramebuffer(device, fb, NULL);
    vkDestroyRenderPass(device, pass, NULL);
    vkDestroyImageView(device, view, NULL);
    vkDestroyImage(device, image, NULL);
    vkDestroyBuffer(device, readback, NULL);
    vkFreeMemory(device, visible, NULL);
    vkFreeMemory(device, local, NULL);
#ifdef READY_PRESENT
    VK(vkDeviceWaitIdle(device));
    vkDestroySemaphore(device, rendered, NULL);
    vkDestroySemaphore(device, available, NULL);
    vkDestroySwapchainKHR(device, chain, NULL);
    vkDestroySurfaceKHR(instance, surface, NULL);
    DestroyWindow(window);
    printf("READY_WIN64_PRESENT frames=%u\n", frames);
#endif
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
#ifdef READY_LOCAL_RENDER
    printf("READY_LOCAL_TRIANGLE frames=%u private_pixels=%u errors=%u\n",
           frames, frames * pixels, errors);
#else
    printf("READY_WIN64_TRIANGLE frames=%u pixels=%u covered=1152 errors=%u\n", frames, frames * pixels, errors);
#endif
#ifdef READY_LOCAL_WINE_ARM
    return errors ? 1 : 0;
#else
    return errors ? 1 : 39;
#endif
}
