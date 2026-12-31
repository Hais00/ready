// SPDX-License-Identifier: GPL-3.0-only
// --nvidia-present-probe: the verified NVIDIA backend drives a Ready window
// through the same chain Wine uses (Wine Vulkan facade + presentation layer).
// READY_VULKAN_PRESENT selects pyrowave (default) or framebuffer;
// READY_PRESENT_SECONDS the duration; READY_PRESENT_WIDTH/HEIGHT the size.
#ifndef VK_USE_PLATFORM_METAL_EXT
#define VK_USE_PLATFORM_METAL_EXT 1
#endif
#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>
#include "ReadyDirectVulkanLibraryProbe.h"
#include "ReadyVulkanPresent.h"
#include <dlfcn.h>
#include <sysexits.h>
#include <time.h>
#include <Hypervisor/Hypervisor.h>
#include <mach/mach_time.h>

int ready_nvidia_present_probe(void);

#define STEP(expression) do { VkResult r__ = (expression); if (r__ != VK_SUCCESS) { \
    fprintf(stderr, "READY_PRESENT_PROBE failed %s = %d\n", #expression, r__); status = r__; goto done; } } while (0)

static void pump(double seconds)
{
    [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:seconds]];
}

static int run_window(PFN_vkGetInstanceProcAddr gipa, const char *transport)
{
    const double seconds = getenv("READY_PRESENT_SECONDS") ? atof(getenv("READY_PRESENT_SECONDS")) : 5.0;
    const uint32_t width = getenv("READY_PRESENT_WIDTH") ? (uint32_t)atoi(getenv("READY_PRESENT_WIDTH")) : 1920;
    const uint32_t height = getenv("READY_PRESENT_HEIGHT") ? (uint32_t)atoi(getenv("READY_PRESENT_HEIGHT")) : 1080;
    [NSApplication sharedApplication];
    NSApp.activationPolicy = NSApplicationActivationPolicyRegular;
    NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(120, 120, width / 2.0, height / 2.0)
                                                   styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                                     backing:NSBackingStoreBuffered defer:NO];
    window.releasedWhenClosed = NO; /* ARC owns it */
    window.title = [NSString stringWithFormat:@"Ready In Process — NVIDIA Vulkan (%s)", transport];
    CAMetalLayer *layer = [CAMetalLayer layer];
    window.contentView.wantsLayer = YES;
    window.contentView.layer = layer;
    layer.contentsScale = window.backingScaleFactor;
    [window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    pump(0.2);

    VkResult status = VK_SUCCESS;
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE, rendered = VK_NULL_HANDLE;
    VkFence done_fence = VK_NULL_HANDLE;
    unsigned frames = 0;
    uint64_t started = 0, finished = 0;
    PFN_vkDestroyInstance vkDestroyInstance = NULL;
    PFN_vkDestroySurfaceKHR vkDestroySurfaceKHR = NULL;
    PFN_vkDestroyDevice vkDestroyDevice = NULL;
    PFN_vkDestroySwapchainKHR vkDestroySwapchainKHR = NULL;
    PFN_vkDestroyCommandPool vkDestroyCommandPool = NULL;
    PFN_vkDestroySemaphore vkDestroySemaphore = NULL;
    PFN_vkDestroyFence vkDestroyFence = NULL;
    PFN_vkDeviceWaitIdle vkDeviceWaitIdle = NULL;
    {
        const char *instance_names[] = {"VK_KHR_surface", "VK_EXT_metal_surface"};
        const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                       .pApplicationName = "Ready present probe", .apiVersion = VK_API_VERSION_1_3};
        const VkInstanceCreateInfo instance_info = {
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
            .enabledExtensionCount = 2, .ppEnabledExtensionNames = instance_names};
        STEP(((PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance"))(&instance_info, NULL, &instance));
#define I(name) PFN_##name name = (PFN_##name)gipa(instance, #name)
        I(vkEnumeratePhysicalDevices); I(vkCreateMetalSurfaceEXT); I(vkCreateDevice); I(vkGetDeviceProcAddr);
        I(vkGetPhysicalDeviceProperties);
#undef I
        vkDestroyInstance = (PFN_vkDestroyInstance)gipa(instance, "vkDestroyInstance");
        vkDestroySurfaceKHR = (PFN_vkDestroySurfaceKHR)gipa(instance, "vkDestroySurfaceKHR");
        VkPhysicalDevice physical;
        uint32_t count = 1;
        VkResult enumerated = vkEnumeratePhysicalDevices(instance, &count, &physical);
        if (enumerated != VK_SUCCESS && enumerated != VK_INCOMPLETE) { status = enumerated; goto done; }
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(physical, &properties);
        const VkMetalSurfaceCreateInfoEXT surface_info = {
            .sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT, .pLayer = layer};
        STEP(vkCreateMetalSurfaceEXT(instance, &surface_info, NULL, &surface));
        const float priority = 1.0f;
        const VkDeviceQueueCreateInfo queue_info = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1,
            .pQueuePriorities = &priority};
        const char *device_names[] = {"VK_KHR_swapchain"};
        const VkDeviceCreateInfo device_info = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
            .enabledExtensionCount = 1, .ppEnabledExtensionNames = device_names};
        STEP(vkCreateDevice(physical, &device_info, NULL, &device));
#define D(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(device, #name)
        D(vkGetDeviceQueue); D(vkCreateSwapchainKHR); D(vkGetSwapchainImagesKHR); D(vkAcquireNextImageKHR);
        D(vkQueuePresentKHR); D(vkCreateCommandPool); D(vkAllocateCommandBuffers); D(vkBeginCommandBuffer);
        D(vkEndCommandBuffer); D(vkCmdPipelineBarrier); D(vkCmdClearColorImage); D(vkCreateSemaphore);
        D(vkQueueSubmit); D(vkResetCommandBuffer); D(vkCreateFence); D(vkWaitForFences); D(vkResetFences);
#undef D
        vkDestroyDevice = (PFN_vkDestroyDevice)vkGetDeviceProcAddr(device, "vkDestroyDevice");
        vkDestroySwapchainKHR = (PFN_vkDestroySwapchainKHR)vkGetDeviceProcAddr(device, "vkDestroySwapchainKHR");
        vkDestroyCommandPool = (PFN_vkDestroyCommandPool)vkGetDeviceProcAddr(device, "vkDestroyCommandPool");
        vkDestroySemaphore = (PFN_vkDestroySemaphore)vkGetDeviceProcAddr(device, "vkDestroySemaphore");
        vkDestroyFence = (PFN_vkDestroyFence)vkGetDeviceProcAddr(device, "vkDestroyFence");
        vkDeviceWaitIdle = (PFN_vkDeviceWaitIdle)vkGetDeviceProcAddr(device, "vkDeviceWaitIdle");
        VkQueue queue;
        vkGetDeviceQueue(device, 0, 0, &queue);
        layer.drawableSize = CGSizeMake(width, height);
        const VkSwapchainCreateInfoKHR swapchain_info = {
            .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surface, .minImageCount = 3,
            .imageFormat = VK_FORMAT_B8G8R8A8_UNORM, .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
            .imageExtent = {width, height}, .imageArrayLayers = 1,
            .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
            .presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR, .clipped = VK_TRUE};
        STEP(vkCreateSwapchainKHR(device, &swapchain_info, NULL, &swapchain));
        VkImage images[8];
        count = 8;
        STEP(vkGetSwapchainImagesKHR(device, swapchain, &count, images));
        const VkCommandPoolCreateInfo pool_info = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0,
            .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
        STEP(vkCreateCommandPool(device, &pool_info, NULL, &pool));
        const VkCommandBufferAllocateInfo command_info = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VkCommandBuffer commands;
        STEP(vkAllocateCommandBuffers(device, &command_info, &commands));
        const VkSemaphoreCreateInfo semaphore_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        STEP(vkCreateSemaphore(device, &semaphore_info, NULL, &acquired));
        STEP(vkCreateSemaphore(device, &semaphore_info, NULL, &rendered));
        const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                                              .flags = VK_FENCE_CREATE_SIGNALED_BIT};
        STEP(vkCreateFence(device, &fence_info, NULL, &done_fence));
        fprintf(stderr, "READY_PRESENT_PROBE device=\"%s\" vendor=0x%04x swapchain=%ux%u images=%u\n",
                properties.deviceName, properties.vendorID, width, height, count);
        started = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const uint64_t deadline = started + (uint64_t)(seconds * 1e9);
        /* READY_PRESENT_GPU_ONLY: clear and wait only (no acquire/present), to
         * separate driver progress from presentation. */
        const bool gpu_only = getenv("READY_PRESENT_GPU_ONLY") != NULL;
        for (bool last = false; !last; ++frames) {
            last = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= deadline;
            STEP(vkWaitForFences(device, 1, &done_fence, VK_TRUE, UINT64_MAX));
            STEP(vkResetFences(device, 1, &done_fence));
            uint32_t index = 0;
            if (!gpu_only) STEP(vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, acquired, VK_NULL_HANDLE, &index));
            STEP(vkResetCommandBuffer(commands, 0));
            const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            STEP(vkBeginCommandBuffer(commands, &begin));
            const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkImageMemoryBarrier barrier = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = images[index], .subresourceRange = range};
            vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                 NULL, 0, NULL, 1, &barrier);
            /* Animated hue; the final frame is the reference colour #E08020. */
            const float t = (float)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - started) / 1e9);
            VkClearColorValue color = {.float32 = {0.5f + 0.5f * sinf(t * 2.1f), 0.5f + 0.5f * sinf(t * 1.3f + 2),
                                                   0.5f + 0.5f * sinf(t * 0.7f + 4), 1}};
            if (last) color = (VkClearColorValue){.float32 = {0xE0 / 255.0f, 0x80 / 255.0f, 0x20 / 255.0f, 1}};
            vkCmdClearColorImage(commands, images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
            barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            barrier.dstAccessMask = 0;
            barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                                 0, NULL, 0, NULL, 1, &barrier);
            STEP(vkEndCommandBuffer(commands));
            const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            const VkSubmitInfo submit = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = gpu_only ? 0 : 1,
                .pWaitSemaphores = &acquired, .pWaitDstStageMask = &stage, .commandBufferCount = 1,
                .pCommandBuffers = &commands, .signalSemaphoreCount = gpu_only ? 0 : 1, .pSignalSemaphores = &rendered};
            STEP(vkQueueSubmit(queue, 1, &submit, done_fence));
            if (gpu_only) {
                /* Watchdog: dump every thread, this one included, while the wait blocks. */
                void *present_image = dlopen("@rpath/ReadyVulkanPresent.dylib", RTLD_NOW | RTLD_NOLOAD);
                void (*dump)(void) = present_image ? (void (*)(void))dlsym(present_image, "ready_vulkan_present_dump_threads") : NULL;
                __block bool finished_wait = false;
                if (dump && getenv("READY_PRESENT_TRACE"))
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2500 * NSEC_PER_MSEC),
                                   dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ if (!finished_wait) dump(); });
                const VkResult waited = vkWaitForFences(device, 1, &done_fence, VK_TRUE, UINT64_C(5000000000));
                finished_wait = true;
                if (waited != VK_SUCCESS) { fprintf(stderr, "READY_PRESENT_PROBE gpu_only frame=%u wait=%d\n", frames, waited); status = waited; goto done; }
                pump(0);
                continue;
            }
            const VkPresentInfoKHR present = {
                .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &rendered,
                .swapchainCount = 1, .pSwapchains = &swapchain, .pImageIndices = &index};
            STEP(vkQueuePresentKHR(queue, &present));
            pump(0);
        }
        finished = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    }
done:
    if (vkDeviceWaitIdle && device) (void)vkDeviceWaitIdle(device);
    ReadyVulkanPresentStatistics statistics = {0};
    void *present_image = dlopen("@rpath/ReadyVulkanPresent.dylib", RTLD_NOW | RTLD_NOLOAD);
    void (*read_statistics)(ReadyVulkanPresentStatistics *) =
        present_image ? (void (*)(ReadyVulkanPresentStatistics *))dlsym(present_image, "ready_vulkan_present_statistics")
                      : NULL;
    if (read_statistics) read_statistics(&statistics);
    if (done_fence) vkDestroyFence(device, done_fence, NULL);
    if (acquired) vkDestroySemaphore(device, acquired, NULL);
    if (rendered) vkDestroySemaphore(device, rendered, NULL);
    if (pool) vkDestroyCommandPool(device, pool, NULL);
    if (swapchain) vkDestroySwapchainKHR(device, swapchain, NULL);
    if (device) vkDestroyDevice(device, NULL);
    if (surface) vkDestroySurfaceKHR(instance, surface, NULL);
    if (instance) vkDestroyInstance(instance, NULL);
    [window close];
    const double elapsed = finished > started ? (finished - started) / 1e9 : 0;
    const uint64_t shown = statistics.presented ? statistics.presented : 1;
    printf("{\"presentProbe\":{\"transport\":\"%s\",\"result\":%d,\"frames\":%u,\"seconds\":%.3f,\"fps\":%.1f,"
           "\"presented\":%llu,\"pyrowaveFrames\":%llu,\"pyrowaveKiBPerFrame\":%.1f,\"copyMs\":%.3f,"
           "\"displayMs\":%.3f,\"lastPixel\":\"0x%08x\",\"width\":%u,\"height\":%u}}\n",
           transport, status, frames, elapsed, elapsed > 0 ? frames / elapsed : 0,
           (unsigned long long)statistics.presented, (unsigned long long)statistics.pyrowave_frames,
           statistics.pyrowave_frames ? statistics.pyrowave_bytes / 1024.0 / statistics.pyrowave_frames : 0,
           statistics.copy_ns / 1e6 / shown, statistics.display_ns / 1e6 / shown, statistics.last_pixel, width, height);
    fflush(stdout);
    return status;
}

/* READY_BAR1_BENCH=1: CPU cost of writing/reading GPU-visible memory through
 * each memory type (BAR1 VRAM aperture vs system RAM), no window. */
static double bench_now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }

/* The exact store sequence of 3DMarkWildLifeExtreme.exe RVA 0x10c3c8: per
 * object, 4-byte float loads from the source object (RAM) interleaved with
 * 4-byte stores into the 32-byte record, then two more RAM loads and the last
 * 4-byte store, then the epilogue's loads (here from a RAM "stack"). */
static void exact_record(uint8_t *dst, const uint8_t *src, uint64_t *frame)
{
    __asm__ volatile(
        "stp x9, x10, [%[k], #-16]!\n"
        "ldr s16, [%[s], #0x234]\n str s16, [%[d]]\n"
        "ldr s17, [%[s], #0x238]\n str s17, [%[d], #4]\n"
        "ldr s18, [%[s], #0x23c]\n str s18, [%[d], #8]\n"
        "ldr s16, [%[s], #0x24c]\n str s16, [%[d], #0xc]\n"
        "ldr s16, [%[s], #0x240]\n str s16, [%[d], #0x10]\n"
        "ldr s17, [%[s], #0x244]\n str s17, [%[d], #0x14]\n"
        "ldr s18, [%[s], #0x248]\n str s18, [%[d], #0x18]\n"
        "ldr x9, [%[s], #0x10]\n ldr x10, [%[s], #0x358]\n add w9, w9, w10\n"
        "str w9, [%[d], #0x1c]\n"
        "ldp x9, x10, [%[k]], #16\n"
        :: [d] "r"(dst), [s] "r"(src), [k] "r"(frame) : "x9", "x10", "v16", "v17", "v18", "memory");
}

/* Same eight stores, values already in registers: no loads in between. */
static void stores_only_record(uint8_t *dst, float a, uint32_t w)
{
    __asm__ volatile(
        "str %s[a], [%[d]]\n str %s[a], [%[d], #4]\n str %s[a], [%[d], #8]\n str %s[a], [%[d], #0xc]\n"
        "str %s[a], [%[d], #0x10]\n str %s[a], [%[d], #0x14]\n str %s[a], [%[d], #0x18]\n str %w[w], [%[d], #0x1c]\n"
        :: [d] "r"(dst), [a] "w"(a), [w] "r"(w) : "memory");
}

/* Stores only, then one RAM load that depends on nothing stored. */
static uint64_t stores_then_load_record(uint8_t *dst, float a, uint32_t w, const uint64_t *ram)
{
    uint64_t v;
    __asm__ volatile(
        "str %s[a], [%[d]]\n str %s[a], [%[d], #4]\n str %s[a], [%[d], #8]\n str %s[a], [%[d], #0xc]\n"
        "str %s[a], [%[d], #0x10]\n str %s[a], [%[d], #0x14]\n str %s[a], [%[d], #0x18]\n str %w[w], [%[d], #0x1c]\n"
        "ldr %[v], [%[r]]\n"
        : [v] "=r"(v) : [d] "r"(dst), [a] "w"(a), [w] "r"(w), [r] "r"(ram) : "memory");
    return v;
}

/* READY_BAR1_HVF=1: the same BAR1 memory written from a Hypervisor.framework
 * vCPU, whose own stage-1 tables choose the memory type (as the Linux guest
 * of the OpenPCI VM does: Normal Non-cacheable for a prefetchable BAR), to
 * compare with the Device mapping XNU gives this process. */
__asm__(".text\n.p2align 2\n.globl _hvbar_guest_start\n_hvbar_guest_start:\n"
        "tlbi vmalle1\n dsb ish\n isb\n"
        "mov w6, #0x5a5a\n movi v0.16b, #0x5a\n movi v1.16b, #0x5a\n mov w8, #0\n"
        "cmp x2, #1\n b.eq 1f\n cmp x2, #2\n b.eq 2f\n cmp x2, #3\n b.eq 3f\n cmp x2, #4\n b.eq 4f\n"
        "0: str w6, [x0], #4\n subs x1, x1, #4\n b.ne 0b\n b 9f\n"
        "1: stp q0, q1, [x0], #32\n subs x1, x1, #32\n b.ne 1b\n b 9f\n"
        "2: ldr s16, [x3]\n str s16, [x0]\n ldr s17, [x3, #4]\n str s17, [x0, #4]\n"
        "ldr s18, [x3, #8]\n str s18, [x0, #8]\n ldr s16, [x3, #12]\n str s16, [x0, #12]\n"
        "ldr s16, [x3, #16]\n str s16, [x0, #16]\n ldr s17, [x3, #20]\n str s17, [x0, #20]\n"
        "ldr s18, [x3, #24]\n str s18, [x0, #24]\n ldr x9, [x3, #32]\n str w9, [x0, #28]\n"
        "add x0, x0, #32\n subs x1, x1, #32\n b.ne 2b\n b 9f\n"
        "3: stur x6, [x0, #1]\n add x0, x0, #8\n subs x1, x1, #8\n b.ne 3b\n b 9f\n"
        "4: ldr w7, [x0], #4\n add w8, w8, w7\n subs x1, x1, #4\n b.ne 4b\n"
        "9: dsb sy\n hvc #0\n"
        ".globl _hvbar_guest_end\n_hvbar_guest_end:\n");
extern const uint32_t hvbar_guest_start[], hvbar_guest_end[];

static void hvbar_bench(void *mapped, size_t mapped_bytes)
{
    void *hv = dlopen("/System/Library/Frameworks/Hypervisor.framework/Hypervisor", RTLD_NOW);
#define HVSYM(name) __typeof__(name) *p_##name = hv ? (__typeof__(name) *)dlsym(hv, #name) : NULL
    HVSYM(hv_vm_create); HVSYM(hv_vm_destroy); HVSYM(hv_vm_map); HVSYM(hv_vm_unmap);
    HVSYM(hv_vcpu_create); HVSYM(hv_vcpu_destroy); HVSYM(hv_vcpu_run);
    HVSYM(hv_vcpu_set_reg); HVSYM(hv_vcpu_get_reg); HVSYM(hv_vcpu_set_sys_reg); HVSYM(hv_vcpu_get_sys_reg);
#undef HVSYM
    if (!p_hv_vm_create || !p_hv_vcpu_run) { printf("{\"bar1Hvf\":{\"error\":\"dlsym\"}}\n"); return; }
    hv_return_t r = p_hv_vm_create(NULL);
    if (r != HV_SUCCESS) { printf("{\"bar1Hvf\":{\"error\":\"vm_create\",\"hv\":%d}}\n", r); return; }
    const uint64_t ram_ipa = 0x40000000, bar_ipa = 0x80000000, ram_bytes = 1u << 20;
    uint8_t *ram = NULL;
    posix_memalign((void **)&ram, 1u << 16, ram_bytes);
    memset(ram, 0, ram_bytes);
    memcpy(ram, hvbar_guest_start, (size_t)((const uint8_t *)hvbar_guest_end - (const uint8_t *)hvbar_guest_start));
    for (unsigned v = 0; v < 16; ++v) *(uint32_t *)(ram + 0x8000 + v * 0x80) = 0xD4000022u; /* vectors: hvc #1 */
    uint64_t *l1 = (uint64_t *)(ram + 0x10000);
    l1[1] = ram_ipa | (1u << 10) | (3u << 8) | (0u << 2) | 1u; /* Normal WB */
    float *src = (float *)(ram + 0x20000);
    for (int i = 0; i < 10; ++i) src[i] = (float)i;
    const uintptr_t aligned = ((uintptr_t)mapped + 0xFFFF) & ~(uintptr_t)0xFFFF;
    const size_t bar_bytes = 16u << 20;
    if (aligned + bar_bytes > (uintptr_t)mapped + mapped_bytes) { printf("{\"bar1Hvf\":{\"error\":\"size\"}}\n"); goto out_vm; }
    r = p_hv_vm_map(ram, ram_ipa, ram_bytes, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
    hv_return_t rb = p_hv_vm_map((void *)aligned, bar_ipa, bar_bytes, HV_MEMORY_READ | HV_MEMORY_WRITE);
    if (r != HV_SUCCESS || rb != HV_SUCCESS) {
        printf("{\"bar1Hvf\":{\"error\":\"vm_map\",\"ram\":%d,\"bar\":%d}}\n", r, rb);
        goto out_vm;
    }
    hv_vcpu_t vcpu; hv_vcpu_exit_t *exit_info = NULL;
    if ((r = p_hv_vcpu_create(&vcpu, &exit_info, NULL)) != HV_SUCCESS) {
        printf("{\"bar1Hvf\":{\"error\":\"vcpu_create\",\"hv\":%d}}\n", r);
        goto out_vm;
    }
    p_hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_MAIR_EL1, 0x000C0444FFull); /* 0 WB, 1 NC, 2 nGnRE, 3 GRE, 4 nGnRnE */
    p_hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TCR_EL1, 25ull | (1ull << 8) | (1ull << 10) | (3ull << 12) | (1ull << 23) | (1ull << 32));
    p_hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TTBR0_EL1, ram_ipa + 0x10000);
    p_hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_VBAR_EL1, ram_ipa + 0x8000);
    p_hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_CPACR_EL1, 3ull << 20);
    p_hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SCTLR_EL1, 0x30D00800ull | 1u | (1u << 2) | (1u << 12));
    static const struct { const char *name; unsigned index; unsigned share; } attrs[] = {
        {"normal_nc", 1, 2}, {"device_gre", 3, 0}, {"device_ngnre", 2, 0}, {"device_ngnrne", 4, 0}};
    static const struct { const char *name; uint64_t mode, bytes, unit; } modes[] = {
        {"store4", 0, 16u << 20, 4}, {"store32", 1, 16u << 20, 32}, {"game_record32", 2, 16u << 20, 32},
        {"unaligned8", 3, 1u << 20, 8}, {"load4", 4, 256u << 10, 4}};
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    for (unsigned a = 0; a < sizeof attrs / sizeof *attrs; ++a) {
        l1[2] = bar_ipa | (1u << 10) | ((uint64_t)attrs[a].share << 8) | ((uint64_t)attrs[a].index << 2) | 1u;
        for (unsigned m = 0; m < sizeof modes / sizeof *modes; ++m) {
            p_hv_vcpu_set_reg(vcpu, HV_REG_PC, ram_ipa);
            p_hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3c5);
            p_hv_vcpu_set_reg(vcpu, HV_REG_X0, bar_ipa);
            p_hv_vcpu_set_reg(vcpu, HV_REG_X1, modes[m].bytes);
            p_hv_vcpu_set_reg(vcpu, HV_REG_X2, modes[m].mode);
            p_hv_vcpu_set_reg(vcpu, HV_REG_X3, ram_ipa + 0x20000);
            const uint64_t t0 = mach_absolute_time();
            r = p_hv_vcpu_run(vcpu);
            const double ns = (double)(mach_absolute_time() - t0) * tb.numer / tb.denom;
            const uint64_t syndrome = exit_info->exception.syndrome;
            const unsigned ec = (unsigned)(syndrome >> 26) & 0x3F, imm = (unsigned)syndrome & 0xFFFF;
            if (r != HV_SUCCESS || exit_info->reason != HV_EXIT_REASON_EXCEPTION || ec != 0x16 || imm != 0) {
                uint64_t esr = 0, far = 0, elr = 0;
                p_hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ESR_EL1, &esr);
                p_hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_FAR_EL1, &far);
                p_hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, &elr);
                printf("{\"bar1Hvf\":{\"attr\":\"%s\",\"mode\":\"%s\",\"fault\":true,\"hv\":%d,\"reason\":%u,\"ec\":\"0x%x\","
                       "\"imm\":%u,\"esr_el1\":\"0x%llx\",\"far_el1\":\"0x%llx\",\"elr_el1\":\"0x%llx\",\"ipa\":\"0x%llx\"}}\n",
                       attrs[a].name, modes[m].name, r, exit_info->reason, ec, imm, (unsigned long long)esr,
                       (unsigned long long)far, (unsigned long long)elr,
                       (unsigned long long)exit_info->exception.physical_address);
            } else {
                printf("{\"bar1Hvf\":{\"attr\":\"%s\",\"mode\":\"%s\",\"bytes\":%llu,\"gbs\":%.3f,\"ns_per_op\":%.2f}}\n",
                       attrs[a].name, modes[m].name, (unsigned long long)modes[m].bytes, modes[m].bytes / ns,
                       ns / (modes[m].bytes / modes[m].unit));
            }
            fflush(stdout);
        }
    }
    p_hv_vcpu_destroy(vcpu);
    p_hv_vm_unmap(bar_ipa, bar_bytes);
    p_hv_vm_unmap(ram_ipa, ram_bytes);
out_vm:
    p_hv_vm_destroy();
    free(ram);
}

static void bench_type(const char *label, uint32_t type, VkDevice device, PFN_vkGetDeviceProcAddr gdpa)
{
    PFN_vkAllocateMemory allocate = (PFN_vkAllocateMemory)gdpa(device, "vkAllocateMemory");
    PFN_vkMapMemory map = (PFN_vkMapMemory)gdpa(device, "vkMapMemory");
    PFN_vkUnmapMemory unmap = (PFN_vkUnmapMemory)gdpa(device, "vkUnmapMemory");
    PFN_vkFreeMemory release = (PFN_vkFreeMemory)gdpa(device, "vkFreeMemory");
    const VkDeviceSize bytes = 64u << 20;
    const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = bytes,
                                       .memoryTypeIndex = type};
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void *mapped = NULL;
    if (allocate(device, &info, NULL, &memory) != VK_SUCCESS || map(device, memory, 0, bytes, 0, &mapped) != VK_SUCCESS) {
        printf("{\"bar1Bench\":{\"type\":\"%s\",\"error\":\"allocate/map\"}}\n", label);
        if (memory) release(device, memory, NULL);
        return;
    }
    volatile uint32_t *words = mapped;
    uint8_t *source = malloc(bytes);
    memset(source, 0x5A, bytes);
    /* 1. sequential 4-byte stores */
    const unsigned stores = 1u << 20;
    double t0 = bench_now();
    for (unsigned i = 0; i < stores; ++i) words[i] = i;
    const double store_ns = (bench_now() - t0) * 1e9 / stores;
    /* 2. large aligned copy */
    t0 = bench_now();
    for (int r = 0; r < 2; ++r) memcpy(mapped, source, bytes);
    const double copy_gbs = 2.0 * bytes / (bench_now() - t0) / 1e9;
    /* 3. sequential 4-byte loads */
    const unsigned loads = 1u << 16;
    uint32_t sum = 0;
    t0 = bench_now();
    for (unsigned i = 0; i < loads; ++i) sum += words[i];
    const double load_ns = (bench_now() - t0) * 1e9 / loads;
    /* 4. Wild Life pattern: per object a 12-byte copy, a 4-byte store, a
     *    12-byte copy, a 4-byte store (32-byte records), 4096 objects. */
    const unsigned objects = 4096;
    float vec[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    t0 = bench_now();
    for (int frame = 0; frame < 20; ++frame)
        for (unsigned o = 0; o < objects; ++o) {
            uint8_t *record = (uint8_t *)mapped + (size_t)o * 32;
            memcpy(record, vec, 12);
            *(volatile float *)(record + 12) = vec[3];
            memcpy(record + 16, vec + 4, 12);
            *(volatile uint32_t *)(record + 28) = o;
        }
    const double pattern_ms = (bench_now() - t0) * 1e3 / 20;
    /* 5. the game's exact sequence, and two reductions of it. */
    const size_t object_stride = 0x360;
    uint8_t *objects_ram = calloc(objects, object_stride);
    uint64_t *fake_stack = calloc(64, sizeof(uint64_t));
    const unsigned reps = 20;
    t0 = bench_now();
    for (unsigned r = 0; r < reps; ++r)
        for (unsigned o = 0; o < objects; ++o)
            exact_record((uint8_t *)mapped + (size_t)o * 32, objects_ram + (size_t)o * object_stride, fake_stack + 32);
    const double exact_ns = (bench_now() - t0) * 1e9 / ((double)reps * objects);
    t0 = bench_now();
    for (unsigned r = 0; r < reps; ++r)
        for (unsigned o = 0; o < objects; ++o) stores_only_record((uint8_t *)mapped + (size_t)o * 32, 1.5f, o);
    const double stores_only_ns = (bench_now() - t0) * 1e9 / ((double)reps * objects);
    uint64_t acc = 0;
    t0 = bench_now();
    for (unsigned r = 0; r < reps; ++r)
        for (unsigned o = 0; o < objects; ++o)
            acc += stores_then_load_record((uint8_t *)mapped + (size_t)o * 32, 1.5f, o, fake_stack + (o & 31));
    const double stores_load_ns = (bench_now() - t0) * 1e9 / ((double)reps * objects);
    free(objects_ram);
    free(fake_stack);
    printf("{\"bar1Exact\":{\"type\":\"%s\",\"index\":%u,\"exact_record_ns\":%.1f,\"stores_only_record_ns\":%.1f,"
           "\"stores_then_load_record_ns\":%.1f,\"acc\":%llu}}\n", label, type, exact_ns, stores_only_ns, stores_load_ns,
           (unsigned long long)acc);
    if (!strcmp(label, "vram_bar1") && getenv("READY_BAR1_HVF")) hvbar_bench(mapped, bytes);
    printf("{\"bar1Bench\":{\"type\":\"%s\",\"index\":%u,\"store4_ns\":%.2f,\"copy_gbs\":%.3f,\"load4_ns\":%.1f,"
           "\"wildlife_pattern_ms_per_frame\":%.3f,\"sum\":%u}}\n", label, type, store_ns, copy_gbs, load_ns, pattern_ms, sum);
    fflush(stdout);
    free(source);
    unmap(device, memory);
    release(device, memory, NULL);
}

static int bar1_bench(PFN_vkGetInstanceProcAddr gipa)
{
    PFN_vkCreateInstance create_instance = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
    const VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance instance = VK_NULL_HANDLE;
    if (create_instance(&instance_info, NULL, &instance) != VK_SUCCESS) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkEnumeratePhysicalDevices enumerate = (PFN_vkEnumeratePhysicalDevices)gipa(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceMemoryProperties memory_properties =
        (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(instance, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkCreateDevice create_device = (PFN_vkCreateDevice)gipa(instance, "vkCreateDevice");
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
    PFN_vkDestroyInstance destroy_instance = (PFN_vkDestroyInstance)gipa(instance, "vkDestroyInstance");
    uint32_t count = 1;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    enumerate(instance, &count, &physical);
    VkPhysicalDeviceMemoryProperties properties;
    memory_properties(physical, &properties);
    const float priority = 1;
    const VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0,
                                           .queueCount = 1, .pQueuePriorities = &priority};
    const VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                                            .pQueueCreateInfos = &queue};
    VkDevice device = VK_NULL_HANDLE;
    if (create_device(physical, &device_info, NULL, &device) != VK_SUCCESS) { destroy_instance(instance, NULL); return VK_ERROR_INITIALIZATION_FAILED; }
    PFN_vkDestroyDevice destroy_device = (PFN_vkDestroyDevice)gdpa(device, "vkDestroyDevice");
    const char *cache = getenv("READY_BAR1_CACHE");
    printf("{\"bar1BenchMode\":\"%s\"}\n", cache ? cache : "automatic(wc)");
    for (uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags f = properties.memoryTypes[i].propertyFlags;
        const bool host = f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, local = f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                   cached = f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        if (!host) continue;
        bench_type(local ? "vram_bar1" : cached ? "ram_cached" : "ram_coherent", i, device, gdpa);
    }
    destroy_device(device, NULL);
    destroy_instance(instance, NULL);
    return VK_SUCCESS;
}

int ready_nvidia_present_probe(void)
{
    NSURL *frameworks = [NSBundle.mainBundle.bundleURL URLByAppendingPathComponent:@"Contents/Frameworks"];
    __attribute__((objc_precise_lifetime)) NSURL *loader = [frameworks URLByAppendingPathComponent:@"libvulkan.1.dylib"];
    __attribute__((objc_precise_lifetime)) NSURL *backend = [frameworks URLByAppendingPathComponent:@"ReadyGPU.dylib"];
    __attribute__((objc_precise_lifetime)) NSURL *wine = [frameworks URLByAppendingPathComponent:@"libReadyWineVulkan.dylib"];
    const ReadyDirectVulkanLibraryProbeRequest request = {
        .trusted_loader_path = loader.fileSystemRepresentation,
        .trusted_backend_path = backend.fileSystemRepresentation,
        .provenance = READY_DIRECT_VULKAN_NVIDIA_OPENPCI,
    };
    ReadyDirectVulkanLibraryProbe *probe = NULL;
    ReadyDirectVulkanWineSession *session = NULL;
    ReadyDirectVulkanLibraryProbeReport report;
    VkResult result = ready_direct_vulkan_library_probe_begin(&request, &probe, &report);
    while (probe != NULL) {
        result = ready_direct_vulkan_library_probe_finish_for_wine(&probe, UINT64_C(1000000000),
                                                                    wine.fileSystemRepresentation, &session, &report);
    }
    const char *mode = getenv("READY_VULKAN_PRESENT");
    const char *transport = mode && !strcmp(mode, "display") ? "display" :
        mode && !strcmp(mode, "framebuffer") ? "framebuffer" : "pyrowave";
    int window_result = VK_ERROR_INITIALIZATION_FAILED;
    if (result == VK_SUCCESS && session && report.readback_verified) {
        void *facade = dlopen(wine.fileSystemRepresentation, RTLD_NOW | RTLD_NOLOAD);
        PFN_vkGetInstanceProcAddr gipa = facade ? (PFN_vkGetInstanceProcAddr)dlsym(facade, "vkGetInstanceProcAddr") : NULL;
        /* Release Metal and AppKit objects while their images are loaded. */
        if (gipa && getenv("READY_BAR1_BENCH")) window_result = bar1_bench(gipa);
        else if (gipa) @autoreleasepool { window_result = run_window(gipa, transport); }
        else fprintf(stderr, "READY_PRESENT_PROBE facade unavailable\n");
    } else {
        fprintf(stderr, "READY_PRESENT_PROBE backend not verified result=%d stage=%u %s\n", result,
                (unsigned)report.stage, report.library_error);
    }
    if (session) {
        const VkResult retired = ready_direct_vulkan_library_wine_retire(&session, VK_TRUE, &report);
        fprintf(stderr, "READY_PRESENT_PROBE retired=%d\n", retired);
    }
    return window_result == VK_SUCCESS ? EX_OK : EX_UNAVAILABLE;
}
